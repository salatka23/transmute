#include "win64/runtime/version.hpp"

#include "fx/loader/pe.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

using Bytes = std::vector<std::uint8_t>;
using Word = std::uint16_t;
using Dword = std::uint32_t;
constexpr std::string_view names[] = {
    "GetFileVersionInfoSizeW", "GetFileVersionInfoSizeA", "GetFileVersionInfoW", "GetFileVersionInfoA",
    "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeExA", "GetFileVersionInfoExW", "GetFileVersionInfoExA",
    "VerQueryValueW", "VerQueryValueA"
};

[[noreturn]] void malformed() { throw FileError(13, "invalid version resource"); }

template<class T> T field(const Bytes& data, std::size_t offset) {
    if (offset > data.size() || sizeof(T) > data.size() - offset) malformed();
    T value;
    std::memcpy(&value, data.data() + offset, sizeof(value));
    return value;
}

// All directory offsets are relative to the root. Only IMAGE_RESOURCE_DATA_ENTRY
// uses an RVA for its payload. Read only the three tables and the selected value.
template<class ReadBytes>
Bytes resource(PeDirectory dir, ReadBytes read) {
    if (!dir.size || !dir.rva) throw FileError(1812, "image has no resources");
    auto at = [&](Va offset, std::size_t length) {
        if (offset > dir.size || length > dir.size - offset) malformed();
        return read(offset, length);
    };
    constexpr Dword directory = 0x80000000u;
    std::array<Dword, 3> parents{};
    Dword offset{};
    for (unsigned level = 0; level < 3; ++level) {
        parents[level] = offset;
        const auto header = at(offset, 16);
        const auto named = field<Word>(header, 12), count = field<Word>(header, 14);
        const auto entries = at(Va{offset} + 16 + 8 * named, 8 * count);
        // RT_VERSION, VS_VERSION_INFO, then neutral or the first available
        // language. No satellite .mui file is opened on the host.
        const Dword wanted[] = {16, 1, 0};
        std::optional<Dword> child;
        for (unsigned i = 0; i < count; ++i) {
            const auto id = field<Dword>(entries, i * 8);
            if (id > UINT16_MAX) malformed();
            if (id == wanted[level] || (level == 2 && !child)) {
                child = field<Dword>(entries, i * 8 + 4);
                if (id == wanted[level]) break;
            }
        }
        if (!child) throw FileError(1813 + level, "version resource not found");
        if (bool(*child & directory) != (level < 2)) malformed();
        offset = *child & ~directory;
        if ((offset & 3) || std::ranges::find(parents, offset) != parents.end()) malformed();
    }
    const auto item = at(offset, 16);
    const auto rva = field<Dword>(item, 0), size = field<Dword>(item, 4);
    if (rva < dir.rva || size < 8 || size > 65536) malformed();
    return at(rva - dir.rva, size);
}

Bytes from_file(File& file) {
    namespace pe = transmute::fx::loader;
    const auto size = file.size();
    auto read = [&](Va offset, std::size_t bytes) {
        Bytes data(bytes);
        if (file.read_at(data.data(), data.size(), offset) != bytes) malformed();
        return data;
    };
    pe::PeHeaders headers{};
    std::string why;
    // Large self-extracting installers may have an enormous overlay. Read
    // just the headers and bounded portions of the resource section.
    auto parse = [&](std::size_t amount) {
        return pe::parse_pe_headers(read(0, std::min<Va>(amount, size)), headers, why);
    };
    if ((!parse(4096) && (size <= 4096 || !parse(1 << 20))) ||
        !pe::validate_image_layout(headers, size, why)) throw FileError(193, "invalid PE32+ header");
    const auto dir = headers.dir(pe::dir_resource);
    if (!dir.size || !dir.rva) throw FileError(1812, "image has no resources");
    for (const auto& section : headers.sections) {
        if (section.rva > dir.rva) continue;
        const Va delta = dir.rva - section.rva;
        if (delta + dir.size > section.raw_size) continue;
        const Va base = Va{section.raw_offset} + delta;
        if (base < headers.size_of_headers || base + dir.size > size) malformed();
        return resource({dir.rva, dir.size}, [&](Va offset, std::size_t bytes) {
            return read(base + offset, bytes);
        });
    }
    malformed();
}

std::size_t aligned(std::size_t n) { return (n + 3) & ~std::size_t{3}; }

struct Value {
    std::size_t offset{}, count{}, narrow_offset{}, narrow_count{};
};

// Keep VS_VERSIONINFO intact at the start of the caller's block. Append
// UTF-8 strings so VerQueryValueA can return stable pointers into that same
// guest allocation without modifying strings observed through the W API.
struct VersionBlock {
    Bytes bytes;
    std::optional<Value> result;
    std::u16string query;

    explicit VersionBlock(Bytes source, std::u16string_view path = {})
        : bytes(std::move(source)), query(fold_case(path)) {
        const auto size = field<Word>(bytes, 0);
        if (size > bytes.size() || size < 8) malformed();
        bytes.resize(size);
        node(0, size, 0, {});
    }

