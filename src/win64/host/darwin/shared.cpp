#include "win64/host/darwin/shared.hpp"

#include "win64/host/darwin/process.hpp"
#include "win64/runtime/files.hpp"

#include <dirent.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <libproc.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>

#if __has_include(<os/os_sync_wait_on_address.h>)
#include <os/os_sync_wait_on_address.h>
#define TRANSMUTE_OS_SYNC 1
#endif

// The calls below os_sync_wait_on_address, which macOS has only since 14.4.
extern "C" int __ulock_wait(std::uint32_t operation, void* address, std::uint64_t value, std::uint32_t microseconds);
extern "C" int __ulock_wake(std::uint32_t operation, void* address, std::uint64_t value);

namespace transmute::win64::darwin {
namespace {

using Word = std::uint32_t;
constexpr Word magic = 0x41485354, version = 1;
constexpr char station_prefix[] = "station-";
constexpr Word compare_and_wait_shared = 3, wake_all = 0x100;

struct Fd {
    int value{-1};
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

bool try_flock(int fd, int operation) {
    int result;
    do { result = flock(fd,operation); } while (result && errno == EINTR);
    return !result;
}

int open_state(int directory, const char* name) {
    const int fd = openat(directory,name,O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
    struct stat info{};
    if (fd >= 0 && !fstat(fd,&info) && S_ISREG(info.st_mode) && info.st_uid == geteuid() && info.st_nlink == 1) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

// When the process with this host ID started, or 0: it has ended.
std::uint64_t start_time(Word host) {
    proc_bsdinfo info{};
    if (!host || proc_pidinfo(static_cast<int>(host),PROC_PIDTBSDINFO,0,&info,sizeof info) != sizeof info ||
        info.pbi_status == SZOMB) return 0;
    return info.pbi_start_tvsec*1000000+info.pbi_start_tvusec+1;
}

void sleep_on(std::atomic<Word>& word, Word seen) {
    auto* address = reinterpret_cast<void*>(&word);
#ifdef TRANSMUTE_OS_SYNC
    if (__builtin_available(macOS 14.4,*)) {
        os_sync_wait_on_address(address,seen,sizeof seen,OS_SYNC_WAIT_ON_ADDRESS_SHARED);
        return;
    }
#endif
    __ulock_wait(compare_and_wait_shared,address,seen,0);
}
void awaken(std::atomic<Word>& word) {
    auto* address = reinterpret_cast<void*>(&word);
#ifdef TRANSMUTE_OS_SYNC
    if (__builtin_available(macOS 14.4,*)) {
        os_sync_wake_by_address_all(address,sizeof(Word),OS_SYNC_WAKE_BY_ADDRESS_SHARED);
        return;
    }
#endif
    __ulock_wake(compare_and_wait_shared | wake_all,address,0);
}

// Names that differ only in case share a hash.
Word hash(std::u16string_view folded) {
    Word value = 2166136261u;
    for (const auto unit : folded) value = (value ^ unit)*16777619u;
    return value;
}

bool ascii_fold_into(std::u16string_view text, char16_t (&out)[Shared::name_units]) noexcept {
    for (std::size_t i = 0; i < text.size(); ++i) {
        char16_t ch = text[i];
        if (ch >= 128) return false;
        if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
        out[i] = ch;
    }
    return true;
}

bool equals_folded(std::u16string_view raw, std::u16string_view folded, bool folded_is_ascii) {
    if (folded_is_ascii) {
        if (raw.size() != folded.size()) return false;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            char16_t ch = raw[i];
            if (ch >= 128) return fold_case(raw) == folded;
            if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
            if (ch != folded[i]) return false;
        }
        return true;
    }
    return fold_case(raw) == folded;
}

std::uint64_t watch_key(unsigned index, Word generation) noexcept {
    return (static_cast<std::uint64_t>(index) << 32) | generation;
}

template<std::size_t N> void copy_text(char16_t (&to)[N], std::u16string_view text) {
    const auto units = std::min(text.size(),N-1);
    std::copy_n(text.data(),units,to);
    to[units] = 0;
}

// JOB_OBJECT_MSG_* codes and JOB_OBJECT_LIMIT_* flags (winnt.h names, values
// from the public documentation).
constexpr Word msg_active_process_limit = 3, msg_active_process_zero = 4, msg_new_process = 6,
               msg_exit_process = 7, msg_abnormal_exit_process = 8;
constexpr Word active_process_limit = 0x8, breakaway_ok = 0x800, silent_breakaway = 0x1000, kill_on_close = 0x2000;

// A field of JOBOBJECT_BASIC_LIMIT_INFORMATION: flags at 16, processes at 40.
Word limit(const Shared::Object& item, std::size_t offset) {
    Word value{};
    std::memcpy(&value,item.job.limits.data()+offset,sizeof value);
    return value;
}

// The exit codes JOBOBJECT_ASSOCIATE_COMPLETION_PORT lists as abnormal.
bool abnormal(Word code) {
    switch (code) {
    case 0x80000001u: case 0x80000002u: case 0x80000003u: case 0x80000004u:
    case 0xc0000005u: case 0xc0000006u: case 0xc0000008u: case 0xc0000017u:
    case 0xc000001du: case 0xc0000025u: case 0xc0000026u: case 0xc000008cu:
    case 0xc000008du: case 0xc000008eu: case 0xc000008fu: case 0xc0000090u:
    case 0xc0000091u: case 0xc0000092u: case 0xc0000093u: case 0xc0000094u:
    case 0xc0000095u: case 0xc0000096u: case 0xc00000fdu: case 0xc000013au:
        return true;
    default:
        return false;
    }
}

} // namespace

// One host process whose end has to be noticed.
struct Shared::Watch {
    dispatch_source_t source{};
    std::vector<std::function<void()>> observers;
    bool done{};
    ~Watch() {
        if (!source) return;
        dispatch_source_cancel(source);
        dispatch_release(source);
    }
};

std::shared_ptr<Shared> Shared::open(Files& files) try {
    Fd directory(files.state_directory());
    if (directory.value < 0) return nullptr;
    // The gate orders the first process, which clears the file, and others.
    const Fd gate(open_state(directory.value,"objects.lock"));
    if (gate.value < 0 || !try_flock(gate.value,LOCK_EX)) return nullptr;
    std::shared_ptr<Shared> shared(new Shared);
    shared->file_ = open_state(directory.value,"objects");
    if (shared->file_ < 0) return nullptr;
    const bool first = try_flock(shared->file_,LOCK_EX|LOCK_NB);
    if (first && (ftruncate(shared->file_,0) || ftruncate(shared->file_,sizeof(Map)))) return nullptr;
    struct stat info{};
    if (fstat(shared->file_,&info) || info.st_size != static_cast<off_t>(sizeof(Map))) return nullptr;
    void* memory = mmap(nullptr,sizeof(Map),PROT_READ|PROT_WRITE,MAP_SHARED,shared->file_,0);
    if (memory == MAP_FAILED) return nullptr;
    shared->map_ = static_cast<Map*>(memory);
    auto& map = *shared->map_;
    if (first) {
        map.magic = magic;
        map.version = version;
        // Stations of processes that were killed.
        if (auto* entries = fdopendir(openat(directory.value,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC))) {
            while (const auto* entry = readdir(entries))
                if (!std::strncmp(entry->d_name,station_prefix,sizeof station_prefix-1))
                    unlinkat(directory.value,entry->d_name,0);
            closedir(entries);
        }
    } else if (map.magic != magic || map.version != version) return nullptr;
    // Every process that uses the file keeps this lock.
    if (!try_flock(shared->file_,LOCK_SH)) return nullptr;
    shared->host_ = static_cast<Word>(getpid());
    shared->directory_ = std::exchange(directory.value,-1);
    shared->weak_ = shared;
    return shared;
} catch (const FileError&) {
    return nullptr;
}

Shared::~Shared() {
    silence();
    if (self_ != none && process(self_).life == Life::running) leave(0xc0000001u);
    watches_.clear();
    if (map_) munmap(map_,sizeof(Map));
    if (file_ >= 0) close(file_);
    if (directory_ >= 0) close(directory_);
}

void Shared::lock() {
    // Serialize threads inside this process with os_unfair_lock so intra-process
    // contention never spin-storms or hits usleep(50) on the shared atomic word.
    os_unfair_lock_lock(&local_lock_);
    auto& owner = map_->owner;
    Word expected = 0;
    if (!owner.compare_exchange_strong(expected, host_, std::memory_order_acquire, std::memory_order_relaxed)) {
        Word seen = 0;
        std::chrono::steady_clock::time_point since{};
        bool have_clock = false;
        for (unsigned round = 0;; ++round) {
            if (owner.load(std::memory_order_relaxed) == 0) {
                expected = 0;
                if (owner.compare_exchange_strong(expected, host_, std::memory_order_acquire, std::memory_order_relaxed))
                    break;
            }
            if (round < 200) {
#if defined(__aarch64__)
                __builtin_arm_isb(15);
#endif
                continue;
            }
            if (round < 400) { sched_yield(); continue; }
            usleep(50);
            if (round & 63) continue;
            // The holder may have been killed.
            const auto passes = map_->passes.load(std::memory_order_relaxed);
            const auto now = std::chrono::steady_clock::now();
            if (!have_clock || passes != seen) { seen = passes; since = now; have_clock = true; }
            expected = owner.load(std::memory_order_relaxed);
            if (!expected) continue;
            const bool gone = expected != host_ && kill(static_cast<pid_t>(expected), 0) && errno == ESRCH;
            if ((gone || now - since > std::chrono::seconds(10)) &&
                owner.compare_exchange_strong(expected, host_, std::memory_order_acquire, std::memory_order_relaxed))
                break;
        }
    }
    map_->passes.fetch_add(1, std::memory_order_relaxed);
}

void Shared::unlock() {
    map_->owner.store(0, std::memory_order_release);
    os_unfair_lock_unlock(&local_lock_);
}

Shared::Hold::~Hold() {
    shared_.unlock();
    for (std::size_t word = 0; word < bells_.size(); ++word)
        for (auto bits = bells_[word]; bits; bits &= bits-1)
            shared_.ring(static_cast<unsigned>(word*64+static_cast<unsigned>(__builtin_ctzll(bits))));
    for (const int victim : victims_) ::kill(victim,SIGKILL);
}

void Shared::Hold::kill(unsigned index, Word code) {
    auto& target = shared_.process(index);
    if (target.life != Life::running && target.life != Life::starting) return;
    if (!target.has_code && !std::exchange(target.has_termination,1)) target.termination = code;
    // A process that is only now being started is killed by launched().
    if (target.host) victims_.push_back(static_cast<int>(target.host));
}

void Shared::ring(unsigned index) {
    auto& target = process(index);
    target.bell.fetch_add(1);
    if (target.asleep.load()) awaken(target.bell);
}

void Shared::listen() {
    pthread_setname_np("shared objects");
    auto& mine = process(self_);
    std::vector<std::function<void()>> wakes;
    while (!stopping_) {
        const auto seen = mine.bell.load();
        {
            std::lock_guard guard(mutex_);
            wakes.assign(wakes_.begin(), wakes_.end());
        }
        for (const auto& wake : wakes) wake();
        if (mine.job_watch.exchange(0)) guard_jobs();
        mine.asleep = 1;
        while (!stopping_ && mine.bell.load() == seen) sleep_on(mine.bell,seen);
        mine.asleep = 0;
    }
}

void Shared::on_bell(std::function<void()> wake) {
    std::lock_guard guard(mutex_);
    wakes_.push_back(std::move(wake));
}

void Shared::silence() {
    if (!bell_thread_.joinable()) return;
    stopping_ = true;
    ring(self_);
    awaken(process(self_).bell);
    bell_thread_.join();
    std::lock_guard guard(mutex_);
    wakes_.clear();
}

// ---- Processes ----

bool Shared::alive(const Process& process) {
    if (process.life != Life::starting && process.life != Life::running) return false;
    // Until it is launched an entry belongs to the process that launches it.
    const auto host = process.host ? process.host : process.starter;
    const auto started = start_time(host);
    return started && (!process.started || started == process.started);
}

unsigned Shared::free_process(Hold& hold) {
    unsigned oldest = none;
    for (unsigned i = 0; i < map_->process_high; ++i) {
        auto& item = process(i);
        if (item.life == Life::free) return i;
        if (item.life == Life::ended && (oldest == none || item.ended < process(oldest).ended)) oldest = i;
    }
    // Keep the records of the last processes while there is room.
    if (map_->process_high < 64 || (oldest == none && map_->process_high < process_count)) return map_->process_high++;
    if (oldest != none) return oldest;
    for (unsigned i = 0; i < process_count; ++i)
        if (i != self_ && !alive(process(i))) { reap(hold,i); return i; }
    return none;
}

Shared::Ref Shared::reserve(Word id, Word parent, std::u16string_view path,
                            bool breakaway, const JobList& jobs) {
    Hold hold(*this);
    std::vector<unsigned> joined;
    bool left = false, kept = false;
    // The innermost job first: the others have its members and perhaps more.
    std::vector<std::pair<unsigned,unsigned>> chain;
    if (self_ != none) each_job(hold,self_,[&](unsigned i, Object& job) {
        unsigned members = 0;
        for (const auto word : job.job.members) members += unsigned(std::popcount(word));
        chain.emplace_back(members,~i);
    });
    std::ranges::sort(chain);
    for (const auto& [members,slot] : chain) {
        const auto i = ~slot;
        const auto flags = limit(object(i),16);
        if (flags & silent_breakaway) continue;
        // Breaking away leaves the jobs up to the first that does not allow it.
        if (breakaway && !kept && flags & breakaway_ok) left = true;
        else joined.push_back(i), kept = true;
    }
    if (breakaway && kept && !left) throw FileError(5,"job does not allow breakaway");
    for (const auto& [i,generation] : jobs) {
        if (i >= object_count || !map_->types[i] || object(i).generation != generation) throw FileError(6,"not a job");
        if (std::ranges::find(joined,i) == joined.end()) joined.push_back(i);
    }
    for (const auto i : joined) admit(hold,object(i));
    const auto index = free_process(hold);
    if (index == none) return {};
    // Forget the former process of this entry.
    for (unsigned i = 0; i < map_->high; ++i) {
        if (!map_->types[i]) continue;
        auto& item = object(i);
        mark(item.holders,index,false);
        mark(item.waiters,index,false);
        mark(item.job.members,index,false);
    }
    auto& entry = process(index);
    const auto generation = entry.generation+1;
    entry.life = Life::free;
    entry.has_code = entry.has_primary = entry.has_termination = 0;
    entry.code = entry.primary = entry.termination = 0;
    entry.bell = entry.asleep = entry.station_wanted = 0;
    entry.job_watch = 1;
    entry.station[0] = 0;
    entry.ended = 0;
    entry.generation = generation;
    entry.id = id;
    entry.parent = parent;
    entry.host = 0;
    entry.starter = host_;
    entry.started = start_time(host_);
    copy_text(entry.path,path);
    entry.life = Life::starting;
    for (const auto i : joined) join(hold,object(i),index);
    return {index,generation};
}

void Shared::launched(Ref child, int host) {
    Hold hold(*this);
    if (!contains(child)) return;
    auto& entry = process(child.index);
    entry.host = static_cast<Word>(host);
    entry.started = start_time(entry.host);
    each_job(hold,child.index,[&](unsigned, Object& job) {
        if (job.job.port_process) notice(hold,job.job.port_process-1);
    });
    if (entry.has_termination) hold.kill(child.index,entry.termination);
}

void Shared::cancel(Ref child) {
    Hold hold(*this);
    if (contains(child)) reap(hold,child.index);
}

void Shared::ended(Ref ref, std::optional<Word> code) {
    Hold hold(*this);
    if (!contains(ref)) return;
    auto& entry = process(ref.index);
    if (code && !entry.has_code) { entry.has_code = 1; entry.code = *code; }
    reap(hold,ref.index);
}

void Shared::enter(Word id, Word parent, std::u16string_view path, int reserved) {
    if (reserved >= 0 && static_cast<unsigned>(reserved) < process_count) {
        Hold hold(*this);
        auto& entry = process(static_cast<unsigned>(reserved));
        if (entry.life == Life::starting && entry.id == id) {
            self_ = static_cast<unsigned>(reserved);
            entry.host = host_;
            entry.started = start_time(host_);
        entry.life = Life::running;
        }
    }
    if (self_ == none) {
        const auto mine = reserve(id,parent,path);
        if (!mine) return;
        Hold hold(*this);
        auto& entry = process(mine.index);
        self_ = mine.index;
        entry.host = host_;
        entry.started = start_time(host_);
        entry.life = Life::running;
    }
    bell_thread_ = std::thread([this] { listen(); });
}

void Shared::primary_ended(Word code) {
    if (self_ == none) return;
    Hold hold(*this);
    process(self_).has_primary = 1;
    process(self_).primary = code;
}

void Shared::leave(Word code) {
    silence();
    if (self_ == none) return;
    Hold hold(*this);
    auto& mine = process(self_);
    if (!mine.has_code) { mine.has_code = 1; mine.code = code; }
    if (mine.station[0]) unlinkat(directory_,mine.station,0);
    reap(hold,self_);
}

void Shared::reap(Hold& hold, unsigned index) {
    auto& entry = process(index);
    if (entry.life == Life::ended || entry.life == Life::free) return;
    entry.life = Life::ended;
    entry.ended = ++map_->endings;
    for (unsigned i = 0; i < map_->high; ++i) {
        if (!map_->types[i]) continue;
        auto& item = object(i);
        auto& sync = item.sync;
        if (sync.owner && sync.owner_process == index) {
            sync.owner = 0;
            sync.count = 0;
            sync.abandoned = 1;
            hold.ring(item.waiters);
        }
        mark(item.waiters,index,false);
        if (test(item.job.members,index)) {
            const auto code = entry.has_code ? entry.code : entry.has_termination ? entry.termination : 0xc0000001u;
            job_message(hold,item,abnormal(code) ? msg_abnormal_exit_process : msg_exit_process,entry.id);
            if (!populated(item)) job_message(hold,item,msg_active_process_zero,0);
        }
        if (item.job.port_process == index+1) item.job.port_process = 0;
        if (test(item.holders,index)) drop(hold,i,index);
        else settle(i);
    }
}

Shared::Ref Shared::find_process(Word id) {
    Hold hold(*this);
    for (unsigned i = 0; i < map_->process_high; ++i) {
        auto& entry = process(i);
        if (entry.id != id || (entry.life != Life::running && entry.life != Life::starting)) continue;
        if (alive(entry)) return {i,entry.generation};
        reap(hold,i);
    }
    return {};
}

std::optional<Shared::Status> Shared::status(Ref ref) {
    Hold hold(*this);
    if (!contains(ref)) return std::nullopt;
    const auto& entry = process(ref.index);
    Status result{entry.id,entry.parent,entry.host,entry.life == Life::running || entry.life == Life::starting,{},{},entry.path};
    if (!result.running) result.code = entry.has_code ? entry.code : entry.has_termination ? entry.termination : 0xc0000001u;
    result.primary = entry.has_primary ? std::optional(entry.primary) : result.code;
    return result;
}

std::vector<Shared::Status> Shared::list() {
    std::vector<Status> result;
    Hold hold(*this);
    for (unsigned i = 0; i < map_->process_high; ++i) {
        auto& entry = process(i);
        if (entry.life != Life::running && entry.life != Life::starting) continue;
        if (!alive(entry)) { reap(hold,i); continue; }
        Status item{entry.id,entry.parent,entry.host,true,{},{},entry.path};
        if (entry.has_primary) item.primary = entry.primary;
        result.push_back(std::move(item));
    }
    return result;
}

bool Shared::terminate(Ref ref, Word code) {
    Hold hold(*this);
    if (!contains(ref)) return false;
    const auto& entry = process(ref.index);
    if ((entry.life != Life::running && entry.life != Life::starting) || !alive(entry)) return false;
    hold.kill(ref.index,code);
    return true;
}

void Shared::condemn(Ref ref, Word code) {
    Hold hold(*this);
    if (!contains(ref)) return;
    auto& entry = process(ref.index);
    if (!entry.has_code && !std::exchange(entry.has_termination,1)) entry.termination = code;
}

void Shared::fire(Ref ref) {
    ended(ref);
    std::vector<std::function<void()>> observers;
    {
        std::lock_guard guard(mutex_);
        const auto it = watches_.find(watch_key(ref.index,ref.generation));
        if (it == watches_.end() || std::exchange(it->second->done,true)) return;
        observers.swap(it->second->observers);
    }
    for (const auto& run : observers) run();
    if (self_ != none) ring(self_);
}

void Shared::on_end(Ref ref, std::function<void()> observer) {
    bool already = false;
    {
        std::lock_guard guard(mutex_);
        auto& watch = watches_[watch_key(ref.index,ref.generation)];
        if (!watch) {
            watch = std::make_shared<Watch>();
            Word host = 0;
            {
                Hold hold(*this);
                if (contains(ref) && process(ref.index).life != Life::ended) host = process(ref.index).host;
            }
            if (!host) watch->done = true;
            else {
                watch->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,host,DISPATCH_PROC_EXIT,
                                                       dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0));
                struct Target { std::weak_ptr<Shared> shared; Ref ref; };
                dispatch_set_context(watch->source,new Target{weak_,ref});
                dispatch_source_set_event_handler_f(watch->source,[](void* context) {
                    const auto* target = static_cast<Target*>(context);
                    if (const auto shared = target->shared.lock()) shared->fire(target->ref);
                });
                dispatch_set_finalizer_f(watch->source,[](void* context) { delete static_cast<Target*>(context); });
                dispatch_activate(watch->source);
                // It may have ended before the source was there.
                if (!start_time(host))
                    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),new Target{weak_,ref},[](void* context) {
                        const std::unique_ptr<Target> target(static_cast<Target*>(context));
                        if (const auto shared = target->shared.lock()) shared->fire(target->ref);
                    });
            }
        }
        already = watch->done;
        if (!already && observer) watch->observers.push_back(std::move(observer));
    }
    if (already && observer) observer();
}

