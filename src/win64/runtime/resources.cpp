#include "win64/runtime/resources.hpp"

#include "win64/abi/call.hpp"
#include "win64/loader/datafile.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <variant>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Word = std::uint16_t;
using Bytes = std::vector<std::uint8_t>;
using Key = std::variant<Dword, std::u16string>;
constexpr Dword high = 0x80000000u;
constexpr Dword rt_string = 6;
constexpr Dword english_us = 0x0409;

struct Error { unsigned code; };
[[noreturn]] void malformed() { throw Error{1812}; }

template<class T>
T field(const std::uint8_t* data, std::size_t size, std::size_t offset) {
    if (offset > size || sizeof(T) > size - offset) malformed();
    T value;
    std::memcpy(&value, data + offset, sizeof(T));
    return value;
}

Key key(Call& c, Va value, bool wide) {
    if (value <= 0xffff) return Dword(value);
    std::u16string name;
    try {
        name = wide ? c.wide(value) : utf16(c.narrow(value));
    } catch (const MemoryFault&) {
        throw;
    } catch (const FileError&) {
        throw;
    } catch (const std::runtime_error&) {
        throw Error{87}; // unterminated guest string
    }
    if (!name.starts_with(u'#')) return fold_case(name);
    if (name.size() == 1) throw Error{87};
    Dword id = 0;
    for (auto ch : std::u16string_view(name).substr(1)) {
        if (ch < '0' || ch > '9') throw Error{87};
        id = id * 10 + (ch - '0');
        if (id > 0xffff) throw Error{87};
    }
    return id;
}

struct Match {
    Dword descriptor;
    ResourceEntry payload;
};

// Three levels per PE/COFF, type -> name -> language. Keep directory
// traversal separate from payload consumers (e.g. VERSIONINFO, STRINGTABLE).
// Reads directly into caller-owned stack buffers without per-node heap copies.
template<class ReadInto>
class Directory {
    PeDirectory dir_;
    const ReadInto& read_;
    std::array<std::pair<Va, Va>, 3> parents_{};
    std::size_t name_budget_ = 8u << 20;
    Va image_size_{}; // nonzero for a mapped image: leaves may point anywhere inside it

    void bounds(Va offset, Va size) const {
        if (offset > dir_.size || size > dir_.size - offset) malformed();
    }

    void outside_tables(Va at, Va end) const {
        for (auto [first, last] : parents_)
            if (at < last && first < end) malformed();
    }

    void read_into(Va offset, void* dst, Va length) const {
        bounds(offset, length);
        if (length) read_(Dword(offset), dst, Dword(length));
    }

    template<class T>
    T read_value(Va offset) const {
        T value;
        read_into(offset, &value, sizeof(T));
        return value;
    }

    bool matches(Va offset, const std::u16string& wanted) {
        if (offset & 1) malformed();
        const auto count = read_value<Word>(offset);
        const auto length = 2u * count;
        if (length > name_budget_) malformed();
        name_budget_ -= length;
        bounds(offset + 2, length);
        if (count <= 128) {
            std::array<char16_t, 128> raw;
            if (count) read_(Dword(offset + 2), raw.data(), length);
            if (count != wanted.size()) return false;
            bool ascii = true;
            for (unsigned i = 0; i < count; ++i) {
                if (raw[i] >= 0x80) { ascii = false; break; }
                const char16_t ch = (raw[i] >= u'A' && raw[i] <= u'Z') ? char16_t(raw[i] + 32) : raw[i];
                if (ch != wanted[i]) return false;
            }
            if (ascii) return true;
            return fold_case({raw.data(), count}) == wanted;
        }
        std::u16string name(count, 0);
        read_(Dword(offset + 2), name.data(), length);
        return fold_case(name) == wanted;
    }

    // Neutral requests use this runtime's en-US UI locale. Prefer an
    // exact LANGID, its neutral sublanguage, then a language-neutral item.
    // Only default-language requests can fall back to another translation.
    static unsigned rank(Dword id, Dword language) {
        const auto requested = language ? language : english_us;
        if (id == requested) return 0;
        if (id == (requested & 0x3ff)) return 1;
        if (!id) return 2;
        return language ? 4 : 3;
    }

