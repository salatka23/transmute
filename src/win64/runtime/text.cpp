#include "win64/runtime/text.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/code_pages.hpp"
#include "win64/runtime/collation.hpp"
#include "win64/runtime/darwin_framework.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <string>

// The macOS SDK ships only some headers of its ICU library.
extern "C" {
std::int32_t u_toupper(std::int32_t);
std::int32_t u_tolower(std::int32_t);
}

namespace transmute::win64 {
namespace {
#include "unicode_types.inc"

TM_FUNCTION(libicucore.A, u_toupper);
TM_FUNCTION(libicucore.A, u_tolower);

constexpr unsigned max_length = 1u << 24;

constexpr unsigned utf7_page = 65000, utf8_page = 65001, symbol_page = 42;

// The ANSI, OEM and thread code pages of this system are UTF-8.
unsigned real_page(unsigned cp) { return cp == 0 || cp == 1 || cp == 3 ? utf8_page : cp; }
bool known_page(unsigned cp) { return real_page(cp) == utf8_page || cp == utf7_page || TextPage::find(cp); }

template<class T>
std::basic_string<T> input(Call& c, Va src, int n) {
    std::basic_string<T> s;
    if (n == -1) {
        if constexpr (sizeof(T) == 1) s = c.narrow(src,max_length);
        else s = c.wide(src,max_length);
        s.push_back(0);
    } else {
        s.resize(n);
        c.memory.read(src,s.data(),s.size()*sizeof(T));
    }
    return s;
}

// Capture the input before touching either output (they may overlap it).
// Terminated strings stop at the current guest page until we know the
// next page is needed. A split UTF-16 unit is checked as one operand.
template<class T>
struct UtfInput {
    std::array<T,256> local;
    std::basic_string<T> large;