void Shared::watch(unsigned index) {
    if (index == self_ || index >= process_count) return;
    const Ref ref{index,process(index).generation};
    {
        std::lock_guard guard(mutex_);
        if (watches_.contains(watch_key(ref.index,ref.generation))) return;
    }
    on_end(ref,{});
}

std::string Shared::station(Ref ref) {
    for (unsigned attempt = 0; attempt < 5000; ++attempt) {
        {
            Hold hold(*this);
            if (!contains(ref)) return {};
            auto& entry = process(ref.index);
            if (entry.life == Life::ended || entry.life == Life::free) return {};
            if (entry.station[0]) return {entry.station,strnlen(entry.station,sizeof entry.station)};
            if (!attempt) {
                entry.station_wanted = 1;
                hold.ring(ref.index);
            } else if (!(attempt & 127) && !alive(entry)) {
                reap(hold,ref.index);
                return {};
            }
        }
        usleep(attempt < 20 ? 50 : attempt < 60 ? 200 : 2000);
    }
    return {};
}

int Shared::open_station() {
    char name[sizeof(Process::station)];
    std::snprintf(name,sizeof name,"%s%x-%08x%08x",station_prefix,host_,arc4random(),arc4random());
    const int fd = local_socket(directory_,name,true);
    if (fd < 0) return -1;
    Hold hold(*this);
    std::memcpy(process(self_).station,name,sizeof name);
    return fd;
}

