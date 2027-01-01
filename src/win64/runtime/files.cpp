#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace transmute::win64 {
namespace {

using View = std::u16string_view;
constexpr View volume_upper = u"VOLUME{5452414E-534D-5554-4500-000000000001}";

[[noreturn]] void malformed() { throw FileError(1113, "Unicode conversion"); }

constexpr bool is_sep(char16_t ch) noexcept { return ch == u'\\' || ch == u'/'; }

constexpr char16_t ascii_upper(char16_t ch) noexcept {
    return ch >= u'a' && ch <= u'z' ? static_cast<char16_t>(ch - 32) : ch;
}

bool iequals_ascii(View s, View upper_lit) noexcept {
    if (s.size() != upper_lit.size()) return false;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (ascii_upper(s[i]) != upper_lit[i]) return false;
    return true;
}

std::size_t find_sep(View s) noexcept {
    const char16_t* p = s.data();
    const std::size_t n = s.size();
    for (std::size_t i = 0; i < n; ++i)
        if (p[i] == u'\\' || p[i] == u'/') return i;
    return View::npos;
}

std::size_t find_last_sep(View s) noexcept {
    const char16_t* p = s.data();
    for (std::size_t i = s.size(); i > 0; --i)
        if (p[i - 1] == u'\\' || p[i - 1] == u'/') return i - 1;
    return View::npos;
}

bool reserved(std::u16string_view name) noexcept {
    const auto dot = name.find(u'.');
    auto stem = dot == View::npos ? name : name.substr(0, dot);
    while (!stem.empty() && stem.back() == u' ') stem.remove_suffix(1);
    switch (stem.size()) {
    case 3:
        switch (ascii_upper(stem[0])) {
        case u'C': return ascii_upper(stem[1]) == u'O' && ascii_upper(stem[2]) == u'N';
        case u'P': return ascii_upper(stem[1]) == u'R' && ascii_upper(stem[2]) == u'N';
        case u'A': return ascii_upper(stem[1]) == u'U' && ascii_upper(stem[2]) == u'X';
        case u'N': return ascii_upper(stem[1]) == u'U' && ascii_upper(stem[2]) == u'L';
        default: return false;
        }
    case 4: {
        const auto c0 = ascii_upper(stem[0]);
        if ((c0 == u'C' && ascii_upper(stem[1]) == u'O' && ascii_upper(stem[2]) == u'M') ||
            (c0 == u'L' && ascii_upper(stem[1]) == u'P' && ascii_upper(stem[2]) == u'T')) {
            const auto last = stem[3];
            return (last >= u'1' && last <= u'9') || last == 0x00b9 || last == 0x00b2 || last == 0x00b3;
        }
        return false;
    }
    case 6:
        return iequals_ascii(stem, u"CONIN$");
    case 7:
        return iequals_ascii(stem, u"CONOUT$");
    default:
        return false;
    }
}

constexpr bool is_wildcard(char16_t ch) noexcept {
    return ch == u'*' || ch == u'?' || ch == u'<' || ch == u'>' || ch == u'"';
}

bool has_wildcard(View s) noexcept {
    for (char16_t ch : s)
        if (is_wildcard(ch)) return true;
    return false;
}

} // namespace

bool Files::null_device(std::u16string_view path) {
    if (path.starts_with(u"\\\\.\\") || path.starts_with(u"\\\\?\\")) path.remove_prefix(4);
    const auto slash = find_last_sep(path);
    if (slash != path.npos) path.remove_prefix(slash + 1);
    else if (path.size() > 1 && path[1] == u':') path.remove_prefix(2);
    while (!path.empty() && (path.back() == u':' || path.back() == u' ')) path.remove_suffix(1);
    const auto dot = path.find(u'.');
    auto stem = dot == path.npos ? path : path.substr(0, dot);
    while (!stem.empty() && stem.back() == u' ') stem.remove_suffix(1);
    return stem.size() == 3 &&
           ascii_upper(stem[0]) == u'N' && ascii_upper(stem[1]) == u'U' && ascii_upper(stem[2]) == u'L';
}

FileError::FileError(unsigned code, const char* operation)
    : std::runtime_error(std::string(operation) + " (Win32 error " + std::to_string(code) + ")"), code(code) {}

