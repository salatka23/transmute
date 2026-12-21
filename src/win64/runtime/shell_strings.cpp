#include "win64/runtime/shell_strings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

namespace transmute::win64::shell_strings {
namespace {

using Name = std::string_view;

// shlwapi_text.cpp owns StrChr, StrStr, StrCatBuff, StrFormat*, StrRetToBuf,
// PathUnquoteSpaces, PathCommonPrefix, PathBuildRoot and the Url* escapes.
constexpr Name names[]{
    "StrTrimW","StrTrimA",
    "PathQuoteSpacesW","PathQuoteSpacesA","PathIsPrefixW","PathIsPrefixA",
    "PathRelativePathToW","PathRelativePathToA","PathAddExtensionW","PathAddExtensionA",
    "PathRenameExtensionW","PathRenameExtensionA","PathRemoveArgsW","PathRemoveArgsA",
    "PathGetArgsW","PathGetArgsA",
    "PathUnExpandEnvStringsW","PathUnExpandEnvStringsA",
};

constexpr std::size_t max_path = 260;
constexpr Va s_ok = 0, e_fail = 0x80004005u, e_pointer = 0x80004003u, e_invalidarg = 0x80070057u;

// Case folding for the ASCII, Latin-1, Greek and Cyrillic capitals; the
// shlwapi comparisons are locale-insensitive for everything else here.
char16_t fold(char16_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7) ||
        (c >= 0x391 && c <= 0x3a9) || (c >= 0x410 && c <= 0x42f))
        return char16_t(c + 0x20);
    if (c >= 0x400 && c <= 0x40f) return char16_t(c + 0x50);
    return c;
}

template<class Char> using Text = std::basic_string<Char>;

template<class Char>
Text<Char> read(Call& c, Va p, std::size_t limit = 32768) {
    if constexpr (sizeof(Char) == 1) return c.narrow(p, limit);
    else return c.wide(p, limit);
}

template<class Char>
void write(Call& c, Va p, const Text<Char>& text) {
    c.memory.write(p, text.c_str(), (text.size() + 1) * sizeof(Char));
}

// Copy at most capacity-1 units and terminate, like lstrcpyn.
template<class Char>
void write_truncated(Call& c, Va p, Text<Char> text, Va capacity) {
    if (!capacity) return;
    if (text.size() >= capacity) text.resize(capacity - 1);
    write<Char>(c, p, text);
}

template<class Char>
Char unit(Va value) {
    if constexpr (sizeof(Char) == 1) return Char(value & 0xff);
    else return Char(value & 0xffff);
}

template<class Char>
bool same(Char a, Char b, bool insensitive) {
    if (!insensitive) return a == b;
    using U = std::make_unsigned_t<Char>;
    return fold(char16_t(U(a))) == fold(char16_t(U(b)));
}

template<class Char>
std::size_t find(const Text<Char>& hay, const Text<Char>& needle, bool insensitive) {
    if (needle.empty()) return 0;
    if (needle.size() > hay.size()) return Text<Char>::npos;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        std::size_t j = 0;
        while (j < needle.size() && same(hay[i + j], needle[j], insensitive)) ++j;
        if (j == needle.size()) return i;
    }
    return Text<Char>::npos;
}

// PathFindExtension: the last dot of the final component, where a space
// or separator after a dot cancels it.
template<class Char>
std::size_t extension(const Text<Char>& path) {
    std::size_t dot = Text<Char>::npos;
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '\\' || path[i] == ' ') dot = Text<Char>::npos;
        else if (path[i] == '.') dot = i;
    }
    return dot == Text<Char>::npos ? path.size() : dot;
}

template<class Char>
std::size_t common_prefix(const Text<Char>& a, const Text<Char>& b) {
    std::size_t i = 0, last = 0;
    for (;; ++i) {
        const Char x = i < a.size() ? a[i] : Char{}, y = i < b.size() ? b[i] : Char{};
        if ((!x || x == '\\') && (!y || y == '\\')) {
            last = i;
            if (!x || !y) break;
        }
        if (!x || !y || !same(x, y, true)) break;
    }
    // A shared drive root keeps its separator: "C:\" rather than "C:".
    if (last == 2 && a.size() > 2 && a[1] == ':' && a[2] == '\\') last = 3;
    // Both UNC: "\\" alone is not a common directory.
    if (last == 1 && a.size() > 1 && a[0] == '\\' && a[1] == '\\') last = 0;
    return last;
}

template<class Char>
Text<Char> ascii(std::string_view text) { return Text<Char>(text.begin(), text.end()); }