int Shared::connect(Ref ref) {
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        const auto name = station(ref);
        if (name.empty()) return -1;
        const int fd = local_socket(directory_,name,false);
        if (fd >= 0) {
            uid_t user{};
            gid_t group{};
            const timeval forever{};
            if (!getpeereid(fd,&user,&group) && user == geteuid() &&
                !setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&forever,sizeof forever) &&
                !setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&forever,sizeof forever)) return fd;
            close(fd);
            return -1;
        }
        if (errno != ECONNREFUSED && errno != ENOENT) return -1;
        usleep(5000); // its queue is full, or it is ending
    }
    return -1;
}

// ---- Objects ----

Shared::Share::~Share() {
    if (shared_->self_ == none) return;
    Hold hold(*shared_);
    if (const auto it = shared_->shares_.find(index_); it != shared_->shares_.end()) {
        if (--it->second) return;
        shared_->shares_.erase(it);
    }
    // leave() has already ended every share.
    if (shared_->process(shared_->self_).life == Life::running) shared_->drop(hold,index_,shared_->self_);
}

std::shared_ptr<Shared::Share> Shared::share(Hold& hold, unsigned index) {
    auto result = std::make_shared<Share>(weak_.lock(),index);
    ++shares_[index];
    mark(object(index).holders,self_);
    if (limit(object(index),16) & kill_on_close) notice_members(hold,object(index));
    return result;
}

