#include "win64/runtime/cache.hpp"
#include "win64/host/darwin/state_file.hpp"
#include "win64/loader/pe.hpp"
#include "win64/runtime/files.hpp"

#include <CommonCrypto/CommonHMAC.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace transmute::win64 {
namespace {
using Bytes = std::vector<std::byte>;
using Id = std::array<std::byte,16>;
// Include room for source, index and exit metadata in addition to the
// native code that a 96 MiB translator can restore.
constexpr std::size_t max_file = 128u << 20;
constexpr std::size_t max_records = 262144;
// A lookup searches the segments one after the other. The save that finds
// this many writes all their records into a single one.
constexpr std::size_t max_segments = 8;
// Keep the prefix state name stable for upgrades. The authenticated format
// and runner UUID reject older emitters, layouts and chain metadata.
constexpr char file_name[] = "blocks-v1";
constexpr unsigned version = 4;

struct Header {
    unsigned version, count;
    Id runner;
    std::uint64_t size; // of the segment, with this header
    std::array<std::byte,32> mac; // of the fields above, index and payload
};
static_assert(sizeof(Header) == 64);

struct Fd {
    int value{-1};
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

struct stat checked(int fd, int directory, const char* reason) {
    struct stat file{}, home{};
    if (fd < 0 || fstat(fd,&file) || fstat(directory,&home) || !S_ISREG(file.st_mode) ||
        file.st_nlink != 1 || file.st_dev != home.st_dev) throw FileError(5,reason);
    return file;
}

// The state directory of a prefix with the lock that Files::update_state takes.
struct LockedState {
    Fd directory, lock;
    explicit LockedState(int opened) : directory(opened), lock(darwin::open_state_file(opened,"lock")) {
        checked(lock.value,opened,"unsafe prefix lock");
        while (flock(lock.value,LOCK_EX))
            if (errno != EINTR) throw FileError(33,"acquire prefix lock");
    }
};

bool write_at(int fd, std::span<const std::byte> bytes, off_t offset) {
    while (!bytes.empty()) {
        const auto n = pwrite(fd,bytes.data(),bytes.size(),offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(n));
        offset += n;
    }
    return true;
}

// The linker UUID changes with the executable, including the layout of its
// CPU state, helper table and generated-code assumptions.
Id executable_id() {
    const auto* image = _dyld_get_image_header(0);
    if (!image || image->magic != MH_MAGIC_64) throw std::runtime_error("invalid cache host");
    auto at = reinterpret_cast<const std::byte*>(image)+sizeof(mach_header_64);
    for (unsigned i=0;i<image->ncmds;++i) {
        const auto* command = reinterpret_cast<const load_command*>(at);
        if (command->cmd == LC_UUID) {
            Id uuid{};
            std::memcpy(uuid.data(),reinterpret_cast<const uuid_command*>(at)->uuid,uuid.size());
            return uuid;
        }
        at += command->cmdsize;
    }
    throw std::runtime_error("persistent cache needs a Mach-O UUID");
}

std::filesystem::path installation(const std::filesystem::path& prefix) {
    std::uint32_t count=0;
    _NSGetExecutablePath(nullptr,&count);
    std::vector<char> path(count);
    if (!count || _NSGetExecutablePath(path.data(),&count)) throw std::runtime_error("missing cache host path");
    auto dir=std::filesystem::canonical(path.data()).parent_path();
    // Never derive the signing key from guest content or a user-supplied
    // cache. Its directory has the same trust boundary as the host binary.
    for (auto part=dir;;part=part.parent_path()) {
        if (std::filesystem::equivalent(part,prefix))
            throw std::runtime_error("cache requires a prefix outside the runner installation's ancestors");
        if (part==part.root_path()) break;
    }
    struct stat status{};
    if (stat(dir.c_str(),&status) || status.st_uid!=geteuid() || (status.st_mode&0022))
        throw std::runtime_error("cache requires a private, user-owned runner directory");
    return dir;
}

template<class T> void append(Bytes& out, const T& obj) {
    static_assert(std::is_trivially_copyable_v<T>);
    auto start=reinterpret_cast<const std::byte*>(&obj);
    out.insert(out.end(),start,start+sizeof(T));
}

constexpr std::size_t entry_size = 48;

std::size_t charge(std::size_t bytes, std::size_t words) {
    return entry_size+bytes+words*sizeof(std::uint32_t);
}

// Up to 128 guest instructions, and room for the code of eight exits.
bool valid(Va pc, unsigned length, std::size_t bytes, std::size_t words) {
    return length && length<=128 && bytes>=length && bytes<=15*length &&
           bytes<=page_size-(pc%page_size) && words && words<=32768;
}
}

PersistentCache::PersistentCache(Files& files,const std::filesystem::path& prefix)
    : files_(files) {
    const auto trusted=installation(prefix);
    Files host(trusted);
    host.update_state("jit-key-v1",key_.size(),[&](Bytes& bytes) {
        if (bytes.empty()) {
            arc4random_buf(key_.data(),key_.size());
            bytes.assign(key_.begin(),key_.end());
            return true;
        }
        if (bytes.size()!=key_.size()) throw std::runtime_error("invalid host cache key");
        std::memcpy(key_.data(),bytes.data(),bytes.size());
        return false;
    });
    for (auto file : {trusted/".transmute",trusted/".transmute/jit-key-v1"}) {
        struct stat st{};
        if (lstat(file.c_str(),&st) || st.st_uid!=geteuid() || (st.st_mode&0077) || S_ISLNK(st.st_mode))
            throw std::runtime_error("insecure installation cache metadata");
    }
    const LockedState state(files_.state_directory());
    open(state.directory.value);
}

void PersistentCache::prepare_process_exit() noexcept {
    for (auto& view : views_) view.release();
}

PersistentCache::~PersistentCache() {
    std::fill_n(static_cast<volatile std::byte*>(key_.data()),key_.size(),std::byte{});
}

std::array<std::byte,32> PersistentCache::mac(std::initializer_list<std::span<const std::byte>> parts) const {
    std::array<std::byte,32> tag{};
    CCHmacContext context;
    CCHmacInit(&context,kCCHmacAlgSHA256,key_.data(),key_.size());
    for (const auto part : parts) CCHmacUpdate(&context,part.data(),part.size());
    CCHmacFinal(&context,tag.data());
    return tag;
}

void PersistentCache::register_image(Va base, std::u16string_view path, const PeImage& image) {
    // The guest path and PE layout namespace the records. The engine also
    // fetches and compares every relocated source byte before publication.
    Bytes description;
    const auto name = std::as_bytes(std::span(path));
    description.insert(description.end(),name.begin(),name.end());
    append(description,image.preferred_base());
    append(description,image.size());
    append(description,image.entry_rva());
    const auto tag = mac({description});
    Module module{{},image.size()};
    std::copy_n(tag.begin(),module.identity.size(),module.identity.begin());
    std::unique_lock lock(modules_mutex_);
    modules_.insert_or_assign(base,module);
}

void PersistentCache::discard_image(Va base) {
    std::unique_lock lock(modules_mutex_);
    modules_.erase(base);
}

std::optional<PersistentCache::Key> PersistentCache::key(Va pc, bool ordered, std::size_t size) const {
    // Never take the loader lock from the translator. A DLL initializer
    // holding it may itself be waiting for this guest thread.
    std::shared_lock lock(modules_mutex_);
    auto it = modules_.upper_bound(pc);
    if (it==modules_.begin()) return {};
    const auto& [base,module] = *--it;
    const auto rva = pc-base;
    if (rva>=module.size || size>module.size-rva) return {};
    // Emitted words can embed absolute guest addresses. A rebase is a miss.
    return Key{module.identity,base,static_cast<std::uint32_t>(rva),ordered};
}

jit::CodeCache& PersistentCache::new_view() {
    std::lock_guard lock(journals_mutex_);
    return *views_.emplace_back(std::make_unique<View>(*this));
}

void PersistentCache::clear_segments() {
    segments_.clear();
    snapshot_.reset();
    snapshot_size_ = 0;
}

void PersistentCache::open(int directory) {
    struct stat st{};
    if (fstatat(directory,file_name,&st,AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT) throw FileError(5,"find translation cache");
        return clear_segments();
    }
    // Other processes only append to the file or put another in its place.
    if (snapshot_ && st.st_ino == inode_ && static_cast<std::uint64_t>(st.st_size) == snapshot_size_) return;
    clear_segments();
    // Leave alone what cannot be a cache, and use memory-only translation.
    disabled_ = !S_ISREG(st.st_mode) || st.st_size > static_cast<off_t>(max_file);
    // A power loss can leave an empty file, which the next save replaces.
    if (disabled_ || !st.st_size) { rejected_ = true; return; }
    const Fd file(openat(directory,file_name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
    st = checked(file.value,directory,"unsafe translation cache");
    // MAP_PRIVATE may still reflect external writes, including after the
    // MAC check. Read into owned storage once and only restore from there.
    if (st.st_size <= 0 || st.st_size > static_cast<off_t>(max_file)) { rejected_ = true; return; }
    const auto size = static_cast<std::size_t>(st.st_size);
    auto bytes = std::make_unique_for_overwrite<std::byte[]>(size);
    for (std::size_t at = 0; at < size;) {
        const auto n = pread(file.value,bytes.get()+at,size-at,static_cast<off_t>(at));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { rejected_ = true; return; }
        at += static_cast<std::size_t>(n);
    }
    snapshot_ = std::move(bytes);
    snapshot_size_ = size;
    inode_ = st.st_ino;
    if (!read_segments()) {
        clear_segments();
        rejected_ = true;
    }
}

bool PersistentCache::read_segments() {
    const auto runner = executable_id();
    std::size_t records = 0;
    for (std::span<const std::byte> rest(snapshot_.get(),snapshot_size_); !rest.empty();) {
        Header header;
        if (rest.size() < sizeof header || segments_.size() == max_segments) return false;
        std::memcpy(&header,rest.data(),sizeof header);
        if (header.version != version || header.runner != runner || !header.count || header.count > max_records-records ||
            header.size > rest.size() || header.size < sizeof header + header.count*sizeof(Entry)) return false;
        records += header.count;
        const auto body = rest.subspan(sizeof header,header.size-sizeof header);
        const auto tag = mac({rest.first(offsetof(Header,mac)),body});
        if (timingsafe_bcmp(tag.data(),header.mac.data(),tag.size())) return false;
        auto& segment = segments_.emplace_back();
        segment.index.resize(header.count);
        const auto index_size = header.count*sizeof(Entry);
        std::memcpy(segment.index.data(),body.data(),index_size);
        segment.payload = body.subspan(index_size);
        for (const auto& entry : segment.index)
            if (entry.ordered > 1 || segment.record(entry).empty()) return false;
        rest = rest.subspan(header.size);
    }
    return true;
}

const PersistentCache::Entry* PersistentCache::Segment::find(const Key& key) const {
    const auto it = std::ranges::lower_bound(index,key,{},&Entry::key);
    return it != index.end() && it->key() == key ? &*it : nullptr;
}

std::span<const std::byte> PersistentCache::Segment::record(const Entry& entry) const {
    if (!valid(entry.base+entry.rva,entry.length,entry.source_size,entry.word_count)) return {};
    const auto size = entry.source_size + std::size_t{entry.word_count}*sizeof(std::uint32_t);
    if (entry.offset > payload.size() || size > payload.size()-entry.offset) return {};
    return payload.subspan(entry.offset,size);
}

jit::CachedBlock PersistentCache::Segment::copy(const Entry& entry) const {
    const auto bytes = record(entry); // checked in read_segments()
    jit::CachedBlock block{entry.length,std::vector<std::uint8_t>(entry.source_size),
                           std::vector<std::uint32_t>(entry.word_count),true};
    std::memcpy(block.source.data(),bytes.data(),entry.source_size);
    std::memcpy(block.words.data(),bytes.data()+entry.source_size,bytes.size()-entry.source_size);
    return block;
}

std::optional<jit::CachedBlock> PersistentCache::restore(const Key& key) {
    for (auto segment = segments_.rbegin(); segment != segments_.rend(); ++segment)
        if (const auto* entry = segment->find(key)) return segment->copy(*entry);
    return {};
}

void PersistentCache::View::preload(Va pc, bool ordered, const Visitor& visit) {
    if (owner.segments_.empty()) return;
    const auto key = owner.key(pc,ordered,1);
    if (!key) return;
    const Key image{key->identity,key->base,0,ordered};
    if (preloaded.contains(image) || journal.contains(*key)) return;
    auto hit = owner.restore(*key);
    if (!hit) return;
    if (!visit(pc,std::move(*hit))) return;
    preloaded.insert(image);
    const Key first{key->identity,key->base,0,false};
    // Later segments and the private journal supersede older versions of a PC.
    std::unordered_set<std::uint32_t> seen;
    for (auto segment = owner.segments_.rbegin(); segment != owner.segments_.rend(); ++segment) {
        auto it = std::ranges::lower_bound(segment->index,first,{},&Entry::key);
        for (; it != segment->index.end() && it->base == key->base && it->identity == key->identity; ++it) {
            if (it->ordered != ordered || it->rva == key->rva || journal.contains(it->key())) continue;
            if (owner.segments_.size() > 1 && !seen.insert(it->rva).second) continue;
            if (!visit(it->base+it->rva,segment->copy(*it))) return;
        }
    }
}

const jit::CachedBlock* PersistentCache::View::lookup(Va pc, bool ordered) const {
    const auto key = owner.key(pc,ordered,1);
    if (!key) return nullptr;
    if (auto local=journal.find(*key); local!=journal.end()) return &local->second;
    if (auto found=restored.find(*key); found!=restored.end()) return &found->second;
    auto block = owner.restore(*key);
    return block ? &restored.emplace(*key,std::move(*block)).first->second : nullptr;
}

bool PersistentCache::View::remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                                     std::span<const std::uint32_t> words, bool ordered) {
    if (owner.disabled_ || !valid(pc,length,source.size(),words.size())) return false;
    const auto key = owner.key(pc,ordered,source.size());
    if (!key) return false;
    const auto found = journal.find(*key);
    const auto previous = found==journal.end() ? 0 :
        charge(found->second.source.size(),found->second.words.size());
    const auto bytes = charge(source.size(),words.size());
    {
        // Bound the sum of all private journals, independent of thread count.
        std::lock_guard lock(owner.journals_mutex_);
        const auto total = owner.journal_bytes_-previous+bytes;
        if (total+sizeof(Header)>max_file || (!previous && owner.journal_records_>=max_records)) return false;
        owner.journal_bytes_=total;
        if (!previous) ++owner.journal_records_;
    }
    // Only the pre-publication lowering buffer is copied. Never read a live
    // arena (whose links may already have been patched by another block).
    journal.insert_or_assign(*key,jit::CachedBlock{length,{source.begin(),source.end()},
                                                   {words.begin(),words.end()},false});
    return true;
}

void PersistentCache::save() {
    if (!journal_records_) return;
    // All engines have stopped. Look at the file again under the prefix
    // lock, to keep what other processes have added since.
    const LockedState state(files_.state_directory());
    const auto directory = state.directory.value;
    open(directory);
    if (disabled_) return;
    static_assert(sizeof(Entry) == entry_size);
    struct Item { Entry entry; std::span<const std::byte> source, words; };
    std::map<Key,Item> items;
    std::size_t size = sizeof(Header);
    for (const auto& view : views_) {
        for (const auto& [key,record] : view->journal) {
            Item item{{key.identity,key.base,key.rva,key.ordered,record.length,
                       static_cast<std::uint32_t>(record.source.size()),
                       static_cast<std::uint32_t>(record.words.size()),0},
                      std::as_bytes(std::span(record.source)),std::as_bytes(std::span(record.words))};
            // Another process can have translated the same code.
            const Entry* stored = nullptr;
            std::span<const std::byte> bytes;
            for (auto at = segments_.rbegin(); !stored && at != segments_.rend(); ++at)
                if ((stored = at->find(key))) bytes = at->record(*stored);
            if (!bytes.empty() && stored->length == item.entry.length &&
                std::ranges::equal(bytes.first(stored->source_size),item.source) &&
                std::ranges::equal(bytes.subspan(stored->source_size),item.words)) continue;
            if (items.emplace(key,item).second) size += charge(record.source.size(),record.words.size());
        }
    }
    if (items.empty()) return;
    // Append, or write a file with a single segment. That one prefers this
    // run's translations at capacity, and then the newest ones.
    std::size_t count = items.size();
    for (const auto& segment : segments_) count += segment.index.size();
    const bool whole = segments_.empty() || segments_.size() >= max_segments || count > max_records ||
                       snapshot_size_+size > max_file;
    for (auto segment = segments_.rbegin(); whole && segment != segments_.rend(); ++segment) {
        for (const auto& entry : segment->index) {
            const auto record = segment->record(entry);
            const auto bytes = charge(entry.source_size,entry.word_count);
            if (record.empty() || items.size() >= max_records || size+bytes > max_file) continue;
            const Item item{entry,record.first(entry.source_size),record.subspan(entry.source_size)};
            if (items.emplace(entry.key(),item).second) size += bytes;
        }
    }
    Bytes data(size);
    const auto index = std::span(data).subspan(sizeof(Header),items.size()*sizeof(Entry));
    const auto payload = std::span(data).subspan(sizeof(Header)+index.size());
    std::size_t number = 0, offset = 0;
    for (auto& [key,item] : items) {
        item.entry.offset = static_cast<std::uint32_t>(offset);
        std::memcpy(index.data()+number++*sizeof(Entry),&item.entry,sizeof(Entry));
        for (const auto part : {item.source,item.words}) {
            std::ranges::copy(part,payload.begin()+static_cast<std::ptrdiff_t>(offset));
            offset += part.size();
        }
    }
    Header header{version,static_cast<unsigned>(items.size()),executable_id(),size,{}};
    header.mac = mac({std::as_bytes(std::span(&header,1)).first(offsetof(Header,mac)),index,payload});
    std::memcpy(data.data(),&header,sizeof header);
    // The cache can be made again, so nothing here waits for the disk. What
    // a power loss leaves incomplete does not pass the authentication.
    if (whole) {
        const auto draft = std::string(file_name)+"."+std::to_string(arc4random());
        const Fd file(openat(directory,draft.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600));
        if (file.value < 0) throw FileError(5,"create translation cache");
        if (!write_at(file.value,data,0) || renameat(directory,draft.c_str(),directory,file_name)) {
            unlinkat(directory,draft.c_str(),0);
            throw FileError(112,"replace translation cache");
        }
    } else {
        const Fd file(openat(directory,file_name,O_WRONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
        checked(file.value,directory,"unsafe translation cache");
        const auto end = static_cast<off_t>(snapshot_size_);
        if (!write_at(file.value,data,end)) {
            ftruncate(file.value,end); // what was there stays valid
            throw FileError(112,"extend translation cache");
        }
    }
    journal_records_=journal_bytes_=0;
}

} // namespace transmute::win64