    std::basic_string_view<T> read(Memory& memory, Va src, int n) {
        if (n >= 0) {
            const auto count = static_cast<unsigned>(n);
            if (count > local.size()) large.resize(count);
            T* data = large.empty() ? local.data() : large.data();
            memory.read(src,data,count*sizeof(T));
            return {data,count};
        }
        while (large.size() < max_length) {
            const auto left = (page_size - src % page_size) / sizeof(T);
            const auto count = std::min({local.size(),max_length-large.size(),std::max<std::size_t>(1,left)});
            memory.read(src,local.data(),count*sizeof(T));
            if (const auto* end = std::char_traits<T>::find(local.data(),count,T{})) {
                const auto used = std::size_t(end-local.data()) + 1;
                if (large.empty()) return {local.data(),used};
                large.append(local.data(),used);
                return large;
            }
            large.append(local.data(),count);
            src += count*sizeof(T);
        }
        throw std::runtime_error("unterminated guest string");
    }
};

template<class T>
bool ascii(std::basic_string_view<T> text) {
    constexpr std::uint64_t mask = sizeof(T) == 1 ? 0x8080808080808080ULL : 0xff80ff80ff80ff80ULL;
    constexpr auto units = sizeof(mask)/sizeof(T);
    while (text.size() >= units) {
        std::uint64_t word;
        std::memcpy(&word,text.data(),sizeof(word));
        if (word & mask) return false;
        text.remove_prefix(units);
    }
    for (auto ch : text) if (static_cast<unsigned>(ch) >= 128) return false;
    return true;
}

template<class Out, class In>
Va ascii_output(Call& c, Va dst, int capacity, std::basic_string_view<In> text) {
    if (!capacity) return text.size();
    const auto count = std::min<std::size_t>(capacity,text.size());
    std::array<Out,256> local;
    std::basic_string<Out> large;
    if (count > local.size()) large.resize(count);
    Out* data = large.empty() ? local.data() : large.data();
    std::copy_n(text.data(),count,data);
    c.memory.write(dst,data,count*sizeof(Out));
    if (count == text.size()) return count;
    c.error(122);
    return 0;
}

template<class T>
Va output(Call& c, Va dst, int n, const std::basic_string<T>& text,
          const std::function<unsigned(std::string_view)>& lengths = nullptr) {
    if (n) {
        if (text.size() > static_cast<unsigned>(n)) {
            // What fits is still there for the caller, without half a
            // character. ATL's string classes convert a terminated string
            // into a buffer without room for the terminator and ignore the
            // error.
            auto whole = static_cast<unsigned>(n);
            if (lengths) {
                unsigned used = 0;
                while (used < text.size()) {
                    const auto step = lengths(std::string_view(reinterpret_cast<const char*>(text.data()),text.size()).substr(used));
                    if (used+step > whole) break;
                    used += step;
                }
                whole = used;
            }
            c.memory.write(dst,text.data(),whole*sizeof(T));
            c.error(122);
            return 0;
        }
        c.memory.write(dst,text.data(),text.size()*sizeof(T));
    }
    return text.size();
}

// In permissive mode emit one replacement per maximal ill-formed subpart.
// The strict path uses the same validated UTF-8/16 routines as file names.
std::u16string decode_lossy(std::string_view bytes) {
    std::u16string out;
    if (ascii(bytes)) return {bytes.begin(),bytes.end()};
    out.reserve(bytes.size());
    while (!bytes.empty()) {
        auto first = static_cast<unsigned char>(bytes[0]);
        if (first < 128) { out += first; bytes.remove_prefix(1); continue; }
        unsigned n = first < 0xc2 || first > 0xf4 ? 0 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
        unsigned i = 1;
        while (i < n && i < bytes.size()) {
            auto b = static_cast<unsigned char>(bytes[i]);
            if (b < 0x80 || b > 0xbf) break;
            if (i == 1 && ((first == 0xe0 && b < 0xa0) || (first == 0xed && b > 0x9f) ||
                           (first == 0xf0 && b < 0x90) || (first == 0xf4 && b > 0x8f))) break;
            ++i;
        }
        if (i == n) out += utf16(bytes.substr(0,n));
        else out += 0xfffd;
        bytes.remove_prefix(i);
    }
    return out;
}

std::string encode_lossy(std::u16string_view text) {
    if (ascii(text)) return {text.begin(),text.end()};
    std::u16string fixed;
    for (std::size_t i=0; i<text.size(); ++i) {
        if (text[i] < 0xd800 || text[i] > 0xdfff) continue;
        if (text[i] <= 0xdbff && i+1 < text.size() && text[i+1] >= 0xdc00 && text[i+1] <= 0xdfff) ++i;
        else {
            if (fixed.empty()) fixed = text;
            fixed[i] = 0xfffd;
        }
    }
    return utf8(fixed.empty() ? text : std::u16string_view(fixed));
}

Va code_page_info(Call& c, std::string_view name) {
    const bool extended = name != "GetCPInfo";
    const auto dst = c.arg(extended ? 2 : 1);
    auto cp = static_cast<unsigned>(c.arg(0));
    cp = real_page(cp);
    const auto* page = TextPage::find(cp);
    if (!dst || (extended && static_cast<unsigned>(c.arg(1))) ||
        !known_page(cp)) {
        c.error(87);
        return 0;
    }
    // CPINFO is 20 bytes with two padding bytes after LeadByte. CPINFOEX
    // uses those at offset 18 for UnicodeDefaultChar and appends the name.
    std::array<std::uint8_t,544> info{};
    info[0] = page ? page->longest : cp == utf7_page ? 5 : 4;
    info[4] = '?';
    if (page) // ranges of lead bytes
        for (unsigned i = 0, at = 6; i < 256 && at < 16; ++i) {
            if (!page->lead(i)) continue;
            info[at++] = i;
            while (i < 255 && page->lead(i+1)) ++i;
            info[at++] = i;
        }
    std::size_t size = 20;
    if (extended) {
        const char16_t replacement = page ? page->unknown : u'\ufffd';
        std::memcpy(info.data()+18,&replacement,2);
        std::memcpy(info.data()+20,&cp,4);
        const auto label = std::to_string(cp)+" ("+std::string(page ? page->name : cp == utf7_page ? "UTF-7" : "UTF-8")+")";
        const bool wide = name.ends_with('W');
        size = wide ? 544 : 284;
        for (std::size_t i=0; i<label.size(); ++i) info[24+(wide ? 2 : 1)*i] = label[i];
    }
    c.memory.write(dst,info.data(),size);
    return 1;
}

Va classify(Call& c, std::string_view name) {
    auto fail = [&](unsigned code) -> Va { c.error(code); return 0; };
    // Only the non-Ex wide entry omits LCID.
    const auto at = name == "GetStringTypeW" ? 0u : 1u;
    const auto type = static_cast<unsigned>(c.arg(at));
    const auto src = c.arg(at+1), dst = c.arg(at+3);
    const auto count = static_cast<int>(c.arg(at+2));
    if (type != 1 && type != 2 && type != 4) return fail(1004);
    if (!src || !dst || src == dst || !count || count > int(max_length)) return fail(87);
    const auto n = count < 0 ? -1 : count;
    std::u16string text;
    if (name.ends_with('W')) text = input<char16_t>(c,src,n);
    else {
        const auto bytes = input<char>(c,src,n);
        text = decode_lossy(bytes); // guest locale and system ACP are UTF-8
    }
    const auto column = type == 4 ? 2 : type-1;
    std::vector<std::uint16_t> result;
    result.reserve(text.size());
    for (char16_t ch : text)
        result.push_back(character_types[type_pages[type_index[ch >> 8]][ch & 255]][column]);
    c.memory.write(dst,result.data(),result.size()*2);
    return 1;
}

// UTF-7 (RFC 2152). Only the RFC's set D and the space, tab, CR and LF
// controls are written as themselves; everything else, including the
// optional direct set O, is written as modified base64 between '+' and '-'.
constexpr std::string_view base64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

bool utf7_direct(char16_t ch) {
    if ((ch >= u'A' && ch <= u'Z') || (ch >= u'a' && ch <= u'z') || (ch >= u'0' && ch <= u'9')) return true;
    return ch != 0 && ch < 128 && std::u16string_view(u"'(),-./:? \t\r\n").find(ch) !=
        std::u16string_view::npos;
}

int base64_value(unsigned char ch) {
    const auto at = base64.find(static_cast<char>(ch));
    return ch && at != base64.npos ? static_cast<int>(at) : -1;
}

std::string utf7_encode(std::u16string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size();) {
        const char16_t ch = text[i];
        if (ch == u'+') { out += "+-"; ++i; continue; }
        if (utf7_direct(ch) || ch == 0) { out += static_cast<char>(ch); ++i; continue; }
        out += '+';
        unsigned bits = 0, count = 0;
        while (i < text.size() && !utf7_direct(text[i]) && text[i] != u'+' && text[i] != 0) {
            bits = (bits << 16) | text[i++];
            count += 16;
            while (count >= 6) {
                count -= 6;
                out += base64[(bits >> count) & 63];
            }
            bits &= (1u << count) - 1;
        }
        if (count) out += base64[(bits << (6 - count)) & 63];
        out += '-';
    }
    return out;
}

std::u16string utf7_decode(std::string_view bytes) {
    std::u16string out;
    for (std::size_t i = 0; i < bytes.size();) {
        const auto ch = static_cast<unsigned char>(bytes[i]);
        if (ch != '+') { out += static_cast<char16_t>(ch); ++i; continue; }
        ++i;
        if (i < bytes.size() && bytes[i] == '-') { out += u'+'; ++i; continue; }
        unsigned bits = 0, count = 0;
        while (i < bytes.size()) {
            const int value = base64_value(static_cast<unsigned char>(bytes[i]));
            if (value < 0) break;
            ++i;
            bits = (bits << 6) | static_cast<unsigned>(value);
            count += 6;
            if (count >= 16) {
                count -= 16;
                out += static_cast<char16_t>(bits >> count);
                bits &= (1u << count) - 1;
            }
        }
        // A '-' ends the encoded run and is absorbed.
        if (i < bytes.size() && bytes[i] == '-') ++i;
    }
    return out;
}

Va convert(Call& c, bool wide_input) {
    auto fail = [&](unsigned code) -> Va { c.error(code); return 0; };
    const auto cp = static_cast<unsigned>(c.arg(0)), flags = static_cast<unsigned>(c.arg(1));
    if (cp == 65000) {
        const auto src = c.arg(2), dst = c.arg(4);
        const auto n = std::max(static_cast<int>(c.arg(3)),-1), capacity = static_cast<int>(c.arg(5));
        if (!src || !n || n > int(max_length) || capacity < 0 || (capacity && !dst) || src == dst)
            return fail(87);
        if (wide_input && (c.arg(6) || c.arg(7))) return fail(87);
        if (flags) return fail(1004);
        if (wide_input) {
            // A short buffer receives as much of the result as fits.
            const auto text = utf7_encode(input<char16_t>(c,src,n));
            if (capacity && text.size() > static_cast<unsigned>(capacity)) {
                c.memory.write(dst,text.data(),static_cast<unsigned>(capacity));
                return fail(122);
            }
            return output(c,dst,capacity,text);
        }
        return output(c,dst,capacity,utf7_decode(input<char>(c,src,n)));
    }
    const auto src = c.arg(2), dst = c.arg(4);
    const auto n = std::max(static_cast<int>(c.arg(3)),-1), capacity = static_cast<int>(c.arg(5));
    const bool unicode = real_page(cp) == utf8_page;
    const auto* page = unicode ? nullptr : TextPage::find(cp);
    if ((!unicode && !page && cp != symbol_page) || !src || !n || n > int(max_length) ||
        capacity < 0 || (capacity && !dst) || src == dst) return fail(87);
    if (cp == symbol_page) {
        // Bytes of a symbol font are characters of the private use area.
        if (flags) return fail(1004);
        if (!wide_input) {
            std::u16string out;
            for (const unsigned char byte : input<char>(c,src,n)) out += byte < 32 ? byte : 0xf000+byte;
            return output(c,dst,capacity,out);
        }
        if (c.arg(6) || c.arg(7)) return fail(87);
        std::string out;
        for (const auto ch : input<char16_t>(c,src,n)) {
            if (ch >= 32 && (ch < 0xf020 || ch > 0xf0ff)) return fail(1113);
            out += char(ch);
        }
        return output(c,dst,capacity,out);
    }
    const unsigned strict = wide_input ? 0x80 : 8;
    const unsigned allowed = page && page->longest > 2 ? (wide_input ? 0 : 8) : wide_input ? 0x6f0 : 0xf;
    if (flags & ~(cp == utf8_page ? strict : allowed)) return fail(1004);
    if (!wide_input) {
        if (!page) {
            UtfInput<char> captured;
            const auto text = captured.read(c.memory,src,n);
            if (ascii(text)) return ascii_output<char16_t>(c,dst,capacity,text);
            try { return output(c,dst,capacity,utf16(text)); }
            catch (const FileError&) {
                if (flags & strict) return fail(1113);
                return output(c,dst,capacity,decode_lossy(text));
            }
        }
        bool exact{};
        const auto out = page->decode(input<char>(c,src,n),exact);
        return exact || !(flags & strict) ? output(c,dst,capacity,out) : fail(1113);
    }
    if (!page) {
        UtfInput<char16_t> captured;
        const auto text = captured.read(c.memory,src,n);
        const auto length = [](std::string_view rest) {
            const auto first = static_cast<unsigned char>(rest[0]);
            return first < 0xc0 ? 1u : first < 0xe0 ? 2u : first < 0xf0 ? 3u : 4u;
        };
        if (c.arg(7)) c.memory.write<unsigned>(c.arg(7),0);
        if (ascii(text)) return ascii_output<char>(c,dst,capacity,text);
        try { return output(c,dst,capacity,utf8(text),length); }
        catch (const FileError&) {
            if (flags & strict) return fail(1113);
            return output(c,dst,capacity,encode_lossy(text),length);
        }
    }
    const auto text = input<char16_t>(c,src,n);
    std::string replacement = "?";
    if (c.arg(6)) {
        replacement = c.memory.read<char>(c.arg(6));
        if (page->lead(replacement[0])) replacement += c.memory.read<char>(c.arg(6)+1);
    }
    bool exact{};
    const auto out = page->encode(text,replacement,!(flags & 0x400),exact);
    if (!exact && (flags & strict)) return fail(1113);
    const auto result = output(c,dst,capacity,out,[&](std::string_view rest) { return page->lead(rest[0]) && rest.size() > 1 ? 2u : 1u; });
    // Only characters that were written count.
    if (c.arg(7)) c.memory.write<unsigned>(c.arg(7),result && !exact);
    return result;
}

} // namespace