void Shared::drop(Hold& hold, unsigned index, unsigned holder) {
    if (!map_->types[index]) return;
    auto& item = object(index);
    if (!test(item.holders,holder)) return;
    mark(item.holders,holder,false);
    if (!empty(item.holders)) return;
    // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    const auto limits = limit(item,16);
    if (limits & kill_on_close) terminate_job(hold,item,0xc0000001u,ending_);
    // A job lives as long as its members, but nobody can open it any more.
    item.units = 0;
    map_->hashes[index] = 0;
    settle(index);
}

int Shared::search(Hold& hold, std::u16string_view name, bool insensitive, Word* out_hash) {
    if (name.empty() || name.size() >= name_units) {
        if (out_hash) *out_hash = hash({});
        return -1;
    }
    char16_t folded_buf[name_units];
    std::u16string folded_heap;
    const bool is_ascii = ascii_fold_into(name, folded_buf);
    std::u16string_view folded;
    if (is_ascii) folded = {folded_buf, name.size()};
    else {
        folded_heap = fold_case(name);
        folded = folded_heap;
    }
    const auto key = hash(folded);
    if (out_hash) *out_hash = key;
    for (unsigned i = 0; i < map_->high; ++i) {
        if (!map_->types[i] || map_->hashes[i] != key) continue;
        const auto& item = object(i);
        const std::u16string_view other(item.name,std::min<std::size_t>(item.units,name_units));
        if (insensitive ? !equals_folded(other, folded, is_ascii) : other != name) continue;
        // The processes that hold it may have been killed.
        for (unsigned p = 0; p < map_->process_high; ++p)
            if (p != self_ && test(item.holders,p) && !alive(process(p))) {
                reap(hold,p);
                drop(hold,i,p);
            }
        if (map_->types[i]) return static_cast<int>(i);
    }
    return -1;
}

