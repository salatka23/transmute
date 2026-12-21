#include "win64/runtime/files.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace {

[[noreturn]] void malformed() { throw FileError(1113, "Unicode conversion"); }

bool reserved(std::u16string_view name) {
    auto stem = name.substr(0, name.find(u'.'));
    while (!stem.empty() && stem.back() == u' ') stem.remove_suffix(1);
    if (stem.size() > 7) return false;
    std::u16string device(stem);
    for (auto& ch : device) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    if (device == u"CON" || device == u"PRN" || device == u"AUX" || device == u"NUL" ||
        device == u"CONIN$" || device == u"CONOUT$") return true;
    return device.size() == 4 && (device.starts_with(u"COM") || device.starts_with(u"LPT")) &&
           std::u16string_view(u"123456789¹²³").find(device.back()) != std::u16string_view::npos;
}

} // namespace

bool Files::null_device(std::u16string_view path) {
    if (path.starts_with(u"\\\\.\\") || path.starts_with(u"\\\\?\\")) path.remove_prefix(4);
    const auto slash = path.find_last_of(u"\\/");
    if (slash != path.npos) path.remove_prefix(slash + 1);
    else if (path.size() > 1 && path[1] == u':') path.remove_prefix(2);
    while (!path.empty() && (path.back() == u':' || path.back() == u' ')) path.remove_suffix(1);
    auto stem = path.substr(0, path.find(u'.'));
    while (!stem.empty() && stem.back() == u' ') stem.remove_suffix(1);
    if (stem.size() != 3) return false;
    auto upper = [](char16_t ch) { return ch >= 'a' && ch <= 'z' ? char16_t(ch - 32) : ch; };
    return upper(stem[0]) == u'N' && upper(stem[1]) == u'U' && upper(stem[2]) == u'L';
}

FileError::FileError(unsigned code, const char* operation)
    : std::runtime_error(std::string(operation) + " (Win32 error " + std::to_string(code) + ")"), code(code) {}

std::string utf8(std::u16string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00) {
            if (++i == text.size() || text[i] < 0xdc00 || text[i] > 0xdfff) malformed();
            c = 0x10000 + ((c - 0xd800) << 10) + text[i] - 0xdc00;
        } else if (c >= 0xdc00 && c <= 0xdfff) malformed();
        if (c <= 0x7f) {
            result.push_back(static_cast<char>(c));
            continue;
        }
        const unsigned extra = c <= 0x7ff ? 1 : c <= 0xffff ? 2 : 3;
        const unsigned lead = extra == 1 ? 0xc0 : extra == 2 ? 0xe0 : 0xf0;
        result.push_back(static_cast<char>(lead | (c >> (6 * extra))));
        for (auto n = extra; n; --n)
            result.push_back(static_cast<char>(0x80 | ((c >> (6 * (n - 1))) & 0x3f)));
    }
    return result;
}

std::u16string utf16(std::string_view text) {
    std::u16string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        auto first = static_cast<unsigned char>(text[i++]);
        if (first < 0x80) {
            result.push_back(first);
            continue;
        }
        if (first < 0xc2 || first > 0xf4) malformed();
        const unsigned extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        std::uint32_t c = first & (0x3f >> extra);
        for (auto n = extra; n; --n) {
            if (i == text.size()) malformed();
            auto next = static_cast<unsigned char>(text[i++]);
            if ((next & 0xc0) != 0x80) malformed();
            c = (c << 6) | (next & 0x3f);
        }
        if ((extra == 2 && c < 0x800) || (extra == 3 && c < 0x10000) ||
            (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) malformed();
        if (c >= 0x10000) {
            c -= 0x10000;
            result.push_back(static_cast<char16_t>(0xd800 | (c >> 10)));
            c = 0xdc00 | (c & 0x3ff);
        }
        result.push_back(static_cast<char16_t>(c));
    }
    return result;
}

Files::Path Files::resolve(std::u16string_view input, const Path& cwd, bool pattern, bool wildcards) {
    if (input.empty() || input.find(u'\0') != input.npos) throw FileError(123, "invalid path");
    if (input.size() > 32767) throw FileError(206, "path too long");
    std::u16string buffer(input);
    std::replace(buffer.begin(), buffer.end(), u'/', u'\\');
    std::u16string_view path(buffer);
    const bool extended = path.starts_with(u"\\\\?\\");
    if (extended) {
        path.remove_prefix(4);
        if (path.size() < 3 || path[1] != u':' || path[2] != u'\\') throw FileError(5, "unsupported namespace");
    }
    if (path.starts_with(u"\\\\")) throw FileError(5, "network and device paths are disabled");
    if (path.size() > 1 && path[1] == u':') {
        if (path.front() != u'C' && path.front() != u'c') throw FileError(15, "unmapped drive");
        path.remove_prefix(2);
    }
    if (pattern && (path.empty() || path.back() == u'\\')) throw FileError(123, "empty search pattern");
    Path result = path.starts_with(u"\\") ? Path{} : cwd;
    while (!path.empty()) {
        const auto sep = path.find(u'\\');
        auto part = path.substr(0, sep);
        path.remove_prefix(sep == path.npos ? path.size() : sep + 1);
        if (part.empty() || part == u".") continue;
        if (part == u"..") {
            if (result.empty()) throw FileError(5, "path outside drive");
            result.pop_back();
            continue;
        }
        if (!extended) while (!part.empty() && (part.back() == u' ' || part.back() == u'.')) part.remove_suffix(1);
        if (part.empty() || reserved(part)) throw FileError(123, "invalid path component");
        if (part.size() > 255) throw FileError(206, "file name too long");
        for (auto ch : part) {
            if (ch < 32 || std::u16string_view(u"<>:\"|").find(ch) != part.npos ||
                ((ch == u'*' || ch == u'?') && !wildcards && (!pattern || !path.empty())))
                throw FileError(123, "invalid file name");
        }
        if (result.empty() && part.front() == u'.' && fold_case(part) == u".transmute")
            throw FileError(5, "reserved prefix metadata");
        result.emplace_back(part);
    }
    if (pattern && result.empty()) throw FileError(123, "missing search pattern");
    if (full_name(result).size() > 32767) throw FileError(206, "absolute path too long");
    return result;
}

std::u16string Files::full_name(const Path& path) {
    std::u16string name = u"C:\\";
    for (const auto& part : path) {
        if (name.size() > 3) name.push_back(u'\\');
        name += part;
    }
    return name;
}

// Match already folded names. An extensionless file also matches *.* and
// name.*. Retry from the most recent star without recursively expanding it.
bool Files::matches(std::u16string_view pattern, std::u16string_view name) {
    if (pattern.ends_with(u".*") && name.find(u'.') == name.npos) pattern.remove_suffix(2);
    std::size_t p = 0, n = 0, star = pattern.npos, retry = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == u'*') {
            star = p++;
            retry = n;
        } else if (p < pattern.size() && (pattern[p] == u'?' || pattern[p] == name[n])) {
            ++p;
            ++n;
        } else if (star != pattern.npos) {
            p = star + 1;
            n = ++retry;
        } else return false;
    }
    while (p < pattern.size() && pattern[p] == u'*') ++p;
    return p == pattern.size();
}

} // namespace transmute::win64
