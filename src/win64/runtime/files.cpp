#include "win64/runtime/files.hpp"

#include <algorithm>
#include <vector>

namespace transmute::win64 {
namespace {

using View = std::u16string_view;
constexpr View volume = u"volume{5452414e-534d-5554-4500-000000000001}"; // Files::volume_guid, folded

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
    if (input.empty()) throw FileError(3, "empty path");
    if (input.find(u'\0') != input.npos) throw FileError(123, "invalid path");
    if (input.size() > 32767) throw FileError(206, "path too long");
    std::u16string buffer(input);
    std::replace(buffer.begin(), buffer.end(), u'/', u'\\');
    std::u16string_view path(buffer);
    const bool extended = path.starts_with(u"\\\\?\\");
    if (extended || path.starts_with(u"\\\\.\\")) {
        path.remove_prefix(4);
        if (path.size() > volume.size() && fold_case(path.substr(0,volume.size())) == volume &&
            path[volume.size()] == u'\\') path.remove_prefix(volume.size());
        else if (path.size() < 3 || path[1] != u':' || path[2] != u'\\') {
            if (path.size() == 2 && path[1] == u':') throw FileError(5, "unsupported namespace");
            throw FileError(path.empty() && extended ? 123 : fold_case(path.substr(0,4)) == u"unc\\" ? 53 : 2, "no such device");
        }
    }
    if (path.starts_with(u"\\\\")) throw FileError(53, "no network servers");
    if (path.size() > 1 && path[1] == u':') {
        if (path.front() != u'C' && path.front() != u'c') throw FileError(15, "unmapped drive");
        path.remove_prefix(2);
    }
    if (pattern && (path.empty() || path.back() == u'\\')) throw FileError(2, "empty search pattern");
    Path result = path.starts_with(u"\\") ? Path{} : cwd;
    while (!path.empty()) {
        const auto sep = path.find(u'\\');
        auto part = path.substr(0, sep);
        path.remove_prefix(sep == path.npos ? path.size() : sep + 1);
        if (part.empty() || part == u".") continue;
        if (part == u"..") {
            if (!result.empty()) result.pop_back(); // the root is its own parent
            continue;
        }
        if (!extended) while (!part.empty() && (part.back() == u' ' || part.back() == u'.')) part.remove_suffix(1);
        if (part.empty()) throw FileError(123, "invalid path component");
        if (reserved(part)) throw FileError(path.empty() ? 2 : 3, "name of a device");
        if (part.size() > 255) throw FileError(206, "file name too long");
        for (auto ch : part) {
            if (ch < 32 || ch == u':' || ch == u'|' ||
                (std::u16string_view(u"<>\"").find(ch) != View::npos && (!pattern || !path.empty())) ||
                ((ch == u'*' || ch == u'?') && !wildcards && (!pattern || !path.empty())))
                throw FileError(123, "invalid file name");
        }
        if (result.empty() && part.front() == u'.' && fold_case(part) == u".transmute")
            throw FileError(5, "reserved prefix metadata");
        result.emplace_back(part);
    }
    if (pattern && result.empty()) throw FileError(2, "missing search pattern");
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

// GetFullPathName works on the text alone: any drive, server or device is
// fine. https://learn.microsoft.com/dotnet/standard/io/file-path-formats
std::u16string Files::lexical_path(std::u16string_view input, std::u16string_view current) {
    if (input.find_first_not_of(u' ') == input.npos || input.find(u'\0') != input.npos)
        throw FileError(123, "invalid path");
    if (input.size() > 32767) throw FileError(206, "path too long");
    std::u16string text(input);
    std::ranges::replace(text, u'/', u'\\');
    View rest = text;
    std::u16string root;
    std::vector<std::u16string> parts;
    std::size_t fixed = 0; // parts that ".." does not remove
    const bool device = rest.starts_with(u"\\\\.\\") || rest.starts_with(u"\\\\?\\") ||
                        rest == u"\\\\." || rest == u"\\\\?";
    if (device) {
        root = std::u16string(rest.substr(0,3)) + u'\\';
        rest.remove_prefix(std::min<std::size_t>(rest.size(),4));
    } else if (rest.starts_with(u"\\\\")) {
        root = u"\\\\";
        rest.remove_prefix(2);
        fixed = 2; // server and share
    } else {
        const auto slash = rest.find_last_of(u"\\");
        auto name = slash != rest.npos ? rest.substr(slash+1) : rest.size() > 1 && rest[1] == u':' ? rest.substr(2) : rest;
        name = name.substr(0,name.find(u':'));
        if (reserved(name)) {
            name = name.substr(0,name.find(u'.'));
            while (name.back() == u' ') name.remove_suffix(1);
            return u"\\\\.\\" + std::u16string(name);
        }
        bool relative = true;
        if (rest.size() > 1 && rest[1] == u':') {
            const bool other = (rest[0] | 32) != (current[0] | 32);
            relative = !rest.substr(2).starts_with(u'\\') && !other;
            root = relative ? std::u16string(current.substr(0,3)) : std::u16string(rest.substr(0,2)) + u'\\';
            rest.remove_prefix(2);
        } else {
            relative = !rest.starts_with(u'\\');
            root = current.substr(0,3);
        }
        if (relative)
            for (View old = current.substr(3); !old.empty();) {
                const auto end = std::min(old.find(u'\\'),old.size());
                parts.emplace_back(old.substr(0,end));
                old.remove_prefix(std::min(end+1,old.size()));
            }
    }
    bool open = false; // a separator follows the last part
    while (!rest.empty()) {
        const auto end = rest.find(u'\\');
        auto part = rest.substr(0,end);
        const bool last = end == rest.npos;
        rest.remove_prefix(last ? rest.size() : end+1);
        if (part.empty()) { open = true; continue; }
        open = !last;
        if (part == u".") { open = open && !parts.empty(); continue; }
        if (part == u"..") {
            if (parts.size() > fixed) parts.pop_back();
            continue;
        }
        if (last) while (!part.empty() && (part.back() == u' ' || part.back() == u'.')) part.remove_suffix(1);
        else if (part.size() > 1 && part.back() == u'.' && part[part.size()-2] != u'.') part.remove_suffix(1);
        if (part.empty()) open = true;
        else parts.emplace_back(part);
    }
    auto result = root;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) result += u'\\';
        result += parts[i];
    }
    if (open && !parts.empty()) result += u'\\';
    if (result.size() > 32767) throw FileError(206, "absolute path too long");
    return result;
}