Shared::Made Shared::create(std::u16string_view name, std::uint8_t type, const SyncState& state) {
    if (self_ == none || name.size() >= name_units) return {};
    Hold hold(*this);
    Word name_hash = hash({});
    if (const auto found = search(hold,name,false,&name_hash); found >= 0) {
        const auto index = static_cast<unsigned>(found);
        return {share(hold,index),map_->types[index],true};
    }
    const auto unused = [&] {
        unsigned index = 0;
        while (index < map_->high && map_->types[index]) ++index;
        return index;
    };
    auto index = unused();
    if (index == object_count) { // perhaps some belong to processes that were killed
        for (unsigned p = 0; p < map_->process_high; ++p)
            if (p != self_ && (process(p).life == Life::running || process(p).life == Life::starting) && !alive(process(p))) reap(hold,p);
        index = unused();
    }
    if (index == map_->high) {
        if (index == object_count) return {};
        ++map_->high;
    }
    auto& item = object(index);
    const auto generation = item.generation+1;
    const auto units = name.size();
    item.sync = state;
    item.holders = item.waiters = {};
    std::memset(static_cast<void*>(&item.job),0,sizeof item.job);
    item.units = static_cast<Word>(units);
    std::copy_n(name.data(),units,item.name);
    item.generation = generation;
    map_->hashes[index] = name_hash;
    map_->types[index] = type;
    return {share(hold,index),type,false};
}