std::string utf8(std::u16string_view text) {
    const std::size_t n = text.size();
    if (!n) return {};
    std::string result(n, '\0');
    const char16_t* src = text.data();
    char* dst = result.data();
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        const char16_t c0 = src[i], c1 = src[i + 1], c2 = src[i + 2], c3 = src[i + 3];
        if ((c0 | c1 | c2 | c3) >= 0x80) break;
        dst[i] = static_cast<char>(c0);
        dst[i + 1] = static_cast<char>(c1);
        dst[i + 2] = static_cast<char>(c2);
        dst[i + 3] = static_cast<char>(c3);
    }
    for (; i < n; ++i) {
        const char16_t c = src[i];
        if (c >= 0x80) break;
        dst[i] = static_cast<char>(c);
    }
    if (i == n) return result;
    result.resize(i);
    result.reserve(n + (n - i));
    for (; i < n; ++i) {
        std::uint32_t c = src[i];
        if (c >= 0xd800 && c < 0xdc00) {
            if (++i == n || src[i] < 0xdc00 || src[i] > 0xdfff) malformed();
            c = 0x10000 + ((c - 0xd800) << 10) + src[i] - 0xdc00;
        } else if (c >= 0xdc00 && c <= 0xdfff) malformed();
        if (c <= 0x7f) {
            result.push_back(static_cast<char>(c));
            continue;
        }
        const unsigned extra = c <= 0x7ff ? 1 : c <= 0xffff ? 2 : 3;
        const unsigned lead = extra == 1 ? 0xc0 : extra == 2 ? 0xe0 : 0xf0;
        result.push_back(static_cast<char>(lead | (c >> (6 * extra))));
        for (auto k = extra; k; --k)
            result.push_back(static_cast<char>(0x80 | ((c >> (6 * (k - 1))) & 0x3f)));
    }
    return result;
}

std::u16string utf16(std::string_view text) {
    const std::size_t n = text.size();
    if (!n) return {};
    std::u16string result(n, u'\0');
    const auto* src = reinterpret_cast<const unsigned char*>(text.data());
    char16_t* dst = result.data();
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        const unsigned char c0 = src[i], c1 = src[i + 1], c2 = src[i + 2], c3 = src[i + 3];
        if ((c0 | c1 | c2 | c3) & 0x80) break;
        dst[i] = c0;
        dst[i + 1] = c1;
        dst[i + 2] = c2;
        dst[i + 3] = c3;
    }
    for (; i < n; ++i) {
        const unsigned char c = src[i];
        if (c & 0x80) break;
        dst[i] = c;
    }
    if (i == n) return result;
    result.resize(i);
    while (i < n) {
        const unsigned char first = src[i++];
        if (first < 0x80) {
            result.push_back(first);
            continue;
        }
        if (first < 0xc2 || first > 0xf4) malformed();
        const unsigned extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        std::uint32_t c = first & (0x3f >> extra);
        for (auto k = extra; k; --k) {
            if (i == n) malformed();
            const unsigned char next = src[i++];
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
    View path = input;
    const bool two_sep = path.size() >= 2 && is_sep(path[0]) && is_sep(path[1]);
    const bool extended = two_sep && path.size() >= 4 && path[2] == u'?' && is_sep(path[3]);
    const bool device_ns = two_sep && path.size() >= 4 && path[2] == u'.' && is_sep(path[3]);
    if (extended || device_ns) {
        path.remove_prefix(4);
        if (path.size() > volume_upper.size() && iequals_ascii(path.substr(0, volume_upper.size()), volume_upper) &&
            is_sep(path[volume_upper.size()])) {
            path.remove_prefix(volume_upper.size());
        } else if (path.size() < 3 || path[1] != u':' || !is_sep(path[2])) {
            if (path.size() == 2 && path[1] == u':') throw FileError(5, "unsupported namespace");
            const bool is_unc = path.size() >= 4 && iequals_ascii(path.substr(0, 3), u"UNC") && is_sep(path[3]);
            throw FileError(path.empty() && extended ? 123 : is_unc ? 53 : 2, "no such device");
        }
    }
    if (path.size() >= 2 && is_sep(path[0]) && is_sep(path[1])) throw FileError(53, "no network servers");
    if (path.size() > 1 && path[1] == u':') {
        if (path.front() != u'C' && path.front() != u'c') throw FileError(15, "unmapped drive");
        path.remove_prefix(2);
    }
    if (pattern && (path.empty() || is_sep(path.back()))) throw FileError(2, "empty search pattern");
    Path result;
    if (!path.empty() && is_sep(path.front())) {
        result.reserve(8);
    } else {
        result = cwd;
    }
    while (!path.empty()) {
        const auto sep = find_sep(path);
        auto part = sep == View::npos ? path : path.substr(0, sep);
        path.remove_prefix(sep == View::npos ? path.size() : sep + 1);
        if (part.empty() || (part.size() == 1 && part[0] == u'.')) continue;
        if (part.size() == 2 && part[0] == u'.' && part[1] == u'.') {
            if (!result.empty()) result.pop_back(); // the root is its own parent
            continue;
        }
        if (!extended) while (!part.empty() && (part.back() == u' ' || part.back() == u'.')) part.remove_suffix(1);
        if (part.empty()) throw FileError(123, "invalid path component");
        if (reserved(part)) throw FileError(path.empty() ? 2 : 3, "name of a device");
        if (part.size() > 255) throw FileError(206, "file name too long");
        const bool allow_dos_wild = pattern && path.empty();
        const bool allow_wild = wildcards || allow_dos_wild;
        bool non_ascii = false;
        for (char16_t ch : part) {
            if (ch < 32 || ch == u':' || ch == u'|' ||
                ((ch == u'<' || ch == u'>' || ch == u'"') && !allow_dos_wild) ||
                ((ch == u'*' || ch == u'?') && !allow_wild))
                throw FileError(123, "invalid file name");
            if (ch >= 128) non_ascii = true;
        }
        if (result.empty() && part.front() == u'.') {
            if (!non_ascii) {
                if (part.size() == 10 && iequals_ascii(part, u".TRANSMUTE"))
                    throw FileError(5, "reserved prefix metadata");
            } else if (fold_case(part) == u".transmute") {
                throw FileError(5, "reserved prefix metadata");
            }
        }
        result.emplace_back(part);
    }
    if (pattern && result.empty()) throw FileError(2, "missing search pattern");
    std::size_t total_len = 3; // "C:\\"
    for (std::size_t i = 0; i < result.size(); ++i)
        total_len += result[i].size() + (i ? 1 : 0);
    if (total_len > 32767) throw FileError(206, "absolute path too long");
    return result;
}

std::u16string Files::full_name(const Path& path) {
    std::size_t total = 3;
    for (std::size_t i = 0; i < path.size(); ++i) total += path[i].size() + (i ? 1 : 0);
    std::u16string name;
    name.reserve(total);
    name.append(u"C:\\");
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i) name.push_back(u'\\');
        name.append(path[i]);
    }
    return name;
}

