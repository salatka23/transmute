#include "win64/runtime/cache.hpp"
#include "win64/host/darwin/state_file.hpp"
#include "win64/loader/pe.hpp"
#include "win64/runtime/files.hpp"

#include <CommonCrypto/CommonHMAC.h>
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include <utility>

namespace transmute::win64 {
namespace {
using Bytes = std::vector<std::byte>;
using Id = std::array<std::byte,16>;
using Tag = std::array<std::byte,32>;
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
constexpr unsigned version = 5;
constexpr std::size_t chunk_size = 64u << 10;

std::size_t chunks(std::size_t bytes) { return (bytes + chunk_size - 1) / chunk_size; }

struct Header {
    unsigned version, count;
    Id runner;
    std::uint32_t size, images; // segment extent including this header, image run count
    Tag mac; // of the fields above, sorted index and ordered payload tags
};
static_assert(sizeof(Header) == 64);

// Sorted keys share the image prefix. Payload offsets are implicit because
// the records are written consecutively in the same order as the index.
struct ImageRun {
    Id identity;
    Va base;
    std::uint64_t count;
};
struct DiskEntry {
    std::uint32_t rva;
    std::uint16_t ordered, length, source_size, word_count;
};
static_assert(sizeof(ImageRun) == 32 && sizeof(DiskEntry) == 12);

struct Fd {
    int value{-1};
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

bool read_at(int fd, std::span<std::byte> bytes, off_t offset) {
    while (!bytes.empty()) {
        const auto n = pread(fd,bytes.data(),bytes.size(),offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(n));
        offset += n;
    }
    return true;
}

Tag chunk_mac(const Tag& key, std::span<const std::byte> bytes) {
    // Separate the payload domain from a segment header (starts with version).
    constexpr char domain[] = "win64 payload v5";
    CCHmacContext context;
    CCHmacInit(&context,kCCHmacAlgSHA256,key.data(),key.size());
    CCHmacUpdate(&context,domain,sizeof domain);
    CCHmacUpdate(&context,bytes.data(),bytes.size());
    Tag tag;
    CCHmacFinal(&context,tag.data());
    return tag;
}

// Keep the opened inode pinned across append/replacement. MAP_PRIVATE may
// reflect external writes even after verification. Read each chunk once,
// directly into the private storage that supplies both restore and merge.
struct Payload {
    struct Chunk { std::once_flag once; bool valid{}; };
    int fd{};
    off_t offset{};
    const Tag* key{};
    std::atomic<bool>* rejected{};
    std::span<const std::byte> tags;
    std::unique_ptr<Chunk[]> states;
    std::unique_ptr<std::byte[]> data;
    std::size_t size{};

    bool verify(std::size_t i) const {
        auto& state = states[i];
        std::call_once(state.once,[&] {
            const auto start = i * chunk_size;
            const auto bytes = std::span(data.get()+start,std::min(chunk_size,size-start));
            if (read_at(fd,bytes,offset+static_cast<off_t>(start))) {
                const auto tag = chunk_mac(*key,bytes);
                state.valid = !timingsafe_bcmp(tag.data(),tags.data()+i*sizeof(Tag),tag.size());
            }
            if (!state.valid) rejected->store(true);
        });
        return state.valid;
    }

    // Only the sequential preload scan looks ahead. Keep it bounded when
    // the visitor stops at a slab boundary. Random lookups verify just the
    // chunks intersecting the record, including both ends of a split one.
    bool prefetch(std::size_t first, std::size_t count) const {
        if (count == 1) return verify(first);
        struct Batch { const Payload* payload; std::size_t first; } batch{this,first};
        dispatch_apply_f(count,dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0),&batch,
                         [](void* context,std::size_t i) {
            const auto& job = *static_cast<Batch*>(context);
            job.payload->verify(job.first+i);
        });
        // dispatch_apply_f has joined all verifiers. A successful batch
        // lets the scan bypass call_once for each record it fully covers.
        for (auto i = first; i < first+count; ++i)
            if (!states[i].valid) return false;
        return true;
    }