Shared::Made Shared::find(std::u16string_view name, bool insensitive) {
    if (self_ == none) return {};
    Hold hold(*this);
    const auto found = search(hold,name,insensitive);
    if (found < 0) return {};
    const auto index = static_cast<unsigned>(found);
    return {share(hold,index),map_->types[index],true};
}

Shared::Made Shared::adopt(unsigned index, Word generation) {
    if (self_ == none || index >= object_count) return {};
    Hold hold(*this);
    if (!map_->types[index] || object(index).generation != generation) return {};
    return {share(hold,index),map_->types[index],true};
}

void Shared::lend(unsigned index, Word generation, unsigned to) {
    Hold hold(*this);
    if (index < object_count && map_->types[index] && object(index).generation == generation) {
        mark(object(index).holders,to);
        if (limit(object(index),16) & kill_on_close) notice_members(hold,object(index));
    }
}

void Shared::abandon(std::uint64_t owner) {
    Hold hold(*this);
    for (unsigned i = 0; i < map_->high; ++i) {
        if (!map_->types[i]) continue;
        auto& sync = object(i).sync;
        if (sync.owner != owner || sync.owner_process != self_) continue;
        sync.owner = 0;
        sync.count = 0;
        sync.abandoned = 1;
        hold.ring(object(i).waiters);
    }
}