    Dword descend(Dword offset, unsigned level, const Key& wanted) {
        std::array<std::uint8_t, 16> header;
        read_into(offset, header.data(), header.size());
        const auto named = field<Word>(header.data(), 16, 12), ids = field<Word>(header.data(), 16, 14);
        const auto count = unsigned(named) + ids;
        const Va start = Va{offset} + 16;
        const Va end = start + 8ull * count;
        bounds(offset, end - offset);
        outside_tables(offset, end);
        parents_[level] = {offset, end};
        const auto* number = std::get_if<Dword>(&wanted);
        const auto first = number ? named : 0u;
        const auto length = number ? ids : named;
        bounds(start + first * 8, 8ull * length);
        Dword selected{};
        unsigned best = 4;
        std::array<std::uint8_t, 64 * 8> chunk;
        for (unsigned done = 0; done < length; ) {
            const unsigned batch = std::min<unsigned>(64, length - done);
            read_(Dword(start + (first + done) * 8), chunk.data(), 8u * batch);
            bool found_best = false;
            for (unsigned i = 0; i < batch; ++i) {
                const auto id = field<Dword>(chunk.data(), 8u * batch, i * 8);
                if (bool(id & high) == bool(number)) malformed();
                if (level == 2) {
                    auto priority = rank(id, *number);
                    if (priority >= best) continue;
                    best = priority;
                } else {
                    if (number ? id != *number : !matches(id & ~high, std::get<std::u16string>(wanted)))
                        continue;
                    best = 0;
                }
                selected = field<Dword>(chunk.data(), 8u * batch, i * 8 + 4);
                if (!best) { found_best = true; break; }
            }
            if (found_best) break;
            done += batch;
        }
        if (best == 4) throw Error{1813 + level};
        if (bool(selected & high) != (level < 2)) malformed();
        auto child = selected & ~high;
        if (child & 3) malformed();
        outside_tables(child, Va{child} + 16);
        return child;
    }

public:
    // Entries of the table at offset, in directory order (names first).
    std::vector<ResourceApi::Listed> entries(Dword offset) {
        std::array<std::uint8_t, 16> header;
        read_into(offset, header.data(), header.size());
        const auto named = field<Word>(header.data(), 16, 12), ids = field<Word>(header.data(), 16, 14);
        const unsigned count = unsigned(named) + ids;
        bounds(Va{offset} + 16, 8ull * count);
        std::vector<ResourceApi::Listed> keys;
        keys.reserve(count);
        std::array<std::uint8_t, 64 * 8> chunk;
        for (unsigned done = 0; done < count; ) {
            const unsigned batch = std::min<unsigned>(64, count - done);
            read_(Dword(Va{offset} + 16 + done * 8), chunk.data(), 8u * batch);
            for (unsigned i = 0; i < batch; ++i) {
                const auto id = field<Dword>(chunk.data(), 8u * batch, i * 8);
                if (!(id & high)) { keys.emplace_back(id); continue; }
                const auto at = id & ~high;
                const auto length = read_value<Word>(at);
                std::u16string name(length, 0);
                if (length) read_into(Va{at} + 2, name.data(), 2u * length);
                keys.emplace_back(std::move(name));
            }
            done += batch;
        }
        return keys;
    }
    Dword child(Dword offset, unsigned level, const Key& wanted) { return descend(offset, level, wanted); }

    // In a mapped image a leaf's OffsetToData is an ordinary RVA, which
    // Windows accepts anywhere in the image (packers such as UPX keep
    // resource data in another section). The returned offset then wraps
    // below the directory; image_offset() recovers the signed distance.
    Directory(PeDirectory directory, const ReadInto& read, Va image_size = 0)
        : dir_(directory), read_(read), image_size_(image_size) {
        if (!dir_.rva || !dir_.size || Va{dir_.rva} + dir_.size > (Va{1} << 32)) malformed();
    }

    Match find(const Key& type, const Key& name, Dword language) {
        auto offset = descend(0, 0, type);
        offset = descend(offset, 1, name);
        offset = descend(offset, 2, language);
        std::array<std::uint8_t, 16> leaf;
        read_into(offset, leaf.data(), leaf.size());
        const auto rva = field<Dword>(leaf.data(), 16, 0), length = field<Dword>(leaf.data(), 16, 4);
        if (field<Dword>(leaf.data(), 16, 12)) malformed();
        if (image_size_ && (rva < dir_.rva || Va{rva} - dir_.rva >= dir_.size)) {
            if (Va{rva} + length > image_size_) malformed();
            return {offset, {rva - dir_.rva, length}};
        }
        if (rva < dir_.rva) malformed();
        const auto data = rva - dir_.rva;
        bounds(data, length);
        const auto end = Va{data} + length;
        outside_tables(data, end);
        if (data < Va{offset} + 16 && offset < end) malformed();
        return {offset, {data, length}};
    }
};