bool Text::valid_code_page(unsigned cp) { return cp > 3 && (cp == utf8_page || TextPage::find(cp)); }

std::u16string Text::decode_bytes(unsigned cp, std::string_view text) {
    if (text.empty()) return {};
    if (cp == utf8_page) return decode_lossy(text);
    bool exact{};
    if (const auto* page = TextPage::find(cp)) return page->decode(text,exact);
    throw FileError(87,"unsupported code page");
}

std::string Text::encode_bytes(unsigned cp, std::u16string_view text) {
    if (text.empty()) return {};
    if (cp == utf8_page) return encode_lossy(text);
    bool exact{};
    if (const auto* page = TextPage::find(cp)) return page->encode(text,"?",true,exact);
    throw FileError(87,"unsupported code page");
}

std::uint16_t Text::character_flags(char16_t ch) {
    return character_types[type_pages[type_index[ch >> 8]][ch & 255]][0] & 0x1ffu;
}

char16_t Text::change_case(char16_t ch, bool upper) {
    if ((ch >= 0xd800 && ch < 0xe000) || ch == 0xffff) return ch;
    if (ch <= 127) {
        if (upper && ch >= u'a' && ch <= u'z') return ch - 32;
        if (!upper && ch >= u'A' && ch <= u'Z') return ch + 32;
        return ch;
    }
    // The letters of Turkish keep their case without its rules.
    if (ch == 0x130 || ch == 0x131) return ch;
    const auto other = upper ? u_toupper(ch) : u_tolower(ch);
    return other > 0 && other < 0x10000 ? static_cast<char16_t>(other) : ch;
}

