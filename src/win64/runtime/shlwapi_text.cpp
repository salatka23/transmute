// SHLWAPI string, URL and path helpers from the Microsoft Learn reference:
// the Str* character and comparison functions, the Url* escaping, parsing
// and combination functions, ParseURL, HashData, and the remaining Path*
// text functions. Narrow strings use the process code page, UTF-8.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/locale.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/format.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;
using String = std::u16string;

constexpr Name names[]{
    "StrChrA","StrChrW","StrChrIA","StrChrIW","StrRChrA","StrRChrW","StrRChrIA","StrRChrIW",
    "StrStrA","StrStrW","StrStrIA","StrStrIW","StrCmpW","StrCmpIW","StrCmpNA","StrCmpNW",
    "StrCmpNIA","StrCmpNIW","StrCpyW","StrCpyNW","StrCatW","StrDupA","StrDupW",
    "StrToIntA","StrToIntW","StrToIntExA","StrToIntExW","StrFromTimeIntervalA","StrFromTimeIntervalW",
    "ParseURLA","ParseURLW","HashData","UrlHashA","UrlHashW","UrlUnescapeA","UrlUnescapeW",
    "UrlEscapeA","UrlEscapeW","UrlCreateFromPathA","UrlCreateFromPathW","UrlGetPartA","UrlGetPartW",
    "UrlCanonicalizeA","UrlCanonicalizeW","UrlCombineA","UrlCombineW","UrlApplySchemeA","UrlApplySchemeW",
    "PathIsURLA","PathIsURLW","PathBuildRootA","PathBuildRootW","PathCommonPrefixA","PathCommonPrefixW",
    "PathMakePrettyA","PathMakePrettyW","PathRemoveBlanksA","PathRemoveBlanksW",
    "PathSearchAndQualifyA","PathSearchAndQualifyW","PathUndecorateA","PathUndecorateW",
    "PathUnquoteSpacesA","PathUnquoteSpacesW",
    "StrToInt64ExA","StrToInt64ExW","StrStrNW","StrStrNIW","StrChrNW","StrChrNIW","StrPBrkA","StrPBrkW",
    "StrCatBuffA","StrCatBuffW","StrCatChainW","ChrCmpIA","ChrCmpIW","StrIsIntlEqualA","StrIsIntlEqualW",
    "IntlStrEqWorkerA","IntlStrEqWorkerW","StrFormatKBSizeA","StrFormatKBSizeW","StrFormatByteSizeA",
    "StrFormatByteSizeW","StrFormatByteSize64A","StrFormatByteSizeEx","StrRetToBufA","StrRetToBufW",
    "StrRetToStrA","StrRetToStrW","wnsprintfA","wnsprintfW","wvnsprintfA","wvnsprintfW",
};

constexpr Dword ok = 0, s_false = 1, e_pointer = 0x80004003, e_invalidarg = 0x80070057, e_fail = 0x80004005,
                invalid_syntax = 0x80041001;
constexpr std::size_t longest = std::size_t{1} << 20;

// URL flags from shlwapi.h.
constexpr Dword unescape_inplace = 0x00100000, dont_unescape_extra = 0x02000000, as_utf8 = 0x00040000,
                escape_spaces_only = 0x04000000, escape_percent = 0x00001000, escape_segment_only = 0x00002000,
                dont_escape_extra = 0x02000000, escape_unsafe = 0x20000000, url_unescape = 0x10000000,
                dont_simplify = 0x08000000, keep_scheme = 1;

char16_t upper(char16_t ch) { return Text::change_case(ch,true); }
char16_t lower(char16_t ch) { return Text::change_case(ch,false); }

// Known URL_SCHEME values.
int scheme_number(String scheme) {
    for (auto& ch : scheme) ch = lower(ch);
    constexpr std::pair<std::u16string_view,int> table[]{
        {u"ftp",1},{u"http",2},{u"gopher",3},{u"mailto",4},{u"news",5},{u"nntp",6},{u"telnet",7},
        {u"wais",8},{u"file",9},{u"mk",10},{u"https",11},{u"shell",12},{u"snews",13},{u"local",14},
        {u"javascript",15},{u"vbscript",16},{u"about",17},{u"res",18},{u"ms-shell-rooted",19},
        {u"ms-shell-idlist",20},{u"hcp",21},{u"ms-shell-device",22},{u"*",23},{u"search-ms",24},
        {u"search",25},{u"knownfolder",26},
    };
    for (const auto& [text,number] : table)
        if (text == scheme) return number;
    return 0;
}