void Shared::each_job(Hold&, unsigned member, const std::function<void(unsigned, Object&)>& body) {
    for (unsigned i = 0; i < map_->high; ++i)
        if (map_->types[i] && test(object(i).job.members,member)) body(i,object(i));
}

void Shared::job_message(Hold& hold, Object& item, Word message, Word process) {
    auto& job = item.job;
    if (!job.port_process || (job.filter & (1u << message))) return;
    if (job.tail-job.head < job.log.size()) job.log[job.tail++ % job.log.size()] = {message,process};
    hold.ring(job.port_process-1);
}

bool Shared::populated(const Object& item) const {
    for (std::size_t word = 0; word < item.job.members.size(); ++word)
        for (auto bits = item.job.members[word]; bits; bits &= bits-1) {
            const auto life = process(static_cast<unsigned>(word*64+static_cast<unsigned>(__builtin_ctzll(bits)))).life;
            if (life == Life::running || life == Life::starting) return true;
        }
    return false;
}

// Frees an object that nothing needs any more.
void Shared::settle(unsigned index) {
    const auto& item = object(index);
    if (!empty(item.holders) || populated(item)) return;
    if (item.job.port_process && item.job.head != item.job.tail) return;
    map_->types[index] = 0;
}

void Shared::notice(Hold& hold, unsigned index) {
    process(index).job_watch = 1;
    hold.ring(index);
}

void Shared::notice_members(Hold& hold, const Object& item) {
    for (unsigned p = 0; p < map_->process_high; ++p)
        if (test(item.job.members,p)) notice(hold,p);
}