    static const Payload& from(std::span<const std::byte> descriptor) {
        return *reinterpret_cast<const Payload*>(descriptor.data());
    }
};

// snapshot_ owns this object in byte storage. Segment::payload is a byte
// view of its stable descriptor, never a pointer obtained from the file.
struct Snapshot {
    Fd file;
    std::array<Payload,max_segments> payloads;
    explicit Snapshot(int fd) : file(fd) {}
};

struct stat checked(int fd, std::uint64_t device, const char* reason) {
    struct stat file{};
    if (fd < 0 || fstat(fd,&file) || !S_ISREG(file.st_mode) ||
        file.st_nlink != 1 || static_cast<std::uint64_t>(file.st_dev) != device) throw FileError(5,reason);
    return file;
}

// The state directory of a prefix with the lock that Files::update_state takes.
struct LockedState {
    Fd directory, lock;
    std::uint64_t device;
    explicit LockedState(int opened) : directory(opened), lock(darwin::open_state_file(opened,"lock")) {
        struct stat home{};
        if (fstat(opened,&home)) throw FileError(5,"unsafe prefix lock");
        device = static_cast<std::uint64_t>(home.st_dev);
        checked(lock.value,device,"unsafe prefix lock");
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

// Charge a whole image run per record until the journals have been merged.
constexpr std::size_t entry_size = sizeof(ImageRun)+sizeof(DiskEntry);

std::size_t charge(std::size_t bytes, std::size_t words) {
    return entry_size+bytes+words*sizeof(std::uint32_t);
}

std::size_t disk_size(std::size_t size, std::size_t count) {
    return size + chunks(size - sizeof(Header) - count*entry_size)*sizeof(Tag);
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
    open(state.directory.value,state.device);
}

void PersistentCache::prepare_process_exit() noexcept {
    for (auto& view : views_) view.release();
    // The last engine has stopped. Leave large private payloads to _exit
    // as well, but still close the pinned file and wipe the key normally.
    if (snapshot_) {
        auto& snapshot = *reinterpret_cast<Snapshot*>(snapshot_.get());
        for (auto& payload : snapshot.payloads) payload.data.release();
    }
}

PersistentCache::~PersistentCache() {
    clear_segments();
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
    description.reserve(name.size()+sizeof(Va)+2*sizeof(std::uint32_t));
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
    if (snapshot_) std::destroy_at(reinterpret_cast<Snapshot*>(snapshot_.get()));
    snapshot_.reset();
    snapshot_size_ = 0;
}

void PersistentCache::open(int directory, std::uint64_t device) {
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
    Fd file(openat(directory,file_name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK));
    st = checked(file.value,device,"unsafe translation cache");
    if (st.st_size <= 0 || st.st_size > static_cast<off_t>(max_file)) { rejected_ = true; return; }
    snapshot_ = std::make_unique_for_overwrite<std::byte[]>(sizeof(Snapshot));
    std::construct_at(reinterpret_cast<Snapshot*>(snapshot_.get()),std::exchange(file.value,-1));
    snapshot_size_ = static_cast<std::size_t>(st.st_size);
    inode_ = st.st_ino;
    try {
        if (read_segments()) return;
    } catch (...) {
        clear_segments(); // open() also runs inside the constructor
        throw;
    }
    clear_segments();
    rejected_ = true;
}

bool PersistentCache::read_segments() {
    const auto runner = executable_id();
    auto& snapshot = *reinterpret_cast<Snapshot*>(snapshot_.get());
    const auto fd = snapshot.file.value;
    std::size_t records = 0;
    for (std::size_t at = 0; at < snapshot_size_;) {
        Header header;
        const auto rest = snapshot_size_-at;
        const auto head = std::as_writable_bytes(std::span(&header,1));
        if (rest < sizeof header || segments_.size() == max_segments || !read_at(fd,head,at)) return false;
        if (header.version != version || header.runner != runner || !header.count || header.count > max_records-records ||
            !header.images || header.images > header.count || header.size > rest) return false;
        records += header.count;
        const auto index_size = header.images*sizeof(ImageRun)+header.count*sizeof(DiskEntry);
        if (header.size <= sizeof header + index_size) return false;
        const auto body = header.size - sizeof header - index_size;
        const auto count = (body + chunk_size + sizeof(Tag) - 1) / (chunk_size + sizeof(Tag));
        if (body <= count*sizeof(Tag) || chunks(body-count*sizeof(Tag)) != count) return false;
        auto& payload = snapshot.payloads[segments_.size()];
        auto& segment = segments_.emplace_back();
        // Right-align the disk index with the expanded one. Once all
        // prefixes are decoded, writing the next 16-byte entry cannot
        // overtake the unread 12-byte entries. The tags stay at the end.
        static_assert(sizeof(Entry) == 16);
        const auto end = std::max(index_size,header.count*sizeof(Entry));
        const auto slots = (end+count*sizeof(Tag)+sizeof(Entry)-1)/sizeof(Entry);
        segment.storage = std::make_unique_for_overwrite<Entry[]>(slots);
        const auto buffer = std::as_writable_bytes(std::span(segment.storage.get(),slots));
        const auto metadata = buffer.subspan(end-index_size,index_size+count*sizeof(Tag));
        if (!read_at(fd,metadata,at+sizeof header)) return false;
        const auto tag = mac({head.first(offsetof(Header,mac)),metadata});
        if (timingsafe_bcmp(tag.data(),header.mac.data(),tag.size())) return false;
        const auto index = metadata.first(index_size);
        payload.tags = metadata.subspan(index_size);
        payload.fd = fd;
        payload.key = &key_;
        payload.rejected = &rejected_;
        payload.size = body-payload.tags.size();
        payload.offset = static_cast<off_t>(at+header.size-payload.size);
        payload.states = std::make_unique<Payload::Chunk[]>(count);
        payload.data = std::make_unique_for_overwrite<std::byte[]>(payload.size);
        segment.payload = std::as_bytes(std::span(&payload,1));
        segment.runs.reserve(header.images);
        std::uint32_t first = 0;
        for (unsigned i = 0; i < header.images; ++i) {
            ImageRun run;
            std::memcpy(&run,index.data()+i*sizeof run,sizeof run);
            if (!run.count || run.count > header.count-first) return false;
            if (i) {
                const auto& prior = segment.runs.back();
                if (std::tie(prior.identity,prior.base) >= std::tie(run.identity,run.base)) return false;
            }
            segment.runs.push_back({run.identity,run.base,first,static_cast<std::uint32_t>(run.count)});
            first += static_cast<std::uint32_t>(run.count);
        }
        if (first != header.count) return false;
        std::size_t offset = 0;
        const auto* next = index.data()+header.images*sizeof(ImageRun);
        auto* out = segment.storage.get();
        for (const auto& run : segment.runs) {
            for (unsigned j = 0; j < run.count; ++j) {
                DiskEntry e;
                std::memcpy(&e,next,sizeof e);
                next += sizeof e;
                if (e.ordered > 1 || !valid(run.base+e.rva,e.length,e.source_size,e.word_count)) return false;
                if (j && std::tie(e.rva,e.ordered) <= std::tie(out[-1].rva,out[-1].ordered))
                    return false;
                *out = {e.rva,e.ordered,e.length,e.source_size,e.word_count,static_cast<std::uint32_t>(offset)};
                offset += out->size();
                ++out;
                if (offset > payload.size) return false;
            }
        }
        if (offset != payload.size) return false;
        segment.index = {segment.storage.get(),header.count};
        at += header.size;
    }
    return true;
}

std::span<const PersistentCache::Entry> PersistentCache::Segment::image(const Key& key) const {
    const auto it = std::lower_bound(runs.begin(),runs.end(),key,[](const Run& run,const Key& k) {
        return std::tie(run.identity,run.base) < std::tie(k.identity,k.base);
    });
    if (it == runs.end() || it->base != key.base || it->identity != key.identity) return {};
    return index.subspan(it->first,it->count);
}

const PersistentCache::Entry* PersistentCache::Segment::find(const Key& key) const {
    const auto entries = image(key);
    const auto it = std::lower_bound(entries.begin(),entries.end(),key,[](const Entry& entry,const Key& k) {
        return std::tie(entry.rva,entry.ordered) < std::tie(k.rva,k.ordered);
    });
    return it != entries.end() && it->rva == key.rva && it->ordered == key.ordered ? &*it : nullptr;
}

std::span<const std::byte> PersistentCache::Segment::record(const Entry& entry) const {
    const auto& source = Payload::from(payload);
    const auto size = entry.size();
    for (auto i = entry.offset/chunk_size; i <= (entry.offset+size-1)/chunk_size; ++i)
        if (!source.verify(i)) return {};
    return {source.data.get()+entry.offset,size};
}

jit::CachedBlockView PersistentCache::Segment::view(const Entry& entry, std::size_t verified_end) const {
    // The forward scan can reuse its last successful batch. For a split
    // record, a failed batch or a random lookup check each chunk instead.
    const auto bytes = entry.offset+entry.size() <= verified_end
        ? std::span<const std::byte>(Payload::from(payload).data.get()+entry.offset,entry.size())
        : record(entry);
    if (bytes.empty()) return {};
    return {entry.length,{reinterpret_cast<const std::uint8_t*>(bytes.data()),entry.source_size},
            bytes.subspan(entry.source_size),true};
}

jit::CachedBlockView PersistentCache::restore(const Key& key) const {
    for (auto segment = segments_.rbegin(); segment != segments_.rend(); ++segment)
        if (const auto* entry = segment->find(key)) return segment->view(*entry);
    return {};
}

void PersistentCache::View::preload(Va pc, bool ordered, const Visitor& visit) {
    if (owner.segments_.empty()) return;
    const auto key = owner.key(pc,ordered,1);
    if (!key) return;
    const Key image{key->identity,key->base,0,ordered};
    if (preloaded.contains(image) || journal.contains(*key)) return;
    const auto hit = owner.restore(*key);
    if (!hit || !visit(pc,hit)) return;
    preloaded.insert(image);
    // Scan the sorted ranges newest first. Advancing one cursor per newer
    // segment avoids a separate heap allocation for every distinct RVA.
    std::array<std::span<const Entry>,max_segments> newer;
    std::size_t ranges = 0;
    for (auto segment = owner.segments_.rbegin(); segment != owner.segments_.rend(); ++segment) {
        const auto entries = segment->image(image);
        if (entries.empty()) continue;
        auto cursors = newer;
        newer[ranges++] = entries;
        const auto& payload = Payload::from(segment->payload);
        const auto& tail = entries.back();
        const auto stop = chunks(tail.offset+tail.size());
        std::size_t prefetched = 0, verified = 0;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->ordered != ordered || it->rva == key->rva ||
                (!journal.empty() && journal.contains({image.identity,image.base,it->rva,ordered}))) continue;
            bool duplicate = false;
            for (std::size_t i = 0; i+1 < ranges; ++i) {
                auto& cursor = cursors[i];
                while (!cursor.empty() && std::tie(cursor.front().rva,cursor.front().ordered) < std::tie(it->rva,it->ordered))
                    cursor = cursor.subspan(1);
                if (!cursor.empty() && cursor.front().rva == it->rva && cursor.front().ordered == it->ordered) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;
            const auto chunk = it->offset/chunk_size;
            if (chunk >= prefetched) {
                prefetched = std::min(stop,chunk+32);
                verified = payload.prefetch(chunk,prefetched-chunk) ? prefetched*chunk_size : 0;
            }
            const auto block = segment->view(*it,verified);
            if (block && !visit(image.base+it->rva,block)) return;
        }
    }
}

jit::CachedBlockView PersistentCache::View::lookup(Va pc, bool ordered) const {
    const auto key = owner.key(pc,ordered,1);
    if (!key) return {};
    if (auto local=journal.find(*key); local!=journal.end()) return jit::CachedBlockView::of(local->second);
    return owner.restore(*key);
}

bool PersistentCache::View::remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                                     std::span<const std::uint32_t> words, bool ordered) {
    if (owner.disabled_ || !valid(pc,length,source.size(),words.size())) return false;
    const auto key = owner.key(pc,ordered,source.size());
    if (!key) return false;
    const auto found = journal.lower_bound(*key);
    const auto previous = found==journal.end() || found->first != *key ? 0 :
        charge(found->second.source.size(),found->second.words.size());
    const auto bytes = charge(source.size(),words.size());
    {
        // Bound the sum of all private journals, independent of thread count.
        std::lock_guard lock(owner.journals_mutex_);
        const auto total = owner.journal_bytes_-previous+bytes;
        const auto count = owner.journal_records_ + !previous;
        if (count > max_records || disk_size(total+sizeof(Header),count) > max_file) return false;
        owner.journal_bytes_=total;
        if (!previous) ++owner.journal_records_;
    }
    // Only the pre-publication lowering buffer is copied. Never read a live
    // arena (whose links may already have been patched by another block).
    journal.insert_or_assign(found,*key,jit::CachedBlock{length,{source.begin(),source.end()},
                                                         {words.begin(),words.end()},false});
    return true;
}

void PersistentCache::save() {
    if (!journal_records_) return;
    // All engines have stopped. Look at the file again under the prefix
    // lock, to keep what other processes have added since.
    const LockedState state(files_.state_directory());
    const auto directory = state.directory.value;
    open(directory,state.device);
    if (disabled_) return;
    struct Item { unsigned length; std::span<const std::byte> source, words; };
    // The usual save has one sorted journal. Keep its references in
    // order without building and destroying another tree of all blocks.
    using Row = std::pair<Key,Item>;
    std::vector<Row> items;
    items.reserve(journal_records_);
    // Merge the already sorted journals. In a tie prefer the first
    // view's translation, unless it is identical to one already on disk.
    struct Cursor {
        Records::const_iterator it, end;
        std::size_t view;
    };
    const auto later = [](const Cursor& a,const Cursor& b) {
        return std::tie(a.it->first,a.view) > std::tie(b.it->first,b.view);
    };
    std::vector<Cursor> journals;
    for (const auto& view : views_) {
        const auto& records = view->journal;
        if (!records.empty()) journals.push_back({records.begin(),records.end(),journals.size()});
    }
    std::make_heap(journals.begin(),journals.end(),later);
    std::size_t size = sizeof(Header);
    while (!journals.empty()) {
        if (journals.size() > 1) std::pop_heap(journals.begin(),journals.end(),later);
        auto& next = journals.back();
        const auto& [key,record] = *next.it;
        if (++next.it == next.end) journals.pop_back();
        else if (journals.size() > 1) std::push_heap(journals.begin(),journals.end(),later);
        if (!items.empty() && items.back().first == key) continue;
        const Item item{record.length,std::as_bytes(std::span(record.source)),std::as_bytes(std::span(record.words))};
        // Another process can have translated the same code.
        const Entry* stored = nullptr;
        std::span<const std::byte> bytes;
        for (auto at = segments_.rbegin(); !stored && at != segments_.rend(); ++at)
            if ((stored = at->find(key))) bytes = at->record(*stored);
        if (!bytes.empty() && stored->length == item.length &&
            std::ranges::equal(bytes.first(stored->source_size),item.source) &&
            std::ranges::equal(bytes.subspan(stored->source_size),item.words)) continue;
        items.emplace_back(key,item);
        size += charge(record.source.size(),record.words.size());
    }
    if (items.empty()) return;
    // Append, or write a file with a single segment. That one prefers this
    // run's translations at capacity, and then the newest ones.
    std::size_t count = items.size();
    for (const auto& segment : segments_) count += segment.index.size();
    const bool whole = segments_.empty() || rejected_ || segments_.size() >= max_segments || count > max_records ||
                       snapshot_size_+disk_size(size,items.size()) > max_file;
    for (auto segment = segments_.rbegin(); whole && segment != segments_.rend(); ++segment) {
        // Merge each older sorted segment in one pass. Capacity is
        // charged to newer records first, even those later in key order.
        std::vector<Row> merged;
        merged.reserve(std::min(max_records,items.size()+segment->index.size()));
        auto current = items.begin();
        auto used = items.size();
        for (const auto& run : segment->runs) {
            for (const auto& entry : segment->index.subspan(run.first,run.count)) {
                const auto bytes = charge(entry.source_size,entry.word_count);
                if (used >= max_records || disk_size(size+bytes,used+1) > max_file) continue;
                const Key key{run.identity,run.base,entry.rva,entry.ordered!=0};
                while (current != items.end() && current->first < key) merged.push_back(*current++);
                if (current != items.end() && current->first == key) continue;
                const auto record = segment->record(entry);
                if (record.empty()) continue; // never sign a failed chunk during compaction
                const Item item{entry.length,record.first(entry.source_size),record.subspan(entry.source_size)};
                merged.emplace_back(key,item);
                size += bytes;
                ++used;
            }
        }
        merged.insert(merged.end(),current,items.end());
        items.swap(merged);
    }
    std::vector<ImageRun> runs;
    for (const auto& [key,item] : items) {
        if (runs.empty() || key.base != runs.back().base || key.identity != runs.back().identity)
            runs.push_back({key.identity,key.base,0});
        ++runs.back().count;
    }
    const auto tag_size = disk_size(size,items.size())-size;
    size -= (items.size()-runs.size())*sizeof(ImageRun);
    // Every byte (including the header and tags) is written below.
    auto storage = std::make_unique_for_overwrite<std::byte[]>(size+tag_size);
    const auto data = std::span(storage.get(),size+tag_size);
    const auto prefixes = std::as_bytes(std::span(runs));
    const auto index = data.subspan(sizeof(Header),prefixes.size()+items.size()*sizeof(DiskEntry));
    std::memcpy(index.data(),prefixes.data(),prefixes.size());
    const auto tags = data.subspan(sizeof(Header)+index.size(),tag_size);
    const auto payload = data.subspan(sizeof(Header)+index.size()+tags.size());
    auto* next = index.data()+prefixes.size();
    std::size_t offset = 0;
    for (const auto& [key,item] : items) {
        const DiskEntry entry{key.rva,key.ordered,static_cast<std::uint16_t>(item.length),
                              static_cast<std::uint16_t>(item.source.size()),
                              static_cast<std::uint16_t>(item.words.size()/sizeof(std::uint32_t))};
        std::memcpy(next,&entry,sizeof entry);
        next += sizeof entry;
        for (const auto part : {item.source,item.words}) {
            std::ranges::copy(part,payload.begin()+static_cast<std::ptrdiff_t>(offset));
            offset += part.size();
        }
    }
    auto sign = [&](std::size_t i) {
        const auto start = i*chunk_size;
        const auto tag = chunk_mac(key_,payload.subspan(start,std::min(chunk_size,payload.size()-start)));
        std::memcpy(tags.data()+i*sizeof(Tag),tag.data(),tag.size());
    };
    const auto tag_count = chunks(payload.size());
    // Keep small saves (including most warm appends) off the global queue.
    if (payload.size() < (4u << 20)) {
        for (std::size_t i = 0; i < tag_count; ++i) sign(i);
    } else {
        // Independent, disjoint tags. Wait for all of them before signing
        // the ordered list, exactly as for a serial v5 segment.
        dispatch_apply_f(tag_count,dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0),&sign,
                         [](void* context,std::size_t i) { (*static_cast<decltype(sign)*>(context))(i); });
    }
    Header header{version,static_cast<unsigned>(items.size()),executable_id(),static_cast<std::uint32_t>(data.size()),
                  static_cast<std::uint32_t>(runs.size()),{}};
    header.mac = mac({std::as_bytes(std::span(&header,1)).first(offsetof(Header,mac)),index,tags});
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
        checked(file.value,state.device,"unsafe translation cache");
        const auto end = static_cast<off_t>(snapshot_size_);
        if (!write_at(file.value,data,end)) {
            ftruncate(file.value,end); // what was there stays valid
            throw FileError(112,"extend translation cache");
        }
    }
    journal_records_=journal_bytes_=0;
}

} // namespace transmute::win64