// Length of a URL scheme (two or more of letters, digits, '+', '-' and
// '.') followed by ':', or zero.
std::size_t scheme_length(std::u16string_view url) {
    std::size_t i = 0;
    for (; i < url.size(); ++i) {
        const auto ch = url[i];
        if (ch == u':') break;
        const bool alpha = (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z');
        const bool digit = ch >= u'0' && ch <= u'9';
        if (!alpha && !digit && ch != u'+' && ch != u'-' && ch != u'.') return 0;
    }
    return i < url.size() && i >= 2 ? i : 0;
}

int hex(char16_t ch) {
    if (ch >= u'0' && ch <= u'9') return ch - u'0';
    if (ch >= u'a' && ch <= u'f') return ch - u'a' + 10;
    if (ch >= u'A' && ch <= u'F') return ch - u'A' + 10;
    return -1;
}

constexpr char digits[] = "0123456789ABCDEF";

bool unsafe(char16_t ch) {
    return ch <= 0x20 || ch == 0x7f || std::u16string_view(u"\"<>\\^`{|}[]").find(ch) != std::u16string_view::npos;
}

// Percent-escape. Narrow URLs carry bytes; wide URLs keep characters
// above 0x7f unless UTF-8 escaping is requested.
String escape(std::u16string_view url, Dword flags, bool wide) {
    String out;
    const bool segment = flags & escape_segment_only;
    auto emit = [&](unsigned byte) {
        out += u'%';
        out += char16_t(digits[(byte >> 4) & 15]);
        out += char16_t(digits[byte & 15]);
    };
    for (std::size_t i = 0; i < url.size(); ++i) {
        const auto ch = url[i];
        if (!segment && (ch == u'?' || ch == u'#')) {
            if (flags & dont_escape_extra) { out += url.substr(i); break; }
            out += ch;
            continue;
        }
        bool escaped;
        if (flags & escape_spaces_only) escaped = ch == u' ';
        else escaped = unsafe(ch) || (ch == u'&' && (flags & as_utf8)) || (ch == u'%' && (flags & escape_percent)) ||
                       (segment && (ch == u'/' || ch == u'?' || ch == u'#'));
        if (ch >= 0x80) escaped = ch < 0x100 || (flags & as_utf8);
        if (!escaped) { out += ch; continue; }
        if (ch >= 0x80 && (flags & as_utf8)) {
            String character(1,ch);
            const bool high = ch >= 0xd800 && ch < 0xdc00, low = ch >= 0xdc00 && ch < 0xe000;
            if (high && i+1 < url.size() && url[i+1] >= 0xdc00 && url[i+1] < 0xe000) character += url[++i];
            else if (high || low) character = u"\xfffd";
            for (const unsigned char byte : utf8(character)) emit(byte);
        } else emit(ch & 0xff);
    }
    return out;
}

String unescape(std::u16string_view url, Dword flags, bool wide) {
    String out;
    std::string pending; // UTF-8 bytes in AS_UTF8 mode
    auto flush = [&] {
        if (!pending.empty()) out += acp::decode(pending);
        pending.clear();
    };
    for (std::size_t i = 0; i < url.size(); ++i) {
        const auto ch = url[i];
        if ((flags & dont_unescape_extra) && (ch == u'?' || ch == u'#')) {
            flush();
            out += url.substr(i);
            return out;
        }
        if (ch == u'%' && i+2 < url.size() && hex(url[i+1]) >= 0 && hex(url[i+2]) >= 0) {
            const auto value = static_cast<unsigned>(hex(url[i+1])*16 + hex(url[i+2]));
            i += 2;
            if (wide && (flags & as_utf8) && value >= 0x80) { pending += static_cast<char>(value); continue; }
            flush();
            out += static_cast<char16_t>(value);
            continue;
        }
        flush();
        out += ch;
    }
    flush();
    return out;
}

// RFC 3986 section 5.2.4.
String remove_dots(String path) {
    String out;
    while (!path.empty()) {
        if (path.starts_with(u"../")) path.erase(0,3);
        else if (path.starts_with(u"./")) path.erase(0,2);
        else if (path.starts_with(u"/./")) path.erase(0,2);
        else if (path == u"/.") path = u"/";
        else if (path.starts_with(u"/../") || path == u"/..") {
            path = path == u"/.." ? String(u"/") : path.substr(3);
            const auto slash = out.find_last_of(u'/');
            out.erase(slash == String::npos ? 0 : slash);
        } else if (path == u"." || path == u"..") path.clear();
        else {
            const auto next = path.find(u'/',path.front() == u'/' ? 1 : 0);
            out += path.substr(0,next);
            path.erase(0,next == String::npos ? path.size() : next);
        }
    }
    return out;
}

struct Parts {
    String scheme, authority, path, query, fragment;
    bool has_authority{}, has_query{}, has_fragment{};
};

Parts split(std::u16string_view url) {
    Parts p;
    if (const auto n = scheme_length(url)) {
        p.scheme = String(url.substr(0,n));
        url.remove_prefix(n+1);
    }
    if (url.starts_with(u"//")) {
        url.remove_prefix(2);
        const auto end = url.find_first_of(u"/\\?#");
        p.authority = String(url.substr(0,end));
        p.has_authority = true;
        url.remove_prefix(end == url.npos ? url.size() : end);
    }
    if (const auto hash = url.find(u'#'); hash != url.npos) {
        p.fragment = String(url.substr(hash+1));
        p.has_fragment = true;
        url = url.substr(0,hash);
    }
    if (const auto q = url.find(u'?'); q != url.npos) {
        p.query = String(url.substr(q+1));
        p.has_query = true;
        url = url.substr(0,q);
    }
    p.path = String(url);
    return p;
}

// UrlGetPart: one part of a URL, S_FALSE for an empty one, E_INVALIDARG for
// a missing one and E_FAIL where the scheme has no such part.
Va url_part(std::u16string_view url, Dword part, bool keep, String& result) {
    auto slash = [](char16_t ch) { return ch == u'/' || ch == u'\\'; };
    const auto length = scheme_length(url);
    String scheme(url.substr(0,length));
    for (auto& ch : scheme) ch = lower(ch);
    if (part == 1) return result = scheme, length ? ok : s_false;
    if (part == 6) return result = split(url).query, result.empty() ? s_false : ok;
    if (part < 2 || part > 5) return e_invalidarg;
    constexpr std::u16string_view hosted[]{u"ftp",u"http",u"gopher",u"https",u"news",u"nntp",u"snews",u"telnet"};
    const bool file = scheme == u"file";
    if (!file && std::ranges::find(hosted,scheme) == std::end(hosted)) return e_fail;
    auto rest = url.substr(length+1);
    const bool authority = rest.size() >= 2 && slash(rest[0]) && slash(rest[1]);
    if (file && (part != 2 || !authority)) return part == 2 ? s_false : e_fail;
    if (!authority) return e_fail;
    rest = rest.substr(2,rest.find_first_of(u"/\\?#",2)-2);
    if (file) { // the whole authority, unless it is a drive
        if (rest.size() == 2 && rest[1] == u':') return s_false;
        return result = rest, rest.empty() ? s_false : ok;
    }
    const auto at = rest.find(u'@');
    const auto user = at == rest.npos ? std::u16string_view() : rest.substr(0,at);
    const auto host = at == rest.npos ? rest : rest.substr(at+1);
    const auto whole = part == 2 || part == 5 ? host : user;
    if (whole.data() == nullptr && part != 2) return e_invalidarg; // no user at all
    const auto colon = whole.find(u':');
    if (part == 2 || part == 3) result = whole.substr(0,colon);
    else {
        if (colon == whole.npos) return e_invalidarg;
        result = whole.substr(colon+1);
    }
    if (keep) result = scheme + u":" + result;
    return result.empty() ? s_false : ok;
}

String join(const Parts& p) {
    String out;
    if (!p.scheme.empty()) out += p.scheme + u":";
    if (p.has_authority) out += u"//" + p.authority;
    out += p.path;
    if (p.has_query) out += u"?" + p.query;
    if (p.has_fragment) out += u"#" + p.fragment;
    return out;
}

String path_to_url(std::u16string_view path);

String canonicalize(std::u16string_view url, Dword flags) {
    // A path with a drive names a file.
    if (url.size() > 1 && url[1] == u':' && ((url[0] | 32) >= u'a' && (url[0] | 32) <= u'z'))
        return canonicalize(path_to_url(url),flags);
    Parts p = split(url);
    const int number = scheme_number(p.scheme);
    const bool web = number == 1 || number == 2 || number == 11 || p.has_authority;
    if (web || number == 9) std::replace(p.path.begin(),p.path.end(),u'\\',u'/');
    if (web && p.has_authority && p.path.empty()) p.path = u"/";
    const auto lower = [](String& text) { for (auto& ch : text) if (ch >= u'A' && ch <= u'Z') ch |= 32; };
    lower(p.scheme);
    // Letter case means nothing in a host name; a user name keeps its own.
    if (web && p.authority.find(u'@') == String::npos) lower(p.authority);
    if (!(flags & dont_simplify) && (web || p.path.starts_with(u'/'))) p.path = remove_dots(p.path);
    auto result = join(p);
    if (flags & url_unescape) result = unescape(result,0,true);
    if (flags & (escape_unsafe | escape_spaces_only | escape_percent | escape_segment_only))
        result = escape(result,flags,true);
    else {
        // Only the hierarchical schemes have spaces escaped, and not in what
        // the caller wants unescaped.
        const bool encode = !(flags & url_unescape) && (web || number == 9 || p.scheme.empty());
        String spaces;
        for (const auto ch : result) {
            if (ch == u' ' && encode) spaces += u"%20";
            else spaces += ch;
        }
        result = spaces;
    }
    return result;
}

String combine(std::u16string_view base, std::u16string_view relative, bool simplify) {
    if (scheme_length(relative)) return String(relative);
    Parts b = split(base);
    auto remove_dots = [simplify](String path) { return simplify ? win64::remove_dots(std::move(path)) : path; };
    b.path = remove_dots(b.path);
    String rel(relative);
    std::replace(rel.begin(),rel.end(),u'\\',u'/');
    Parts r = split(rel);
    Parts t;
    t.scheme = b.scheme;
    if (r.has_authority) {
        t.authority = r.authority; t.has_authority = true;
        t.path = remove_dots(r.path);
        t.query = r.query; t.has_query = r.has_query;
    } else {
        t.authority = b.authority; t.has_authority = b.has_authority;
        std::replace(b.path.begin(),b.path.end(),u'\\',u'/');
        if (r.path.empty()) {
            t.path = b.path;
            t.query = r.has_query ? r.query : b.query;
            t.has_query = r.has_query || b.has_query;
        } else {
            if (r.path.starts_with(u'/')) t.path = remove_dots(r.path);
            else {
                String merged;
                if (b.has_authority && b.path.empty()) merged = u"/" + r.path;
                else {
                    const auto slash = b.path.find_last_of(u'/');
                    merged = (slash == String::npos ? String() : b.path.substr(0,slash+1)) + r.path;
                }
                t.path = remove_dots(merged);
            }
            t.query = r.query; t.has_query = r.has_query;
        }
    }
    t.fragment = r.fragment;
    t.has_fragment = r.has_fragment;
    return join(t);
}

String path_to_url(std::u16string_view path) {
    String body(path);
    std::replace(body.begin(),body.end(),u'\\',u'/');
    String prefix;
    if (body.starts_with(u"//")) { prefix = u"file:"; }
    else if (body.size() >= 2 && body[1] == u':') prefix = u"file:///";
    else if (body.starts_with(u"/")) prefix = u"file://";
    else prefix = u"file:";
    String escaped;
    for (const auto ch : body) {
        if (ch == u' ') escaped += u"%20";
        else if (ch == u'%') escaped += u"%25";
        else escaped += ch;
    }
    return prefix + escaped;
}

// HashData is a Pearson hash; this permutation is generated, not copied.
std::array<std::uint8_t,256> pearson_table() {
    std::array<std::uint8_t,256> table{};
    for (unsigned i = 0; i < 256; ++i) table[i] = static_cast<std::uint8_t>(i);
    std::uint32_t state = 0x9e3779b9u;
    for (unsigned i = 255; i > 0; --i) {
        state = state * 1664525u + 1013904223u;
        std::swap(table[i],table[(state >> 16) % (i+1)]);
    }
    return table;
}


// "1,234" with the user locale's comma grouping.
String grouped(std::uint64_t value) {
    auto digits_text = utf16(std::to_string(value));
    for (auto i = digits_text.size(); i > 3; i -= 3) digits_text.insert(i - 3, 1, u',');
    return digits_text;
}

// StrFormatByteSize: bytes below 1 KB, otherwise three significant digits
// of the largest binary unit, truncated unless rounding is requested.
String byte_size(std::uint64_t bytes, bool round) {
    if (std::int64_t(bytes) < 1024) return utf16(std::to_string(std::int64_t(bytes))) + u" bytes";
    constexpr const char16_t* units[]{u" KB", u" MB", u" GB", u" TB", u" PB", u" EB"};
    unsigned unit = 0;
    long double value = static_cast<long double>(bytes) / 1024;
    while (value >= 1000 && unit < 5) { value /= 1024; ++unit; } // three digits at most
    const int decimals = value < 10 ? 2 : value < 100 ? 1 : 0;
    long double scale = decimals == 2 ? 100 : decimals == 1 ? 10 : 1;
    auto scaled = static_cast<std::uint64_t>(round ? value * scale + 0.5L : value * scale);
    // Rounding can carry into another digit.
    std::string text = std::to_string(scaled / static_cast<std::uint64_t>(scale));
    if (decimals) {
        auto fraction = std::to_string(scaled % static_cast<std::uint64_t>(scale));
        while (int(fraction.size()) < decimals) fraction.insert(0, 1, '0');
        text += "." + fraction;
    }
    return utf16(text) + units[unit];
}
} // namespace

