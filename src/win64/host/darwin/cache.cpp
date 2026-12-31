#include "win64/runtime/cache.hpp"
#include "win64/loader/pe.hpp"
#include "win64/runtime/files.hpp"

#include <CommonCrypto/CommonHMAC.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace transmute::win64 {
namespace {
using Bytes = std::vector<std::byte>;
using Id = std::array<std::byte,16>;
constexpr std::size_t max_file = 32u << 20;
constexpr std::size_t max_records = 65536;
// Keep the prefix state name stable for upgrades. The authenticated format
// and runner UUID reject older emitters, layouts and chain metadata.
constexpr unsigned version = 2;
constexpr std::size_t overhead = 2*sizeof(unsigned)+sizeof(Id)+32;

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

struct Reader {
    std::span<const std::byte> data;
    bool read(void* output,std::size_t size) {
        if (size>data.size()) return false;
        std::memcpy(output,data.data(),size);
        data=data.subspan(size);
        return true;
    }
    template<class T> bool read(T& object) { return read(&object,sizeof(T)); }
};

std::size_t charge(std::size_t bytes,std::size_t words) {
    return sizeof(Id)+sizeof(Va)+5*sizeof(std::uint32_t)+bytes+words*sizeof(std::uint32_t);
}

bool valid(Va pc, unsigned length, std::size_t bytes, std::size_t words) {
    return length && length<=64 && bytes>=length && bytes<=15*length &&
           bytes<=page_size-(pc%page_size) && words && words<=16384;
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
    try {
        files_.update_state("blocks-v1",max_file,[&](Bytes& bytes) {
            if (!bytes.empty() && !load(bytes,snapshot_)) {
                snapshot_.clear();
                rejected_=true;
            }
            return false;
        });
    } catch (const FileError& e) {
        if (e.code!=1009) throw;
        rejected_=true;
        // An invalid-sized file cannot be safely loaded or updated in place.
        // Leave that directory entry alone and use memory-only translation.
        disabled_=true;
    }
}

PersistentCache::~PersistentCache() {
    std::fill_n(static_cast<volatile std::byte*>(key_.data()),key_.size(),std::byte{});
}

std::array<std::byte,32> PersistentCache::mac(std::span<const std::byte> bytes) const {
    std::array<std::byte,32> tag{};
    CCHmac(kCCHmacAlgSHA256,key_.data(),key_.size(),bytes.data(),bytes.size(),tag.data());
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
    const auto digest = mac(description);
    Module module{{},image.size()};
    std::copy_n(digest.begin(),module.identity.size(),module.identity.begin());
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

bool PersistentCache::load(std::span<const std::byte> bytes, Records& records) const {
    if (bytes.size()<overhead || bytes.size()>max_file) return false;
    const auto body=bytes.first(bytes.size()-32);
    const auto tag=mac(body);
    if (timingsafe_bcmp(tag.data(),bytes.last(32).data(),tag.size())) return false;
    Reader r{body};
    unsigned format, count;
    Id id;
    if (!r.read(format) || format!=version || !r.read(id) || id!=executable_id() ||
        !r.read(count) || count>max_records) return false;
    for (unsigned i=0;i<count;++i) {
        Key key{};
        unsigned mode, length, source_size, word_count;
        if (!r.read(key.identity) || !r.read(key.base) || !r.read(key.rva) ||
            !r.read(mode) || mode>1 || !r.read(length) || !r.read(source_size) ||
            !r.read(word_count) || key.base>UINT64_MAX-key.rva ||
            !valid(key.base+key.rva,length,source_size,word_count)) return false;
        key.ordered = mode!=0;
        jit::CachedBlock entry{length,{},{},true};
        entry.source.resize(source_size);
        entry.words.resize(word_count);
        if (!r.read(entry.source.data(),source_size) || !r.read(entry.words.data(),word_count*4)) return false;
        if (!records.emplace(key,std::move(entry)).second) return false;
    }
    return r.data.empty();
}

const jit::CachedBlock* PersistentCache::View::lookup(Va pc, bool ordered) const {
    const auto key = owner.key(pc,ordered,1);
    if (!key) return nullptr;
    if (auto local=journal.find(*key); local!=journal.end()) return &local->second;
    const auto& snapshot = owner.snapshot_;
    auto found = snapshot.find(*key);
    return found==snapshot.end() ? nullptr : &found->second;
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
        if (total+overhead>max_file || (!previous && owner.journal_records_>=max_records)) return false;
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
    // All engines have stopped. Prefer this run's translations at capacity.
    // Re-read under the prefix lock to retain other processes' additions.
    Records merged;
    for (auto& view : views_) merged.merge(view->journal);
    snapshot_.clear();
    files_.update_state("blocks-v1",max_file,[&](Bytes& data) {
        if (!data.empty() && !load(data,snapshot_)) snapshot_.clear();
        std::size_t size = overhead;
        for (const auto& [key,record] : merged)
            size+=charge(record.source.size(),record.words.size());
        for (auto it=snapshot_.begin(); it!=snapshot_.end() && merged.size()<max_records;) {
            auto current = it++;
            const auto& record = current->second;
            const auto bytes = charge(record.source.size(),record.words.size());
            if (size+bytes<=max_file && merged.insert(snapshot_.extract(current)).inserted) size+=bytes;
        }
        data.clear();
        data.reserve(size);
        append(data,version);
        append(data,executable_id());
        append(data,static_cast<unsigned>(merged.size()));
        for (const auto& [key,record] : merged) {
            append(data,key.identity);
            append(data,key.base);
            append(data,key.rva);
            append(data,static_cast<unsigned>(key.ordered));
            append(data,record.length);
            append(data,static_cast<unsigned>(record.source.size()));
            append(data,static_cast<unsigned>(record.words.size()));
            const auto source=std::as_bytes(std::span(record.source));
            const auto code=std::as_bytes(std::span(record.words));
            data.insert(data.end(),source.begin(),source.end());
            data.insert(data.end(),code.begin(),code.end());
        }
        append(data,mac(data));
        return true;
    });
    journal_records_=journal_bytes_=0;
}

} // namespace transmute::win64