// Watches the processes whose sudden end matters to a job: with
// KILL_ON_JOB_CLOSE the members watch those that hold it, and the process
// with the completion port watches the members.
void Shared::guard_jobs() {
    Mask wanted{};
    {
        Hold hold(*this);
        for (unsigned i = 0; i < map_->high; ++i) {
            if (!map_->types[i]) continue;
            const auto& item = object(i);
            const auto add = [&](const Mask& mask) { for (std::size_t w = 0; w < mask.size(); ++w) wanted[w] |= mask[w]; };
            if (item.job.port_process == self_+1) add(item.job.members);
            if (test(item.job.members,self_) && (limit(item,16) & kill_on_close)) add(item.holders);
        }
        for (unsigned p = 0; p < process_count; ++p)
            if (process(p).life == Life::ended || process(p).life == Life::free) mark(wanted,p,false);
        // launched() notices a process that has no host process yet.
        for (unsigned p = 0; p < process_count; ++p) if (!process(p).host) mark(wanted,p,false);
    }
    for (unsigned p = 0; p < process_count; ++p) if (test(wanted,p)) watch(p);
}

// Applies JOB_OBJECT_LIMIT_ACTIVE_PROCESS to a process about to join.
void Shared::admit(Hold& hold, Object& item) {
    if (!(limit(item,16) & active_process_limit)) return;
    unsigned active = 0;
    for (unsigned p = 0; p < map_->process_high; ++p) {
        if (!test(item.job.members,p)) continue;
        if (process(p).life != Life::running && process(p).life != Life::starting) continue;
        if (alive(process(p))) ++active;
        else reap(hold,p);
    }
    if (active < limit(item,40)) return;
    job_message(hold,item,msg_active_process_limit,0);
    throw FileError(1816,"job active process limit"); // ERROR_NOT_ENOUGH_QUOTA
}

void Shared::join(Hold& hold, Object& item, unsigned index) {
    mark(item.job.members,index);
    ++item.job.total;
    job_message(hold,item,msg_new_process,process(index).id);
    if (limit(item,16) & kill_on_close) notice(hold,index);
    if (item.job.port_process) notice(hold,item.job.port_process-1);
}

void Shared::assign(unsigned job, Ref ref) {
    Hold hold(*this);
    if (!contains(ref)) throw FileError(5,"process has exited");
    auto& entry = process(ref.index);
    if (entry.life != Life::running && entry.life != Life::starting) throw FileError(5,"process has exited");
    auto& item = object(job);
    if (test(item.job.members,ref.index)) throw FileError(5,"process already in job");
    admit(hold,item);
    join(hold,item,ref.index);
}

void Shared::limit_job(unsigned job, const std::array<std::byte,144>& limits) {
    Hold hold(*this);
    auto& item = object(job);
    item.job.limits = limits;
    if (limit(item,16) & kill_on_close) notice_members(hold,item);
}

std::vector<Word> Shared::members(unsigned job) {
    Hold hold(*this);
    std::vector<Word> result;
    const auto& item = object(job);
    for (unsigned p = 0; p < map_->process_high; ++p) {
        if (!test(item.job.members,p)) continue;
        if (process(p).life != Life::running && process(p).life != Life::starting) continue;
        if (alive(process(p))) result.push_back(process(p).id);
        else reap(hold,p);
    }
    return result;
}

bool Shared::announce_job(unsigned job) {
    const auto present = members(job);
    Hold hold(*this);
    auto& item = object(job);
    if (item.job.port_process) return false;
    item.job.port_process = self_+1;
    for (const auto id : present) job_message(hold,item,msg_new_process,id);
    notice(hold,self_);
    return true;
}

std::optional<Shared::JobMessage> Shared::next_message(unsigned job, Word generation,
                                                       const std::function<bool(Word)>& settled) {
    Hold hold(*this);
    if (!map_->types[job] || object(job).generation != generation) return JobMessage{};
    auto& log = object(job).job;
    if (log.head == log.tail) return std::nullopt;
    const auto message = log.log[log.head % log.log.size()];
    if ((message.message == msg_exit_process || message.message == msg_abnormal_exit_process) &&
        !settled(message.process)) return std::nullopt;
    ++log.head;
    settle(job);
    return message;
}

bool Shared::terminate_job(Hold& hold, Object& item, Word code, bool spare) {
    bool own = false;
    for (unsigned p = 0; p < map_->process_high; ++p) {
        if (!test(item.job.members,p)) continue;
        if (p == self_ && spare) own = true;
        else hold.kill(p,code);
    }
    item.job.signaled = 1;
    hold.ring(item.waiters);
    return own;
}

} // namespace transmute::win64::darwin