bool Runtime::shlwapi_text_export(std::string_view library, std::string_view name) {
    if (std::ranges::find(names,name) == std::end(names)) return false;
    // KernelBase carries the Str*, Url* and Path* functions as well.
    return library == "shlwapi.dll" || (library == "kernelbase.dll" && name != "HashData" &&
                                        !name.starts_with("ParseURL") && !name.starts_with("StrFromTime"));
}

std::optional<Va> Runtime::shlwapi_text_api(std::string_view name, Call& c) {
    if (std::ranges::find(names,name) == std::end(names)) return std::nullopt;
    auto& m = c.memory;
    const bool wide = name.ends_with('W');
    const Va unit = wide ? 2 : 1;
    auto unit_at = [&](Va p, std::size_t i) -> char16_t {
        return wide ? m.read<char16_t>(p + 2*i) : char16_t(m.read<std::uint8_t>(p + i));
    };
    // Read a guest string as UTF-16; narrow strings are UTF-8.
    // Bytes that are no text of the code page do not stop a URL or a path.
    auto read = [&](Va p) -> String { return wide ? c.wide(p,longest) : acp::decode(c.narrow(p,longest)); };
    // Raw code units, so returned pointers can be computed from indices.
    auto units = [&](Va p) {
        String s;
        for (std::size_t i = 0; i < longest; ++i) {
            const auto ch = unit_at(p,i);
            if (!ch) return s;
            s += ch;
        }
        return s;
    };
    auto encode = [&](const String& text) {
        if (wide) return std::string(reinterpret_cast<const char*>(text.c_str()),2*(text.size()+1));
        auto bytes = utf8(text);
        bytes.push_back(0);
        return bytes;
    };
    auto write = [&](Va p, const String& text) {
        const auto bytes = encode(text);
        m.write(p,bytes.data(),bytes.size());
    };
    auto length_of = [&](const String& text) -> Va {
        return wide ? text.size() : utf8(text).size();
    };
    // The Url* output convention: a count in characters, which on success
    // excludes the terminator and on E_POINTER includes it.
    auto store = [&](Va out, Va count, const String& text) -> Va {
        if (!count) return e_invalidarg;
        const auto capacity = m.read<Dword>(count);
        if (!capacity) return e_invalidarg;
        const auto size = length_of(text);
        if (!out || capacity <= size) {
            m.write<Dword>(count,Dword(size + 1));
            return e_pointer;
        }
        write(out,text);
        m.write<Dword>(count,Dword(size));
        return ok;
    };

    auto put_units = [&](Va p, const String& text) {
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char16_t ch = i < text.size() ? text[i] : 0;
            if (wide) m.write<char16_t>(p + 2*i,ch);
            else m.write<std::uint8_t>(p + i,std::uint8_t(ch));
        }
    };
    // Copy into a buffer of n characters, truncating and terminating.
    auto bounded = [&](Va p, Va n, const String& text) -> bool {
        if (!p || !n) return false;
        if (wide) {
            const auto count = std::min<std::size_t>(text.size(),n - 1);
            put_units(p,text.substr(0,count));
            return count == text.size();
        }
        auto narrow = utf8(text);
        const bool whole = narrow.size() < n;
        if (!whole) narrow.resize(n - 1);
        narrow.push_back(0);
        m.write(p,narrow.data(),narrow.size());
        return whole;
    };
    if (name.starts_with("wnsprintf") || name.starts_with("wvnsprintf")) {
        // (buffer, characters, format, arguments...) with wsprintf rules.
        const auto buffer = c.arg(0);
        const auto capacity = static_cast<int>(c.arg(1));
        if (buffer && capacity < 0) wide ? m.write<char16_t>(buffer,0) : m.write<char>(buffer,0);
        if (!buffer || capacity <= 0 || !c.arg(2)) return Va(Dword(-1));
        const bool indirect = name.starts_with("wv");
        String text; // of bytes for the narrow forms
        try { text = format_user_text(c,c.arg(2),3,wide,indirect,1u << 24); }
        catch (const FileError&) { return Va(Dword(-1)); }
        const bool whole = text.size() < std::size_t(capacity);
        if (!whole) text.resize(std::size_t(capacity) - 1);
        put_units(buffer,text);
        return whole ? text.size() : Va(Dword(-1));
    }
    if (name.starts_with("StrToInt64Ex")) {
        if (c.arg(2)) m.write<std::int64_t>(c.arg(2),0);
        if (!c.arg(0)) return 0;
        const auto text = units(c.arg(0));
        std::size_t i = 0;
        while (i < text.size() && (text[i] == u' ' || text[i] == u'\t' || text[i] == u'\n')) ++i;
        bool negative = false;
        if (i < text.size() && (text[i] == u'-' || text[i] == u'+')) negative = text[i++] == u'-';
        unsigned base = 10;
        if ((Dword(c.arg(1)) & 1) && i + 1 < text.size() && text[i] == u'0' && (text[i+1] | 32) == u'x') {
            base = 16;
            i += 2;
        }
        std::uint64_t value = 0;
        bool any = false;
        for (; i < text.size(); ++i) {
            const int d = hex(text[i]);
            if (d < 0 || unsigned(d) >= base) break;
            value = value * base + unsigned(d);
            any = true;
        }
        if (c.arg(2)) m.write<std::int64_t>(c.arg(2),negative && base == 10 ? -std::int64_t(value) : std::int64_t(value));
        return any;
    }
    if (name.starts_with("StrStrN") || name.starts_with("StrChrN")) {
        // The match starts within the given number of characters.
        const bool chr = name.starts_with("StrChrN");
        const bool folded = name.ends_with("IW");
        if (!c.arg(0) || (!chr && !c.arg(1))) return 0;
        const auto limit = Dword(c.arg(2));
        String hay;
        const auto more = chr ? 0 : units(c.arg(1)).size();
        for (std::size_t i = 0; limit && i < limit + more; ++i) {
            const auto ch = unit_at(c.arg(0),i);
            if (!ch) break;
            hay += ch;
        }
        auto fold = [&](String text) { if (folded) for (auto& ch : text) ch = upper(ch); return text; };
        const auto needle = chr ? String(1,char16_t(c.arg(1))) : units(c.arg(1));
        if (needle.empty()) return 0;
        const auto at = fold(hay).find(fold(needle));
        return at >= limit ? 0 : c.arg(0) + 2*at;
    }
    if (name.starts_with("StrPBrk")) {
        if (!c.arg(0) || !c.arg(1)) return 0;
        const auto text = units(c.arg(0)), set = units(c.arg(1));
        const auto at = text.find_first_of(set);
        return at == String::npos ? 0 : c.arg(0) + at*unit;
    }
    if (name.starts_with("StrCatBuff")) {
        // (destination, source, destination size in characters)
        const auto dst = c.arg(0);
        const auto size = static_cast<int>(c.arg(2));
        if (!dst || !c.arg(1) || size <= 0) return dst;
        const auto have = units(dst);
        if (have.size() + 1 >= std::size_t(size)) return dst;
        auto tail = units(c.arg(1));
        tail.resize(std::min<std::size_t>(tail.size(),std::size_t(size) - 1 - have.size()));
        put_units(dst + have.size()*unit,tail);
        return dst;
    }
    if (name == "StrCatChainW") {
        // (destination, size, index or -1, source): returns the new end.
        const auto dst = c.arg(0);
        const auto size = Dword(c.arg(1));
        auto at = Dword(c.arg(2));
        if (!dst) return at;
        if (at == Dword(-1)) at = Dword(units(dst).size());
        if (!size) return at;
        // An index at the end terminates the buffer at its last slot. One
        // behind it changes nothing.
        if (at > size) return at;
        if (at == size) {
            m.write<char16_t>(dst + 2*(size - 1),0);
            return size - 1;
        }
        Dword i = at;
        if (c.arg(3))
            for (Dword k = 0; i + 1 < size; ++i, ++k) {
                const auto ch = m.read<char16_t>(c.arg(3) + 2*k);
                if (!ch) break;
                m.write<char16_t>(dst + 2*i,ch);
            }
        m.write<char16_t>(dst + 2*i,0);
        return i;
    }
    if (name.starts_with("ChrCmpI")) {
        const Va mask = wide ? 0xffff : 0xff;
        return upper(char16_t(c.arg(0) & mask)) == upper(char16_t(c.arg(1) & mask)) ? 0 : 1;
    }
    if (name.starts_with("StrIsIntlEqual") || name.starts_with("IntlStrEqWorker")) {
        // (case sensitive, first, second, characters)
        if (!c.arg(1) || !c.arg(2)) return 0;
        const auto n = static_cast<int>(c.arg(3));
        auto prefix = [&](Va p) {
            auto text = units(p);
            if (n >= 0 && text.size() > std::size_t(n)) text.resize(std::size_t(n));
            if (!c.arg(0)) for (auto& ch : text) ch = upper(ch);
            return text;
        };
        return prefix(c.arg(1)) == prefix(c.arg(2));
    }
    if (name.starts_with("StrFormatKBSize")) {
        // (size, buffer, characters): whole kilobytes, rounded up.
        const auto bytes = std::int64_t(c.arg(0)) < 0 ? 0 : c.arg(0);
        const auto kb = bytes / 1024 + (bytes % 1024 ? 1 : 0);
        if (!c.arg(1)) return 0;
        bounded(c.arg(1),Dword(c.arg(2)),grouped(kb) + u" KB");
        return c.arg(1);
    }
    if (name.starts_with("StrFormatByteSize")) {
        if (name == "StrFormatByteSizeEx") {
            // (size, flags, buffer, characters) returns an HRESULT.
            const auto flags = Dword(c.arg(1));
            if ((flags != 1 && flags != 2) || !c.arg(2) || !Dword(c.arg(3))) return e_invalidarg;
            // Always wide, although the name does not say so.
            const auto text = byte_size(c.arg(0),flags == 1);
            const auto count = std::min<std::size_t>(text.size(),Dword(c.arg(3))-1);
            for (std::size_t i = 0; i <= count; ++i) m.write<char16_t>(c.arg(2)+2*i,i < count ? text[i] : u'\0');
            return count == text.size() ? ok : Va{0x8007007a};
        }
        const auto bytes = name == "StrFormatByteSizeA" ? Va(Dword(c.arg(0))) : c.arg(0);
        if (!c.arg(1)) return 0;
        bounded(c.arg(1),Dword(c.arg(2)),byte_size(bytes,false));
        return c.arg(1);
    }
    if (name.starts_with("StrRetToBuf") || name.starts_with("StrRetToStr")) {
        // STRRET { UINT type; union { LPWSTR wide; UINT offset; char text[260]; } } at 8.
        const auto strret = c.arg(0);
        const bool to_string = name.starts_with("StrRetToStr");
        const auto out = c.arg(2);
        if (!out) return e_invalidarg;
        if (!to_string && !Dword(c.arg(3))) return ok; // nothing fits, nothing to copy
        // A failed conversion leaves an empty string.
        if (to_string) m.write<Va>(out,0);
        else if (wide) m.write<char16_t>(out,0);
        else m.write<char>(out,0);
        if (!strret) return e_invalidarg;
        String text;
        const auto type = m.read<Dword>(strret);
        switch (type) {
        case 0: {
            const auto owned = m.read<Va>(strret + 8);
            if (!owned) return e_fail;
            text = c.wide(owned,longest);
            vm_.release(owned);
            m.write<Va>(strret + 8,0);
            break;
        }
        case 1: text = utf16(c.narrow(c.arg(1) + m.read<Dword>(strret + 8),longest)); break;
        case 2: text = utf16(c.narrow(strret + 8,260)); break;
        default: return e_fail;
        }
        if (!to_string) {
            // Only an allocated string reports that it was cut, and is not kept.
            if (bounded(out,Dword(c.arg(3)),text) || type) return ok;
            if (wide) m.write<char16_t>(out,0);
            else m.write<char>(out,0);
            return Va{0x8007007a};
        }
        const auto bytes = encode(text);
        const auto copy = vm_.allocate(bytes.size(),false);
        if (!copy) return Va{0x8007000e};
        m.write(copy,bytes.data(),bytes.size());
        m.write<Va>(out,copy);
        return ok;
    }
    if (name.starts_with("StrChr") || name.starts_with("StrRChr")) {
        const bool reverse = name.starts_with("StrRChr");
        const bool folded = name[reverse ? 7 : 6] == 'I';
        const auto start = c.arg(0);
        if (!start) return 0;
        const auto target = char16_t(c.arg(reverse ? 2 : 1));
        auto same = [&](char16_t ch) { return folded ? upper(ch) == upper(target) : ch == target; };
        std::size_t end = 0;
        // The reverse search stops at the end pointer or the terminator.
        const auto limit = reverse && c.arg(1) ? (c.arg(1) > start ? (c.arg(1) - start) / unit : 0) : longest;
        while (end < limit && unit_at(start,end)) ++end;
        Va found = 0;
        for (std::size_t i = 0; i < end; ++i) {
            if (!same(unit_at(start,i))) continue;
            found = start + i*unit;
            if (!reverse) break;
        }
        return found;
    }
    if (name.starts_with("StrStr")) {
        const bool folded = name.starts_with("StrStrI");
        if (!c.arg(0) || !c.arg(1)) return 0;
        const auto hay = units(c.arg(0)), needle = units(c.arg(1));
        if (needle.empty()) return 0;
        auto fold = [&](String s) { if (folded) for (auto& ch : s) ch = upper(ch); return s; };
        const auto at = fold(hay).find(fold(needle));
        return at == String::npos ? 0 : c.arg(0) + at*unit;
    }
    if (name.starts_with("StrCmp")) {
        // CompareString in the user locale, returning a C-style ordering.
        const bool folded = name.starts_with("StrCmpI") || name.starts_with("StrCmpNI");
        const bool counted = name.starts_with("StrCmpN");
        auto count = [&](Va p) -> Va {
            if (!counted) return Va(-1);
            const auto limit = static_cast<int>(c.arg(2));
            if (limit <= 0) return 0;
            std::size_t n = 0;
            while (n < std::size_t(limit) && unit_at(p,n)) ++n;
            return n;
        };
        if (counted && static_cast<int>(c.arg(2)) <= 0) return 0;
        if (!c.arg(0) || !c.arg(1)) return Va(Dword(c.arg(0) ? 1 : c.arg(1) ? -1 : 0));
        std::vector<Va> args{0x400,Va(folded ? 1 : 0),c.arg(0),count(c.arg(0)),c.arg(1),count(c.arg(1))};
        Call proxy(m,args);
        const auto result = Locale::dispatch(wide ? "CompareStringW" : "CompareStringA",proxy).value_or(2);
        return Va(Dword(int(result) - 2));
    }
    if (name == "StrCpyW" || name == "StrCatW") {
        if (!c.arg(0) || !c.arg(1)) return c.arg(0);
        const auto source = units(c.arg(1));
        const auto at = name == "StrCatW" ? units(c.arg(0)).size() : 0;
        write(c.arg(0) + 2*at,source);
        return c.arg(0);
    }
    if (name == "StrCpyNW") {
        // Copies at most n-1 characters and always terminates.
        const auto n = static_cast<int>(c.arg(2));
        if (!c.arg(0) || n <= 0) return c.arg(0);
        std::size_t i = 0;
        if (c.arg(1))
            for (; int(i) < n - 1; ++i) {
                const auto ch = m.read<char16_t>(c.arg(1) + 2*i);
                if (!ch) break;
                m.write<char16_t>(c.arg(0) + 2*i,ch);
            }
        m.write<char16_t>(c.arg(0) + 2*i,0);
        return c.arg(0);
    }
    if (name.starts_with("StrDup")) {
        const auto text = c.arg(0) ? units(c.arg(0)) : String();
        const auto bytes = (text.size() + 1) * unit;
        const std::array<Va,2> args{0,bytes};
        Call proxy(m,args);
        const auto copy = vm_.dispatch("LocalAlloc",proxy).value_or(0);
        if (!copy) return 0;
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char16_t ch = i < text.size() ? text[i] : 0;
            if (wide) m.write<char16_t>(copy + 2*i,ch);
            else m.write<std::uint8_t>(copy + i,std::uint8_t(ch));
        }
        return copy;
    }
    if (name.starts_with("StrToInt")) {
        const bool ex = name.starts_with("StrToIntEx");
        if (ex && c.arg(2)) m.write<int>(c.arg(2),0);
        if (!c.arg(0)) return 0;
        const auto text = units(c.arg(0));
        std::size_t i = 0;
        if (ex) while (i < text.size() && (text[i] == u' ' || text[i] == u'\t' || text[i] == u'\n')) ++i;
        // The simple form knows a minus only.
        bool negative = false;
        if (i < text.size() && (text[i] == u'-' || (ex && text[i] == u'+'))) negative = text[i++] == u'-';
        unsigned base = 10;
        if (ex && (Dword(c.arg(1)) & 1) && i + 1 < text.size() && text[i] == u'0' && (text[i+1] | 32) == u'x') {
            base = 16;
            i += 2;
        }
        std::int64_t value = 0;
        bool any = false;
        for (; i < text.size(); ++i) {
            const int d = hex(text[i]);
            if (d < 0 || unsigned(d) >= base) break;
            value = value * base + d;
            any = true;
        }
        const int result = static_cast<int>(negative && base == 10 ? -value : value); // hexadecimal has no sign
        if (!ex) return Va(Dword(result));
        if (c.arg(2)) m.write<int>(c.arg(2),result);
        return any;
    }
    if (name.starts_with("StrFromTimeInterval")) {
        // (buffer, characters, milliseconds, significant digits)
        const auto buffer = c.arg(0);
        const auto capacity = static_cast<unsigned>(c.arg(1));
        const auto seconds = Dword((Va(Dword(c.arg(2))) + 500) / 1000);
        int budget = std::clamp(static_cast<int>(c.arg(3)), 1, 6);
        const unsigned values[]{seconds / 3600, seconds / 60 % 60, seconds % 60};
        const char16_t* labels[]{u" hr", u" min", u" sec"};
        String text;
        bool started = false;
        for (unsigned i = 0; i < 3 && budget > 0; ++i) {
            unsigned v = values[i];
            if (!started && !v && i < 2) continue;
            started = true;
            const auto digits_in = static_cast<int>(std::to_string(v).size());
            if (digits_in > budget) {
                unsigned scale = 1;
                for (int k = 0; k < digits_in - budget; ++k) scale *= 10;
                v = v / scale * scale;
            }
            budget -= digits_in;
            text += u" " + utf16(std::to_string(v)) + labels[i];
        }
        if (!buffer || !capacity) return 0;
        if (length_of(text) + 1 > capacity) text.resize(capacity - 1);
        write(buffer,text);
        return length_of(text);
    }
    if (name.starts_with("ParseURL")) {
        // PARSEDURL { cbSize; pszProtocol; cchProtocol; pszSuffix; cchSuffix; nScheme }.
        const auto url = c.arg(0), out = c.arg(1);
        if (!url || !out || m.read<Dword>(out) != 40) return e_invalidarg;
        const auto text = units(url);
        const auto n = scheme_length(text);
        if (!n) {
            m.write<Va>(out+8,0); // the scheme stays as it was
            return invalid_syntax;
        }
        m.write<Va>(out+8,url);
        m.write<Dword>(out+16,Dword(n));
        m.write<Va>(out+24,url + (n+1)*unit);
        m.write<Dword>(out+32,Dword(text.size() - n - 1));
        m.write<int>(out+36,scheme_number(text.substr(0,n)));
        return ok;
    }
    if (name.starts_with("PathIsURL")) {
        if (!c.arg(0)) return 0;
        return scheme_length(units(c.arg(0))) != 0;
    }
    if (name == "HashData" || name.starts_with("UrlHash")) {
        // HashData(data, size, hash, hash size); UrlHash(url, hash, hash size).
        static const auto table = pearson_table();
        std::vector<std::uint8_t> data;
        Va out, size;
        if (name == "HashData") {
            if (!c.arg(0) || !c.arg(2) || Dword(c.arg(3)) > 256)
                return e_invalidarg;
            if (!Dword(c.arg(1)) || !Dword(c.arg(3))) return ok; // neither buffer is touched
            data.resize(Dword(c.arg(1)));
            m.read(c.arg(0),data.data(),data.size());
            out = c.arg(2); size = Dword(c.arg(3));
        } else {
            if (!c.arg(0) || !c.arg(1) || !Dword(c.arg(2)) || Dword(c.arg(2)) > 256) return e_invalidarg;
            const auto bytes = utf8(read(c.arg(0)));
            data.assign(bytes.begin(),bytes.end());
            out = c.arg(1); size = Dword(c.arg(2));
        }
        std::vector<std::uint8_t> hash(size);
        for (Va i = 0; i < size; ++i) {
            auto h = table[(i + (data.empty() ? 0 : data[0])) & 255];
            for (const auto byte : data) h = table[h ^ byte];
            hash[i] = h;
        }
        m.write(out,hash.data(),hash.size());
        return ok;
    }
    if (name.starts_with("UrlUnescape")) {
        const auto url = c.arg(0);
        const auto flags = Dword(c.arg(3));
        if (!url) return e_invalidarg;
        // The narrow form replaces bytes. It does not look at characters.
        const auto text = unescape(units(url),flags,wide);
        if (flags & unescape_inplace) return put_units(url,text), ok;
        if (!c.arg(1) || !c.arg(2) || !m.read<Dword>(c.arg(2))) return e_invalidarg;
        const bool fits = m.read<Dword>(c.arg(2)) > text.size();
        m.write<Dword>(c.arg(2),Dword(text.size() + !fits));
        if (fits) put_units(c.arg(1),text);
        return fits ? ok : e_pointer;
    }
    if (name.starts_with("UrlEscape")) {
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return e_invalidarg;
        const auto flags = Dword(c.arg(3));
        if (!wide && (flags & as_utf8)) return 0x80004001; // E_NOTIMPL
        return store(c.arg(1),c.arg(2),escape(units(c.arg(0)),flags,wide));
    }
    if (name.starts_with("UrlCreateFromPath")) {
        if (!c.arg(0) || !c.arg(2)) return e_invalidarg;
        const auto path = read(c.arg(0));
        if (scheme_length(path) > 1) {
            const auto status = store(c.arg(1),c.arg(2),path);
            return status == ok ? s_false : status;
        }
        return store(c.arg(1),c.arg(2),path_to_url(path));
    }
    if (name.starts_with("UrlGetPart")) {
        // (url, out, count*, part, flags)
        if (!c.arg(0) || !c.arg(1) || !c.arg(2) || !m.read<Dword>(c.arg(2))) return e_invalidarg;
        const auto url = read(c.arg(0));
        String result;
        const auto status = url_part(url,Dword(c.arg(3)),Dword(c.arg(4)) & keep_scheme,result);
        if (status == s_false) {
            write(c.arg(1),String());
            m.write<Dword>(c.arg(2),0);
            return wide ? ok : s_false; // only the narrow form tells an empty part
        }
        return status == ok ? store(c.arg(1),c.arg(2),result) : status;
    }
    if (name.starts_with("UrlCanonicalize")) {
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return e_invalidarg;
        auto url = read(c.arg(0));
        while (!url.empty() && url.back() <= u' ') url.pop_back();
        url.erase(0,std::min(url.size(),url.find_first_not_of(std::u16string_view(
            u"\1\2\3\4\5\6\7\10\11\12\13\14\15\16\17\20\21\22\23\24\25\26\27\30\31\32\33\34\35\36\37 "))));
        return store(c.arg(1),c.arg(2),canonicalize(url,Dword(c.arg(3))));
    }
    if (name.starts_with("UrlCombine")) {
        // (base, relative, out, count*, flags)
        if (!c.arg(0) || !c.arg(1) || !c.arg(3)) return e_invalidarg;
        const auto flags = Dword(c.arg(4));
        const auto result = canonicalize(combine(read(c.arg(0)),read(c.arg(1)),!(flags & dont_simplify)),flags);
        if (m.read<Dword>(c.arg(3))) return store(c.arg(2),c.arg(3),result);
        m.write<Dword>(c.arg(3),Dword(length_of(result)+1)); // only this one tells the size for no room at all
        return e_pointer;
    }
    if (name.starts_with("UrlApplyScheme")) {
        // (input, out, count*, flags): GUESSSCHEME 2, GUESSFILE 4,
        // DEFAULT 1, FORCEAPPLY 8.
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return e_invalidarg;
        const auto text = read(c.arg(0));
        const auto flags = Dword(c.arg(3));
        if (scheme_length(text) > 1 && !(flags & 8)) return s_false;
        if (flags & 4) {
            const bool drive = text.size() >= 2 && text[1] == u':';
            if (drive || text.starts_with(u"\\\\")) return store(c.arg(1),c.arg(2),path_to_url(text));
        }
        if (flags & 2) {
            String lowered = text;
            for (auto& ch : lowered) ch = lower(ch);
            if (lowered.starts_with(u"www.")) return store(c.arg(1),c.arg(2),u"http://" + text);
            if (lowered.starts_with(u"ftp.")) return store(c.arg(1),c.arg(2),u"ftp://" + text);
        }
        if (flags & 1) return store(c.arg(1),c.arg(2),u"http://" + text);
        return s_false;
    }
    if (name.starts_with("PathBuildRoot")) {
        const auto root = c.arg(0);
        const auto drive = static_cast<int>(c.arg(1));
        if (!root) return 0;
        if (drive < 0 || drive > 25) { write(root,String()); return root; }
        write(root,String{char16_t(u'A' + drive),u':',u'\\'});
        return root;
    }
    if (name.starts_with("PathCommonPrefix")) {
        // Length of the common leading path components.
        if (!c.arg(0) || !c.arg(1)) return 0;
        const auto a = read(c.arg(0)), b = read(c.arg(1));
        std::size_t i = 0, common = 0;
        const bool unc = a.starts_with(u"\\\\") && b.starts_with(u"\\\\");
        if (a.starts_with(u"\\\\") != b.starts_with(u"\\\\")) return 0;
        if (unc) i = 2;
        for (;; ++i) {
            const bool end_a = i >= a.size(), end_b = i >= b.size();
            const bool sep_a = end_a || a[i] == u'\\', sep_b = end_b || b[i] == u'\\';
            if (sep_a && sep_b) {
                common = i;
                // A drive root keeps its backslash.
                if (i == 2 && a.size() > 2 && a[1] == u':' && !end_a && !end_b) common = 3;
                if (end_a || end_b) break;
                continue;
            }
            if (end_a || end_b || upper(a[i]) != upper(b[i])) break;
        }
        if (common == 2 && a.size() >= 2 && a[1] == u':' && i < 3) common = a.size() > 2 && b.size() > 2 ? 3 : 2;
        if (unc && common <= 2) return 0;
        if (c.arg(2)) write(c.arg(2),a.substr(0,common));
        return length_of(a.substr(0,common));
    }
    if (name.starts_with("PathMakePretty")) {
        if (!c.arg(0)) return 0;
        // Only the first character keeps its case.
        auto text = units(c.arg(0));
        if (std::ranges::any_of(text,[](char16_t ch) { return ch >= u'a' && ch <= u'z'; })) return 0;
        for (std::size_t i = 1; i < text.size(); ++i) {
            const auto ch = lower(text[i]);
            if (wide) m.write<char16_t>(c.arg(0) + 2*i,ch);
            else if (text[i] < 0x80) m.write<std::uint8_t>(c.arg(0) + i,std::uint8_t(ch));
        }
        return 1;
    }
    if (name.starts_with("PathRemoveBlanks")) {
        if (!c.arg(0)) return 0;
        auto text = units(c.arg(0));
        const auto first = text.find_first_not_of(u' ');
        const auto last = text.find_last_not_of(u' ');
        text = first == String::npos ? String() : text.substr(first,last - first + 1);
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char16_t ch = i < text.size() ? text[i] : 0;
            if (wide) m.write<char16_t>(c.arg(0) + 2*i,ch);
            else m.write<std::uint8_t>(c.arg(0) + i,std::uint8_t(ch));
        }
        return 0;
    }
    if (name.starts_with("PathUnquoteSpaces")) {
        if (!c.arg(0)) return 0;
        const auto text = units(c.arg(0));
        if (text.empty() || text.front() != u'"' || text.back() != u'"') return 0;
        for (std::size_t i = 1; i < std::max<std::size_t>(text.size(),2); ++i) {
            const char16_t ch = i + 1 < text.size() ? text[i] : 0;
            if (wide) m.write<char16_t>(c.arg(0) + 2*(i-1),ch);
            else m.write<std::uint8_t>(c.arg(0) + i-1,std::uint8_t(ch));
        }
        return 1;
    }
    if (name.starts_with("PathUndecorate")) {
        // file[2].txt becomes file.txt.
        if (!c.arg(0)) return 0;
        auto text = units(c.arg(0));
        const auto slash = text.find_last_of(u"\\/");
        const auto name_start = slash == String::npos ? 0 : slash + 1;
        auto dot = text.find_last_of(u'.');
        if (dot == String::npos || dot < name_start) dot = text.size();
        if (dot < name_start + 3 || text[dot-1] != u']') return 0; // the shortest is a[]
        const auto open = text.find_last_of(u'[',dot-1);
        if (open == String::npos || open <= name_start) return 0;
        for (auto i = open + 1; i < dot - 1; ++i)
            if (text[i] < u'0' || text[i] > u'9') return 0;
        text.erase(open,dot - open);
        for (std::size_t i = 0; i <= text.size(); ++i) {
            const char16_t ch = i < text.size() ? text[i] : 0;
            if (wide) m.write<char16_t>(c.arg(0) + 2*i,ch);
            else m.write<std::uint8_t>(c.arg(0) + i,std::uint8_t(ch));
        }
        return 0;
    }
    if (name.starts_with("PathSearchAndQualify")) {
        // (path, buffer, characters)
        if (!c.arg(0) || !c.arg(1)) return 0;
        try {
            const auto full = files_.full_path(read(c.arg(0)));
            if (length_of(full) + 1 > Dword(c.arg(2))) return 0;
            write(c.arg(1),full);
            return 1;
        } catch (const FileError&) { return 0; }
    }
    return std::nullopt;
}

} // namespace transmute::win64