// GetFullPathName works on the text alone: any drive, server or device is
// fine. https://learn.microsoft.com/dotnet/standard/io/file-path-formats
std::u16string Files::lexical_path(std::u16string_view input, std::u16string_view current) {
    if (input.find_first_not_of(u' ') == input.npos || input.find(u'\0') != input.npos)
        throw FileError(123, "invalid path");
    if (input.size() > 32767) throw FileError(206, "path too long");
    View rest = input;
    std::array<char16_t, 4> root_buf{};
    std::size_t root_len = 0;
    std::vector<View> parts;
    parts.reserve(12);
    std::size_t fixed = 0; // parts that ".." does not remove
    const bool two_sep = rest.size() >= 2 && is_sep(rest[0]) && is_sep(rest[1]);
    const bool device = two_sep && rest.size() >= 3 && (rest[2] == u'.' || rest[2] == u'?') &&
                        (rest.size() == 3 || is_sep(rest[3]));
    if (device) {
        root_buf = {u'\\', u'\\', rest[2], u'\\'};
        root_len = 4;
        rest.remove_prefix(std::min<std::size_t>(rest.size(), 4));
    } else if (two_sep) {
        root_buf = {u'\\', u'\\', 0, 0};
        root_len = 2;
        rest.remove_prefix(2);
        fixed = 2; // server and share
    } else {
        const auto slash = find_last_sep(rest);
        auto name = slash != rest.npos ? rest.substr(slash + 1)
                    : (rest.size() > 1 && rest[1] == u':' ? rest.substr(2) : rest);
        const auto colon = name.find(u':');
        if (colon != View::npos) name = name.substr(0, colon);
        if (reserved(name)) {
            const auto dot = name.find(u'.');
            if (dot != View::npos) name = name.substr(0, dot);
            while (!name.empty() && name.back() == u' ') name.remove_suffix(1);
            std::u16string dev;
            dev.reserve(4 + name.size());
            dev.append(u"\\\\.\\");
            dev.append(name);
            return dev;
        }
        bool relative = true;
        if (rest.size() > 1 && rest[1] == u':') {
            const bool other = (rest[0] | 32) != (current[0] | 32);
            const bool starts_sep = rest.size() > 2 && is_sep(rest[2]);
            relative = !starts_sep && !other;
            root_buf = {relative ? current[0] : rest[0], u':', u'\\', 0};
            root_len = 3;
            rest.remove_prefix(2);
        } else {
            relative = !(!rest.empty() && is_sep(rest[0]));
            root_buf = {current[0], u':', u'\\', 0};
            root_len = 3;
        }
        if (relative) {
            for (View old = current.substr(3); !old.empty();) {
                const auto sep = old.find(u'\\');
                if (sep == View::npos) {
                    parts.push_back(old);
                    break;
                }
                parts.push_back(old.substr(0, sep));
                old.remove_prefix(sep + 1);
            }
        }
    }
    bool open = false; // a separator follows the last part
    while (!rest.empty()) {
        const auto end = find_sep(rest);
        const bool last = end == View::npos;
        auto part = last ? rest : rest.substr(0, end);
        rest.remove_prefix(last ? rest.size() : end + 1);
        if (part.empty()) { open = true; continue; }
        open = !last;
        if (part.size() == 1 && part[0] == u'.') { open = open && !parts.empty(); continue; }
        if (part.size() == 2 && part[0] == u'.' && part[1] == u'.') {
            if (parts.size() > fixed) parts.pop_back();
            continue;
        }
        if (last) while (!part.empty() && (part.back() == u' ' || part.back() == u'.')) part.remove_suffix(1);
        else if (part.size() > 1 && part.back() == u'.' && part[part.size() - 2] != u'.') part.remove_suffix(1);
        if (part.empty()) open = true;
        else parts.push_back(part);
    }
    std::size_t total = root_len;
    for (std::size_t i = 0; i < parts.size(); ++i) total += parts[i].size() + (i ? 1 : 0);
    if (open && !parts.empty()) ++total;
    if (total > 32767) throw FileError(206, "absolute path too long");
    std::u16string result;
    result.reserve(total);
    result.append(root_buf.data(), root_len);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) result.push_back(u'\\');
        result.append(parts[i]);
    }
    if (open && !parts.empty()) result.push_back(u'\\');
    return result;
}