// The 16 strings in RT_STRING blocks are length-prefixed UTF-16. Embedded
// nulls are data. In pointer mode the next length can immediately follow
// the last code unit, so there is no terminator to synthesize in the image.
Va load_string(Call& c, Va root, ResourceEntry block, unsigned slot, bool wide) {
    auto output = c.arg(2);
    int capacity = int(c.arg(3));
    if (capacity < 0 || !output || (!wide && capacity == 0)) throw Error{87};
    Va at = root + block.offset;
    const auto end = at + block.size;
    Word length{};
    for (unsigned i = 0; i <= slot; ++i) {
        if (end - at < 2) malformed();
        length = c.memory.read<Word>(at);
        at += 2;
        if (length * 2u > end - at) malformed();
        if (i < slot) at += length * 2u;
    }
    if (!capacity) {
        c.memory.write(output, at);
        return length;
    }
    // One checked store, including the terminator. An invalid output
    // pointer cannot partially replace a caller's cross-page buffer.
    if (wide) {
        const auto copied = std::min<std::size_t>(length, std::size_t(capacity - 1));
        if (copied <= 255) {
            std::array<char16_t, 256> buf;
            if (copied) c.memory.read(at, buf.data(), 2u * copied);
            buf[copied] = u'\0';
            c.memory.write(output, buf.data(), (copied + 1) * 2);
            return copied;
        }
        std::u16string text(copied, 0);
        c.memory.read(at, text.data(), 2u * copied);
        c.memory.write(output, text.c_str(), (copied + 1) * 2);
        return copied;
    }
    std::string narrow;
    if (length <= 255) {
        std::array<char16_t, 255> buf;
        if (length) c.memory.read(at, buf.data(), 2u * length);
        narrow = utf8({buf.data(), length});
    } else {
        std::u16string text(length, 0);
        c.memory.read(at, text.data(), 2u * length);
        narrow = utf8(text);
    }
    if (narrow.size() >= std::size_t(capacity)) {
        std::size_t n = capacity - 1;
        while (n && (narrow[n] & 0xc0) == 0x80) --n;
        narrow.resize(n);
    }
    c.memory.write(output, narrow.c_str(), narrow.size() + 1);
    return narrow.size();
}

} // namespace

std::optional<ResourceEntry> find_resource(PeDirectory directory, const ResourceReader& read,
                                           unsigned type, unsigned name, unsigned language) {
    try {
        const auto adapter = [&](unsigned offset, void* dst, unsigned length) {
            auto result = read(offset, length);
            if (result.size() != length) malformed();
            std::memcpy(dst, result.data(), length);
        };
        return Directory(directory, adapter).find(type, name, language).payload;
    } catch (const Error&) {
        return std::nullopt;
    }
}

void ResourceApi::set_image(Va base, PeDirectory directory, bool main) {
    std::lock_guard lock(mutex_);
    images_.insert_or_assign(base, Image{directory, base + directory.rva, {}, {}, {}});
    if (main) main_ = base;
}

void ResourceApi::unload(Va base) {
    std::lock_guard lock(mutex_);
    images_.erase(base);
    if (main_ == base) main_ = 0;
}

Va ResourceApi::map_datafile(Memory& memory, VirtualMemory& vm, const PeDataFile& data,
                              std::shared_ptr<File> file) {
    std::lock_guard lock(mutex_);
    const auto base = vm.map_resource(data.size(),data.image(),[&](Va address) {
        data.copy_to(memory,address);
    });
    if (!base) throw FileError(8,"resource mapping limit");
    // Documented LDR_IS_DATAFILE and LDR_IS_IMAGEMAPPING bits. Always
    // look up the exact handle before converting it to a mapping base.
    const auto handle = base | (data.image() ? 2 : 1);
    try {
        images_.emplace(handle,Image{data.resource_directory(),base + data.resource_offset(),
                                     std::move(file),{},{}});
    } catch (...) {
        vm.unmap_resource(base);
        throw;
    }
    return handle;
}