std::string byte_size(std::int64_t bytes) {
    if (bytes < 1024) return std::to_string(bytes) + " bytes";
    constexpr const char* units[]{"KB", "MB", "GB", "TB", "PB", "EB"};
    double value = double(bytes);
    unsigned unit = 0;
    value /= 1024;
    while (value >= 1024 && unit + 1 < std::size(units)) { value /= 1024; ++unit; }
    // Three significant digits, truncated: 1340 bytes is "1.30 KB".
    char buffer[32];
    if (value < 10) std::snprintf(buffer, sizeof buffer, "%.2f", std::floor(value * 100) / 100);
    else if (value < 100) std::snprintf(buffer, sizeof buffer, "%.1f", std::floor(value * 10) / 10);
    else std::snprintf(buffer, sizeof buffer, "%.0f", std::floor(value));
    return std::string(buffer) + " " + units[unit];
}

std::string kb_size(std::int64_t bytes) {
    const auto kb = std::to_string(bytes <= 0 ? 0 : (std::uint64_t(bytes) + 1023) / 1024);
    std::string grouped;
    for (std::size_t i = 0; i < kb.size(); ++i) {
        if (i && (kb.size() - i) % 3 == 0) grouped += ',';
        grouped += kb[i];
    }
    return grouped + " KB";
}