    std::size_t node(std::size_t start, std::size_t limit, unsigned depth, std::u16string path) {
        if (depth > 8 || start > limit || limit - start < 8) malformed();
        const auto length = field<Word>(bytes, start);
        const auto count = field<Word>(bytes, start + 2);
        const auto type = field<Word>(bytes, start + 4);
        const auto end = start + length;
        if (length < 8 || end > limit || type > 1) malformed();
        std::u16string key;
        auto at = start + 6;
        for (;;) {
            if (at + 2 > end) malformed();
            const auto c = field<char16_t>(bytes, at);
            at += 2;
            if (!c) break;
            if (c == u'\\') malformed();
            key.push_back(c);
        }
        if (key.empty()) malformed();
        if (depth) path += u"\\" + fold_case(key);
        else if (key != u"VS_VERSION_INFO" || type || (count && count != 52)) malformed();
        const auto offset = aligned(at);
        const auto size = count * (type ? 2u : 1u);
        if (size && (offset > end || size > end - offset)) malformed();
        if (!depth && count && field<Dword>(bytes, offset) != 0xfeef04bd) malformed();
        Value value{offset, count};
        if (type && count) {
            std::u16string text(count, 0);
            std::memcpy(text.data(), bytes.data() + offset, size);
            auto narrow = utf8(text);
            value.narrow_offset = bytes.size();
            value.narrow_count = narrow.size();
            bytes.insert(bytes.end(), narrow.begin(), narrow.end());
        }
        if (count && (depth ? path == query : query == u"\\")) result = value;
        for (auto next = aligned(offset + size); next < end;)
            next = aligned(node(next, end, depth + 1, path));
        return end;
    }
};

Va query_value(Call& call, bool wide) {
    auto& memory = call.memory;
    const auto base = call.arg(0);
    const auto query = wide ? call.wide(call.arg(1)) : utf16(call.narrow(call.arg(1)));
    Bytes raw(memory.read<Word>(base));
    if (raw.size() < 8) malformed();
    memory.read(base, raw.data(), raw.size());
    VersionBlock block(std::move(raw), query);
    if (!block.result) {
        memory.write(call.arg(3), 0u);
        throw FileError(1814, "version key not found");
    }
    auto value = *block.result;
    if (!wide && value.narrow_count) {
        // A truncated or guest-edited block may no longer contain the UTF-8
        // copy. Never manufacture a pointer into unrelated guest storage.
        Bytes check(value.narrow_count);
        memory.read(base + value.narrow_offset, check.data(), check.size());
        if (!std::equal(check.begin(), check.end(), block.bytes.begin() + value.narrow_offset)) malformed();
        value.offset = value.narrow_offset;
        value.count = value.narrow_count;
    }
    memory.write(call.arg(2), base + value.offset);
    memory.write(call.arg(3), Dword(value.count));
    return 1;
}

} // namespace

void VersionApi::set_image(std::u16string_view name, const Memory& memory, Va base, PeDirectory dir) {
    image_name_ = fold_case(name);
    image_version_.clear();
    try {
        auto raw = resource(dir, [&](Va offset, std::size_t length) {
            Bytes data(length);
            memory.read(base + dir.rva + offset, data.data(), data.size());
            return data;
        });
        image_version_ = VersionBlock(std::move(raw)).bytes;
        image_error_ = 0;
    } catch (const FileError& error) {
        image_error_ = error.code;
    } catch (const MemoryFault&) {
        image_error_ = 13;
    }
}

bool VersionApi::supports(std::string_view name) {
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> VersionApi::dispatch(std::string_view name, Call& call) const {
    if (!supports(name)) return std::nullopt;
    try {
        const bool wide = name.ends_with('W');
        if (name.starts_with("VerQueryValue")) return query_value(call, wide);
        const unsigned first = name.substr(0, name.size() - 1).ends_with("Ex") ? 1 : 0;
        if (first && (Dword(call.arg(0)) & ~7u)) throw FileError(87, "unsupported version flags");
        const auto address = call.arg(first);
        const bool size_only = name.starts_with("GetFileVersionInfoSize");
        if (size_only && call.arg(first + 1)) call.memory.write(call.arg(first + 1), 0u);
        const auto path = files_.absolute(wide ? call.wide(address) : utf16(call.narrow(address)));
        Bytes other;
        const Bytes* block = &image_version_;
        if (fold_case(path) == image_name_) {
            if (image_error_) throw FileError(image_error_, "no valid image version data");
        } else {
            auto file = files_.open(path, 0x80000000u, 7, 3);
            other = VersionBlock(from_file(*file)).bytes;
            block = &other;
        }
        if (size_only) return block->size();
        const auto bytes = std::min<std::size_t>(block->size(), Dword(call.arg(first + 2)));
        if (!bytes) throw FileError(122, "empty version buffer");
        call.memory.write(call.arg(first + 3), block->data(), bytes);
        return 1;
    } catch (const FileError& error) {
        call.error(error.code);
    } catch (const MemoryFault&) {
        call.error(998);
    } catch (const std::bad_alloc&) {
        call.error(8);
    }
    return 0;
}

} // namespace transmute::win64