bool ResourceApi::free_datafile(VirtualMemory& vm, Va handle) {
    std::lock_guard lock(mutex_);
    const auto found = images_.find(handle);
    if (found == images_.end() || !found->second.file) return false;
    vm.unmap_resource(handle & ~Va{3});
    images_.erase(found);
    return true;
}

bool ResourceApi::supports(std::string_view name) {
    constexpr std::string_view services[]{
        "FindResourceW", "FindResourceA", "FindResourceExW", "FindResourceExA",
        "LoadResource", "SizeofResource", "LockResource", "FreeResource",
        "LoadStringW", "LoadStringA"
    };
    return std::ranges::find(services, name) != std::end(services);
}

unsigned ResourceApi::list(Call& c, Va module, Va type, Va name, unsigned depth, bool wide,
                           std::vector<Listed>& keys) {
    std::lock_guard lock(mutex_);
    try {
        auto found = images_.find(module ? module : main_);
        if (found == images_.end()) return 1812; // ERROR_RESOURCE_DATA_NOT_FOUND
        const auto& image = found->second;
        const auto root = image.root;
        if (!image.directory.size || !image.directory.rva) return 1812;
        const auto reader = [&](unsigned offset, void* dst, unsigned length) {
            try { c.memory.read(root + offset, dst, length); }
            catch (const MemoryFault&) { malformed(); }
        };
        Directory directory(image.directory, reader);
        Dword offset = 0;
        if (depth >= 1) offset = directory.child(offset, 0, key(c, type, wide));
        if (depth >= 2) offset = directory.child(offset, 1, key(c, name, wide));
        keys = directory.entries(offset);
        return 0;
    } catch (const Error& e) {
        return e.code;
    }
}

std::optional<Va> ResourceApi::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    std::lock_guard lock(mutex_);
    try {
        if (name == "FreeResource") return 0; // Lifetime is tied to the module.
        if (name == "LockResource") {
            auto address = c.arg(0);
            for (const auto& [base, image] : images_)
                if (image.loaded.contains(address)) return address;
            throw Error{6};
        }
        auto base = c.arg(0) ? c.arg(0) : main_;
        auto found = images_.find(base);
        if (found == images_.end()) throw Error{126};
        auto& image = found->second;
        auto dir = image.directory;
        const auto root = image.root;
        if (!dir.size || !dir.rva || root >= (Va{1} << 47) ||
            root + dir.size > (Va{1} << 47)) malformed();
        if (name == "SizeofResource" || name == "LoadResource") {
            auto it = image.info.find(c.arg(1));
            if (it == image.info.end()) throw Error{6};
            if (name == "SizeofResource") return it->second.size;
            // Signed: data can precede the directory in a mapped image.
            auto address = root + Va(std::int64_t(std::int32_t(it->second.offset)));
            image.loaded.insert(address);
            return address;
        }
        const auto reader = [&](unsigned offset, void* dst, unsigned length) {
            try {
                c.memory.read(root + offset, dst, length);
            } catch (const MemoryFault&) {
                malformed();
            }
        };
        // A mapped image's SizeOfImage bounds resource data outside the
        // directory (OptionalHeader.SizeOfImage at e_lfanew + 0x50).
        Va image_size = 0;
        if (!image.file) {
            try {
                const Va base = root - dir.rva;
                image_size = c.memory.read<Dword>(base + c.memory.read<Dword>(base + 0x3c) + 0x50);
            } catch (const MemoryFault&) {}
        }
        Directory directory(dir, reader, image_size);
        auto wide = name.ends_with('W');
        if (name.starts_with("LoadString")) {
            Dword id = Dword(c.arg(1));
            auto result = directory.find(rt_string, id / 16 + 1, 0);
            return load_string(c, root + Va(std::int64_t(std::int32_t(result.payload.offset))),
                               {0, result.payload.size}, id % 16, wide);
        }
        auto ex = name.starts_with("FindResourceEx");
        auto type = key(c, c.arg(ex ? 1 : 2), wide);
        auto resource = key(c, c.arg(ex ? 2 : 1), wide);
        auto result = directory.find(type, resource, ex ? Word(c.arg(3)) : 0);
        auto handle = root + result.descriptor;
        image.info.insert_or_assign(handle, result.payload);
        return handle;
    } catch (const Error& e) {
        c.error(e.code);
    } catch (const MemoryFault&) {
        c.error(998);
    } catch (const FileError& e) {
        c.error(e.code);
    }
    return 0;
}

} // namespace transmute::win64