template<class Char>
Va dispatch_text(Name op, Call& c) {
    auto& m = c.memory;
    const Va p = c.arg(0);
    if (op == "StrChr" || op == "StrChrI") {
        if (!p) return 0;
        const Char ch = unit<Char>(c.arg(1));
        for (Va at = p;; at += sizeof(Char)) {
            const auto x = m.read<Char>(at);
            if (!x) return 0;
            if (same(x, ch, op == "StrChrI")) return at;
        }
    }
    if (op == "StrRChr" || op == "StrRChrI") {
        // StrRChr(start, end-or-null, ch)
        if (!p) return 0;
        const Char ch = unit<Char>(c.arg(2));
        Va found = 0;
        for (Va at = p; !c.arg(1) || at < c.arg(1); at += sizeof(Char)) {
            const auto x = m.read<Char>(at);
            if (!x) break;
            if (same(x, ch, op == "StrRChrI")) found = at;
        }
        return found;
    }
    if (op == "StrStr" || op == "StrStrI") {
        if (!p || !c.arg(1)) return 0;
        const auto hay = read<Char>(c, p), needle = read<Char>(c, c.arg(1));
        const auto at = find(hay, needle, op == "StrStrI");
        return at == Text<Char>::npos ? 0 : p + at * sizeof(Char);
    }
    if (op == "StrTrim") {
        auto text = read<Char>(c, p);
        const auto trim = read<Char>(c, c.arg(1));
        const auto first = text.find_first_not_of(trim);
        const auto last = text.find_last_not_of(trim);
        const auto trimmed = first == Text<Char>::npos ? Text<Char>{} : text.substr(first, last - first + 1);
        if (trimmed.size() == text.size()) return 0;
        write<Char>(c, p, trimmed);
        return 1;
    }
    if (op == "StrCatBuff") {
        const auto capacity = Va(std::int32_t(c.arg(2)));
        if (!p || std::int64_t(capacity) <= 0) return p;
        auto text = read<Char>(c, p, capacity);
        if (c.arg(1)) text += read<Char>(c, c.arg(1));
        write_truncated<Char>(c, p, text, capacity);
        return p;
    }
    if (op == "StrFormatByteSize" || op == "StrFormatByteSize64" || op == "StrFormatKBSize") {
        // StrFormatByteSizeA takes a DWORD; the others a LONGLONG.
        const auto value = op == "StrFormatByteSize" && sizeof(Char) == 1 ? std::int64_t(std::uint32_t(p))
                                                                         : std::int64_t(p);
        const auto text = op == "StrFormatKBSize" ? kb_size(value) : byte_size(value);
        const auto out = c.arg(1), capacity = Va(std::uint32_t(c.arg(2)));
        if (!out || !capacity) return 0;
        write_truncated<Char>(c, out, ascii<Char>(text), capacity);
        return out;
    }
    if (op == "StrRetToBuf") {
        // STRRET { UINT uType; union { LPWSTR pOleStr; UINT uOffset; char cStr[260]; }; }
        const auto out = c.arg(2), capacity = Va(std::uint32_t(c.arg(3)));
        if (!p || !out || !capacity) return e_invalidarg;
        Text<Char> text;
        const auto type = m.read<std::uint32_t>(p);
        auto narrow_text = [&](const std::string& s) {
            if constexpr (sizeof(Char) == 1) return s;
            else return Text<Char>(s.begin(), s.end());
        };
        if (type == 0) {
            const auto source = m.read<Va>(p + 8);
            if (source) {
                const auto wide = c.wide(source);
                if constexpr (sizeof(Char) == 2) text = wide;
                else for (auto ch : wide) text += ch < 0x80 ? char(ch) : '?';
            }
        } else if (type == 1) {
            text = narrow_text(c.narrow(c.arg(1) + m.read<std::uint32_t>(p + 8), max_path));
        } else if (type == 2) {
            std::array<char, max_path + 1> raw{};
            m.read(p + 8, raw.data(), max_path);
            text = narrow_text(raw.data());
        } else {
            write<Char>(c, out, {});
            return e_fail;
        }
        write_truncated<Char>(c, out, text, capacity);
        return s_ok;
    }
    if (op == "PathQuoteSpaces") {
        if (!p) return 0;
        const auto text = read<Char>(c, p, max_path);
        if (text.find(Char(' ')) == Text<Char>::npos || text.size() + 3 > max_path) return 0;
        write<Char>(c, p, Char('"') + text + Char('"'));
        return 1;
    }
    if (op == "PathUnquoteSpaces") {
        if (!p) return 0;
        const auto text = read<Char>(c, p);
        if (text.size() < 2 || text.front() != '"' || text.back() != '"') return 0;
        write<Char>(c, p, text.substr(1, text.size() - 2));
        return 1;
    }
    if (op == "PathCommonPrefix" || op == "PathIsPrefix") {
        if (!p || !c.arg(1)) return 0;
        const auto a = read<Char>(c, p), b = read<Char>(c, c.arg(1));
        const auto n = common_prefix(a, b);
        if (op == "PathIsPrefix") return n && n == a.size();
        if (c.arg(2)) write<Char>(c, c.arg(2), a.substr(0, n));
        return n;
    }
    if (op == "PathRelativePathTo") {
        // (out, from, from attributes, to, to attributes)
        const auto out = p;
        if (!out || !c.arg(1) || !c.arg(3)) return 0;
        write<Char>(c, out, {});
        auto from = read<Char>(c, c.arg(1)), to = read<Char>(c, c.arg(3));
        if (!(c.arg(2) & 0x10)) { // a file: relative to its directory
            const auto slash = from.rfind(Char('\\'));
            from.resize(slash == Text<Char>::npos ? 0 : slash);
        }
        const auto n = common_prefix(from, to);
        if (!n) return 0;
        auto rest = [&](const Text<Char>& s) {
            auto tail = s.substr(std::min(n, s.size()));
            while (!tail.empty() && tail.front() == '\\') tail.erase(0, 1);
            return tail;
        };
        const auto up = rest(from), down = rest(to);
        Text<Char> result;
        unsigned levels = 0;
        for (std::size_t i = 0; i < up.size();) {
            const auto next = up.find(Char('\\'), i);
            if ((next == Text<Char>::npos ? up.size() : next) > i) ++levels;
            if (next == Text<Char>::npos) break;
            i = next + 1;
        }
        if (!levels) result = ascii<Char>(".");
        for (unsigned i = 0; i < levels; ++i) result += ascii<Char>(i ? "\\.." : "..");
        if (!down.empty()) result += Char('\\') + down;
        if (result.size() >= max_path) return 0;
        write<Char>(c, out, result);
        return 1;
    }
    if (op == "PathAddExtension" || op == "PathRenameExtension") {
        if (!p) return 0;
        auto text = read<Char>(c, p, max_path);
        const auto dot = extension(text);
        Text<Char> ext = c.arg(1) ? read<Char>(c, c.arg(1)) : ascii<Char>(op == "PathAddExtension" ? ".exe" : "");
        if (op == "PathAddExtension" && dot != text.size()) return 0;
        text = text.substr(0, dot) + ext;
        if (text.size() >= max_path) return 0;
        write<Char>(c, p, text);
        return 1;
    }
    if (op == "PathGetArgs") {
        // The text after the first unquoted space, or the terminating null.
        if (!p) return 0;
        const auto text = read<Char>(c, p);
        bool quoted = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '"') quoted = !quoted;
            else if (text[i] == ' ' && !quoted) return p + (i + 1) * sizeof(Char);
        }
        return p + text.size() * sizeof(Char);
    }
    if (op == "PathRemoveArgs") {
        if (!p) return 0;
        auto text = read<Char>(c, p);
        bool quoted = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '"') quoted = !quoted;
            else if (text[i] == ' ' && !quoted) {
                text.resize(i);
                write<Char>(c, p, text);
                break;
            }
        }
        return 0;
    }
    if (op == "PathUnExpandEnvStrings") return 0; // no variable matches; callers keep the path
    if (op == "PathBuildRoot") {
        const auto drive = std::int32_t(c.arg(1));
        if (!p || drive < 0 || drive >= 26) return p;
        write<Char>(c, p, Text<Char>{Char('A' + drive), Char(':'), Char('\\')});
        return p;
    }
    if (op == "UrlUnescape" || op == "UrlEscape") {
        // (url, out, pcch, flags)
        constexpr Va inplace = 0x00100000, extra_info = 0x02000000, as_utf8 = 0x00040000,
                     spaces_only = 0x04000000, percent = 0x00001000;
        const auto flags = Va(std::uint32_t(c.arg(3)));
        if (!p) return e_invalidarg;
        const auto url = read<Char>(c, p);
        Text<Char> result;
        if (op == "UrlUnescape") {
            std::string bytes;
            auto hex = [](Char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            auto flush = [&] {
                if (bytes.empty()) return;
                if (sizeof(Char) == 2 && (flags & as_utf8)) {
                    for (std::size_t i = 0; i < bytes.size();) {
                        const auto b = std::uint8_t(bytes[i]);
                        const unsigned extra = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : b >= 0xc0 ? 1 : 0;
                        char32_t cp = extra ? b & (0x3f >> extra) : b;
                        std::size_t j = 1;
                        for (; j <= extra && i + j < bytes.size() && (std::uint8_t(bytes[i + j]) & 0xc0) == 0x80; ++j)
                            cp = cp << 6 | (std::uint8_t(bytes[i + j]) & 0x3f);
                        if (j <= extra) cp = 0xfffd;
                        i += j;
                        if (cp > 0xffff) {
                            cp -= 0x10000;
                            result += Char(0xd800 + (cp >> 10));
                            result += Char(0xdc00 + (cp & 0x3ff));
                        } else result += Char(cp);
                    }
                } else for (auto b : bytes) result += Char(std::uint8_t(b));
                bytes.clear();
            };
            bool stop = false;
            for (std::size_t i = 0; i < url.size(); ++i) {
                if ((flags & extra_info) && (url[i] == '?' || url[i] == '#')) stop = true;
                int high, low;
                if (!stop && url[i] == '%' && i + 2 < url.size() && (high = hex(url[i + 1])) >= 0 &&
                    (low = hex(url[i + 2])) >= 0) {
                    bytes += char(high << 4 | low);
                    i += 2;
                    continue;
                }
                flush();
                result += url[i];
            }
            flush();
        } else {
            constexpr std::string_view unsafe = " \"<>{}|\\^[]`";
            bool stop = false;
            for (auto ch : url) {
                using U = std::make_unsigned_t<Char>;
                const auto u = U(ch);
                if ((flags & extra_info) && (ch == '?' || ch == '#')) stop = true;
                const bool escape = !stop && (flags & spaces_only ? ch == ' ' :
                    u < 0x20 || u == 0x7f || (u < 0x80 && unsafe.find(char(u)) != unsafe.npos) ||
                    (ch == '%' && (flags & percent)));
                if (!escape || u > 0xff) { result += ch; continue; }
                char buffer[4];
                std::snprintf(buffer, sizeof buffer, "%%%02X", unsigned(u));
                result += ascii<Char>(buffer);
            }
        }
        if (op == "UrlUnescape" && (flags & inplace)) {
            write<Char>(c, p, result);
            return s_ok;
        }
        const auto out = c.arg(1), count = c.arg(2);
        if (!out || !count) return e_invalidarg;
        const auto capacity = m.read<std::uint32_t>(count);
        if (result.size() + 1 > capacity) {
            m.write<std::uint32_t>(count, std::uint32_t(result.size() + 1));
            return e_pointer;
        }
        write<Char>(c, out, result);
        m.write<std::uint32_t>(count, std::uint32_t(result.size()));
        return s_ok;
    }
    return 0;
}

} // namespace

bool supports(Name name) { return std::ranges::find(names, name) != std::end(names); }

std::optional<Va> dispatch(Name name, Call& c, const std::function<void(Va)>& free_task) {
    if (!supports(name)) return std::nullopt;
    const bool wide = name.ends_with('W');
    auto op = name.substr(0, name.size() - 1);
    if (op == "StrRetToBuf" && c.arg(0) && c.memory.read<std::uint32_t>(c.arg(0)) == 0) {
        const auto result = wide ? dispatch_text<char16_t>(op, c) : dispatch_text<char>(op, c);
        if (const auto owned = c.memory.read<Va>(c.arg(0) + 8)) free_task(owned);
        return result;
    }
    return wide ? dispatch_text<char16_t>(op, c) : dispatch_text<char>(op, c);
}

} // namespace transmute::win64::shell_strings
