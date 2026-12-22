#pragma once

#include "win64/abi/call.hpp"
#include "win64/gui/fonts.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

// AddFontResource and its relatives: a program's own font files and memory
// images join the families GDI, GDI+ and DirectWrite's GDI bridge select
// from. Behaviour follows the Microsoft Learn function descriptions.
namespace transmute::win64::gdi {

using Word = std::uint32_t;
using SystemCall = std::function<Va(Call&, std::string_view, std::initializer_list<Va>)>;

// Bytes of a file named by a guest string, read through the guest's own file
// services so that its drive mapping and sharing rules apply.
inline std::vector<std::uint8_t> read_guest_file(Call& c, const SystemCall& system, const std::u16string& path,
                                                 std::u16string* full = nullptr) {
    struct Block {
        Call& c;
        const SystemCall& system;
        Va address;
        Block(Call& c, const SystemCall& s, Va bytes) : c(c), system(s), address(s(c, "GlobalAlloc", {0, bytes})) {
            if (!address) throw std::bad_alloc();
        }
        ~Block() { system(c, "GlobalFree", {address}); }
    };
    std::vector<std::uint8_t> out;
    constexpr Va names = 0x8000;
    Block name(c, system, names * 2 + 16);
    c.memory.write(name.address, path.c_str(), (path.size() + 1) * 2);
    if (full) {
        const Va target = name.address + names;
        const auto length = system(c, "GetFullPathNameW", {name.address, names / 2, target, 0});
        *full = length && length < names / 2 ? c.wide(target, unsigned(length) + 1) : path;
    }
    // GENERIC_READ, all sharing, OPEN_EXISTING
    const Va file = system(c, "CreateFileW", {name.address, 0x80000000, 7, 0, 3, 0, 0});
    if (file == ~Va{} || !file) return out;
    const Va size = Word(system(c, "GetFileSize", {file, 0}));
    if (size && size < 0x10000000) {
        Block data(c, system, size + 16);
        const Va counter = name.address;
        c.memory.write(counter, Word{});
        if (system(c, "ReadFile", {file, data.address, size, counter, 0})) {
            out.resize(std::min<Va>(size, c.memory.read<Word>(counter)));
            if (!out.empty()) c.memory.read(data.address, out.data(), out.size());
        }
    }
    system(c, "CloseHandle", {file});
    return out;
}

inline bool font_resource(std::string_view name) {
    return name.starts_with("AddFont") || name.starts_with("RemoveFont");
}

inline Va font_resources(std::string_view name, Call& c, const SystemCall& system) {
    auto fail = [&](Word code) { if (code) c.error(code); return Va{}; };
    if (name == "AddFontMemResourceEx") {
        const Va image = c.arg(0), size = Word(c.arg(1)), count = c.arg(3);
        if (!image || !size || !count) return fail(87);
        // A pointer or a size that runs past the image is not a font.
        std::vector<std::uint8_t> bytes(size);
        try {
            c.memory.read(image, bytes.data(), bytes.size());
            c.memory.check_write(count, 4);
        } catch (const MemoryFault&) { return 0; }
        const auto added = offscreen::fonts::add(std::move(bytes), false);
        if (!added.faces) return fail(0);
        c.memory.write(count, Word(added.faces));
        return added.token;
    }
    if (name == "RemoveFontMemResourceEx") {
        if (!c.arg(0)) return fail(87);
        return offscreen::fonts::remove(std::uint64_t(c.arg(0))) ? 1 : fail(87);
    }
    const bool extended = name.find("Ex") != std::string_view::npos, wide = name.ends_with('W');
    const Word flags = extended ? Word(c.arg(1)) : 0;
    if (!c.arg(0) || (flags & ~0x30u)) return fail(87); // FR_PRIVATE, FR_NOT_ENUM
    const auto path = wide ? c.wide(c.arg(0), 0x3000) : acp::decode(c.narrow(c.arg(0), 0x3000));
    if (path.empty()) return fail(87);
    std::u16string full;
    auto bytes = read_guest_file(c, system, path, &full);
    if (bytes.empty() && path.find_first_of(u"\\/:") == path.npos) // a bare name also means the fonts folder
        bytes = read_guest_file(c, system, u"C:\\Windows\\Fonts\\" + path, &full);
    std::ranges::transform(full, full.begin(), [](char16_t ch) { return ch >= u'A' && ch <= u'Z' ? char16_t(ch + 32) : ch; });
    const auto key = utf8(full) + '|' + std::to_string(flags);
    if (name.starts_with("Remove")) return offscreen::fonts::remove(std::string_view(key)) ? 1 : fail(2);
    if (bytes.empty()) return fail(2);
    const auto added = offscreen::fonts::add(std::move(bytes), !(flags & 0x20), key);
    return added.faces ? added.faces : fail(1006); // ERROR_FILE_INVALID
}

} // namespace transmute::win64::gdi