// The wildcards of a Win32 search in the terms of NT, as FileSystemName.
// TranslateWin32Expression documents them. Trailing dots and spaces are gone
// from the pattern by now, but "*." still asks for names without extension.
std::u16string Files::search_expression(std::u16string pattern, bool final_dot) {
    const bool bare = final_dot && pattern.ends_with(u'*');
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == u'?') pattern[i] = u'>';
        else if (pattern[i] == u'.' && i + 1 < pattern.size() && (pattern[i + 1] == u'*' || pattern[i + 1] == u'?'))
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
    const std::size_t plen = pattern.size();
    if (plen == 1 && pattern[0] == u'*') return true;
    if (plen == 3 && pattern[0] == u'*' && pattern[1] == u'"' && pattern[2] == u'*') return true;
    const bool self = name == u"." || name == u"..";
    if (self) name = u".";
    if (plen > 0 && pattern[0] == u'*') {
        const View suffix = pattern.substr(1);
        if (!has_wildcard(suffix)) return name.size() >= suffix.size() && name.ends_with(suffix);
    } else if (!has_wildcard(pattern)) {
        return pattern == name;
    }

    const std::size_t states = plen + 1;
    std::array<std::uint8_t, 256> stack_now{}, stack_next{};
    std::vector<std::uint8_t> heap_now, heap_next;
    std::uint8_t* now = stack_now.data();
    std::uint8_t* next = stack_next.data();
    if (states > stack_now.size()) {
        heap_now.assign(states, 0);
        heap_next.assign(states, 0);
        now = heap_now.data();
        next = heap_next.data();
    }
    const auto last_dot = name.rfind(u'.');
    now[0] = 1;
    for (std::size_t n = 0; n <= name.size(); ++n) {
        const bool end = n == name.size();
        const auto ch = end ? u'\0' : name[n];
        if (!end) std::memset(next, 0, states);
        bool alive = false;
        for (std::size_t p = 0; p < plen; ++p) {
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
            if (skip) now[p + 1] = 1;
            if (end) continue;
            if (stay) { next[p] = 1; alive = true; }
            if (step) { next[p + 1] = 1; alive = true; }
        }
        if (end) return now[plen] != 0;
        if (!alive) return false;
        std::swap(now, next);
    }
    return false;
}

} // namespace transmute::win64