// The wildcards of a Win32 search in the terms of NT, as FileSystemName.
// TranslateWin32Expression documents them. Trailing dots and spaces are gone
// from the pattern by now, but "*." still asks for names without extension.
std::u16string Files::search_expression(std::u16string pattern, bool final_dot) {
    const bool bare = final_dot && pattern.ends_with(u'*');
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == u'?') pattern[i] = u'>';
        else if (pattern[i] == u'.' && i + 1 < pattern.size() && (pattern[i+1] == u'*' || pattern[i+1] == u'?'))
            pattern[i] = u'"';
    }
    if (bare) pattern.back() = u'<';
    return pattern;
}

// Match already folded names by the rules of RtlIsNameInExpression:
//   *  any characters
//   ?  one character
//   <  (DOS_STAR) characters up to the last dot of the name, or its end
//   >  (DOS_QM) one character, or nothing before a dot and at the end
//   "  (DOS_DOT) a dot, or nothing at the end
// The entries "." and ".." match as if they were a single character.
bool Files::matches(std::u16string_view pattern, std::u16string_view name) {
    const bool self = name == u"." || name == u"..";
    if (self) name = u".";
    // The places of the pattern reached after each character of the name.
    std::vector<bool> now(pattern.size() + 1), next(pattern.size() + 1);
    const auto last_dot = name.rfind(u'.');
    now[0] = true;
    for (std::size_t n = 0; n <= name.size(); ++n) {
        const bool end = n == name.size();
        const auto ch = end ? u'\0' : name[n];
        next.assign(next.size(), false);
        bool alive = false;
        for (std::size_t p = 0; p < pattern.size(); ++p) {
            if (!now[p]) continue;
            bool skip = false, stay = false, step = false;
            switch (pattern[p]) {
            case u'*': skip = stay = true; break;
            case u'<': skip = true; stay = self || ch != u'.' || n != last_dot; break;
            case u'>': skip = end || ch == u'.'; step = self || ch != u'.'; break;
            case u'"': skip = end; step = ch == u'.'; break;
            case u'?': step = true; break;
            default: step = ch == pattern[p];
            }
            if (skip) now[p+1] = true;
            if (end) continue;
            if (stay) next[p] = alive = true;
            if (step) next[p+1] = alive = true;
        }
        if (end) return now[pattern.size()];
        if (!alive) return false;
        std::swap(now, next);
    }
    return false;
}

} // namespace transmute::win64
