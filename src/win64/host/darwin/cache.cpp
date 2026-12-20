#include "win64/runtime/cache.hpp"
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
constexpr unsigned version = 1;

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
    return 32 + bytes + words*sizeof(std::uint32_t);
}
}

PersistentCache::PersistentCache(Files& files,const std::filesystem::path& prefix,Va base,Va size)
    : files_(files), base_(base), size_(size) {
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
            if (!bytes.empty() && !load(bytes)) {
                records_.clear();
                footprint_=0;
                rejected_=true;
            }
            return false;
        });
    } catch (const FileError& e) {
        if (e.code!=1009) throw;
        rejected_=true;
        // An invalid-sized file cannot be safely loaded or updated in place.
        // Leave that directory entry alone and use memory-only translation.
        size_=0;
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

bool PersistentCache::load(std::span<const std::byte> bytes) {
    if (bytes.size()<32) return false;
    const auto body=bytes.first(bytes.size()-32);
    const auto tag=mac(body);
    if (timingsafe_bcmp(tag.data(),bytes.last(32).data(),tag.size())) return false;
    Reader r{body};
    unsigned format, count;
    Id id;
    if (!r.read(format) || format!=version || !r.read(id) || id!=executable_id() ||
        !r.read(count) || count>max_records) return false;
    for (unsigned i=0;i<count;++i) {
        Va pc;
        unsigned length, source_size, word_count;
        if (!r.read(pc) || !r.read(length) || !r.read(source_size) || !r.read(word_count) ||
            !length || length>64 || source_size<length || source_size>15*length ||
            !word_count || word_count>16384 || source_size>page_size-(pc%page_size)) return false;
        jit::CachedBlock entry{length,{},{},true};
        entry.source.resize(source_size);
        entry.words.resize(word_count);
        if (!r.read(entry.source.data(),source_size) || !r.read(entry.words.data(),word_count*4)) return false;
        if (pc<base_ || pc-base_>=size_ || source_size>size_-(pc-base_)) continue;
        if (!records_.emplace(pc,std::move(entry)).second) return false;
        footprint_+=charge(source_size,word_count);
    }
    return r.data.empty();
}

const jit::CachedBlock* PersistentCache::lookup(Va pc) const {
    const auto found=records_.find(pc);
    return found==records_.end() ? nullptr : &found->second;
}

bool PersistentCache::remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                               std::span<const std::uint32_t> words) {
    if (pc<base_ || pc-base_>=size_ || source.size()>size_-(pc-base_) ||
        words.size()>16384 || records_.size()>=max_records) return false;
    const auto bytes=charge(source.size(),words.size());
    if (footprint_+bytes+64>max_file) return false;
    auto& value=records_[pc];
    if (!value.words.empty()) footprint_-=charge(value.source.size(),value.words.size());
    value.from_disk=false;
    value.length=length;
    value.source.assign(source.begin(),source.end());
    value.words.assign(words.begin(),words.end());
    footprint_+=bytes;
    dirty_=true;
    return true;
}

void PersistentCache::save() {
    if (!dirty_) return;
    Bytes data;
    data.reserve(footprint_+64);
    append(data,version);
    append(data,executable_id());
    append(data,static_cast<unsigned>(records_.size()));
    for (auto& [pc,record] : records_) {
        append(data,pc);
        append(data,record.length);
        append(data,static_cast<unsigned>(record.source.size()));
        append(data,static_cast<unsigned>(record.words.size()));
        const auto source=std::as_bytes(std::span(record.source));
        const auto code=std::as_bytes(std::span(record.words));
        data.insert(data.end(),source.begin(),source.end());
        data.insert(data.end(),code.begin(),code.end());
    }
    append(data,mac(data));
    files_.update_state("blocks-v1",max_file,[&](Bytes& output) {
        output=std::move(data);
        return true;
    });
    dirty_=false;
}

} // namespace transmute::win64