bool Text::supports(std::string_view name) {
    constexpr std::string_view api[]{
        "GetCPInfo","GetCPInfoExW","GetCPInfoExA",
        "GetStringTypeW","GetStringTypeA","GetStringTypeExW","GetStringTypeExA",
        "MultiByteToWideChar","WideCharToMultiByte","CharUpperW","CharLowerW","CharUpperBuffW",
        "CharLowerBuffW","CharPrevExA","CharPrevA","CharNextA","IsValidCodePage","IsDBCSLeadByte",
        "IsDBCSLeadByteEx","lstrcpynA","lstrcpynW","lstrcpyA","lstrcpyW","lstrcatA","lstrcatW",
        "lstrcmpA","lstrcmpW","lstrcmpiA","lstrcmpiW","CompareStringOrdinal","FindStringOrdinal"
    };
    return std::ranges::find(api,name) != std::end(api);
}

std::optional<Va> Text::dispatch(std::string_view name, Call& c) {
    if (name.starts_with("GetCPInfo")) return code_page_info(c,name);
    if (name.starts_with("GetStringType")) return classify(c,name);
    if (name == "MultiByteToWideChar" || name == "WideCharToMultiByte") return convert(c,name.front() == 'W');
    if (name.starts_with("lstr")) {
        const auto dst=c.arg(0), src=c.arg(1);
        const bool wide=name.ends_with('W');
        if (name.starts_with("lstrcmp")) {
            // A null string sorts before every other string. The strings
            // themselves are not limited to MAX_PATH-like lengths.
            if (!dst || !src) return static_cast<unsigned>((dst!=0)-(src!=0));
            constexpr std::size_t unlimited=std::size_t{1}<<28;
            auto read=[&](Va address) { return wide ? c.wide(address,unlimited) : utf16(c.narrow(address,unlimited)); };
            auto a=read(dst), b=read(src);
            const auto order=collation::compare(a,b,name.starts_with("lstrcmpi") ? collation::ignore_case : 0,"en-US");
            return static_cast<unsigned>((order>0)-(order<0));
        }
        if (!src || !dst) return 0;
        const int n=name.starts_with("lstrcpyn") ? static_cast<int>(c.arg(2)) : int(max_length);
        if (n<=0) return dst;
        const auto unit=wide ? 2 : 1;
        const auto pos=name.starts_with("lstrcat") ? (wide ? c.wide(dst).size() : c.narrow(dst).size()) : 0;
        Va at=dst+pos*unit;
        for (int i=0;i<n;++i) {
            unsigned ch=0;
            if (i<n-1) ch=wide ? c.memory.read<char16_t>(src+2*i) : c.memory.read<unsigned char>(src+i);
            if (wide) c.memory.write<char16_t>(at,ch);
            else c.memory.write<unsigned char>(at,ch);
            if (!ch) break;
            at+=unit;
        }
        return dst;
    }
    if (name == "CompareStringOrdinal") {
        auto read=[&](unsigned i) {
            const auto n=static_cast<int>(c.arg(i+1));
            if (n < 0) return c.wide(c.arg(i));
            return input<char16_t>(c,c.arg(i),n);
        };
        if (!c.arg(0) || !c.arg(2) || static_cast<int>(c.arg(1)) > int(max_length) ||
            static_cast<int>(c.arg(3)) > int(max_length)) { c.error(87); return 0; }
        auto a=read(0), b=read(2);
        if (static_cast<unsigned>(c.arg(4))) {
            for (auto& ch : a) ch=change_case(ch,true);
            for (auto& ch : b) ch=change_case(ch,true);
        }
        return 2+(a>b)-(a<b);
    }
    if (name == "FindStringOrdinal") {
        // (flags, source, cchSource, value, cchValue, bIgnoreCase). A count
        // of -1 means null-terminated. Not found returns -1 with
        // ERROR_SUCCESS; case-insensitive matching uses the ordinal
        // uppercase mapping of CompareStringOrdinal.
        constexpr std::uint32_t starts=0x00100000, ends=0x00200000, from_start=0x00400000, from_end=0x00800000;
        const auto flags=static_cast<std::uint32_t>(c.arg(0));
        const auto source_count=static_cast<int>(c.arg(2)), value_count=static_cast<int>(c.arg(4));
        if (c.arg(1) && c.arg(3) && flags!=starts && flags!=ends && flags!=from_start && flags!=from_end) {
            c.error(1004);
            return UINT32_MAX;
        }
        if (!c.arg(1) || !c.arg(3) ||
            source_count < -1 || value_count < -1) { c.error(87); return UINT32_MAX; }
        auto read=[&](Va at,int n) { return n < 0 ? c.wide(at) : input<char16_t>(c,at,n); };
        auto source=read(c.arg(1),source_count), value=read(c.arg(3),value_count);
        if (static_cast<unsigned>(c.arg(5))) {
            for (auto& ch : source) ch=change_case(ch,true);
            for (auto& ch : value) ch=change_case(ch,true);
        }
        c.error(0);
        std::size_t at=std::u16string::npos;
        if (value.size() <= source.size()) {
            if (flags==starts) at=source.starts_with(value) ? 0 : at;
            else if (flags==ends) at=source.ends_with(value) ? source.size()-value.size() : at;
            else if (flags==from_start) at=source.find(value);
            else at=source.rfind(value);
        }
        return at==std::u16string::npos ? Va{UINT32_MAX} : Va{at};
    }
    if (name == "CharUpperW" || name == "CharLowerW" || name == "CharUpperBuffW" || name == "CharLowerBuffW") {
        const auto p = c.arg(0);
        const bool upper = name[4] == 'U', counted = name.ends_with("BuffW");
        if (!counted && p <= 65535) return change_case(p,upper);
        const auto n = counted ? static_cast<unsigned>(c.arg(1)) : c.wide(p,max_length).size();
        for (Va i=0; i<n; ++i) {
            const auto v = c.memory.read<char16_t>(p+2*i);
            c.memory.write(p+2*i,change_case(v,upper));
        }
        return counted ? n : p;
    }
    if (name == "IsValidCodePage") {
        const auto cp = static_cast<unsigned>(c.arg(0));
        return cp > 3 && known_page(cp);
    }
    if (name == "IsDBCSLeadByte") return 0;
    if (name == "IsDBCSLeadByteEx") {
        const auto* page = TextPage::find(static_cast<unsigned>(c.arg(0)));
        return page && page->lead(static_cast<std::uint8_t>(c.arg(1)));
    }
    if (name == "CharPrevExA" || name == "CharPrevA") {
        auto offset = name == "CharPrevExA" ? 1u : 0u;
        const auto start = c.arg(offset), p = c.arg(offset+1);
        if (p <= start) return start;
        auto at = p-1;
        if (!offset || real_page(static_cast<unsigned>(c.arg(0))) == utf8_page)
            while (at > start && p-at < 4 && (c.memory.read<std::uint8_t>(at)&0xc0) == 0x80) --at;
        else if (const auto* page = TextPage::find(static_cast<unsigned>(c.arg(0))); page && page->longest == 2) {
            // The byte before is a second byte after an odd number of
            // possible lead bytes.
            unsigned leads = 0;
            while (at-leads > start && page->lead(c.memory.read<std::uint8_t>(at-1-leads))) ++leads;
            if (leads & 1) --at;
        }
        return at;
    }
    if (name == "CharNextA") {
        auto p = c.arg(0);
        if (!c.memory.read<char>(p)) return p;
        do { ++p; } while (p-c.arg(0)<4 && (c.memory.read<std::uint8_t>(p)&0xc0) == 0x80);
        return p;
    }
    return std::nullopt;
}

} // namespace transmute::win64
