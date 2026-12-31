// ntdll counted strings (UNICODE_STRING, ANSI_STRING, OEM_STRING) and the
// Rtl conversions, comparisons and integer formatting around them, from
// the Windows Driver Kit reference on Microsoft Learn.
//
// A counted string is { USHORT Length; USHORT MaximumLength; PCHAR Buffer; }
// with byte counts; Buffer sits at offset 8 on x64. Strings that these
// functions allocate come from the process heap, so RtlFree*String and
// RtlFreeHeap(GetProcessHeap()) release them. The ANSI and OEM code pages
// are the process code pages that MultiByteToWideChar uses.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;

constexpr Dword success = 0, buffer_overflow = 0x80000005, invalid_parameter = 0xc000000d,
                no_memory = 0xc0000017, buffer_too_small = 0xc0000023, name_too_long = 0xc0000106,
                invalid_parameter_2 = 0xc00000f0, not_found = 0xc0000225;

constexpr Name names[]{
    "RtlInitUnicodeString","RtlInitUnicodeStringEx","RtlInitAnsiString","RtlInitAnsiStringEx","RtlInitString",
    "RtlCreateUnicodeString","RtlCreateUnicodeStringFromAsciiz","RtlFreeUnicodeString","RtlFreeAnsiString",
    "RtlFreeOemString","RtlCopyUnicodeString","RtlCopyString","RtlAppendUnicodeStringToString",
    "RtlAppendUnicodeToString","RtlAppendStringToString","RtlAppendAsciizToString",
    "RtlCompareUnicodeString","RtlCompareUnicodeStrings","RtlEqualUnicodeString","RtlCompareString",
    "RtlEqualString","RtlPrefixUnicodeString","RtlPrefixString","RtlUpcaseUnicodeChar","RtlDowncaseUnicodeChar",
    "RtlUpperChar","RtlUpcaseUnicodeString","RtlDowncaseUnicodeString","RtlUpperString",
    "RtlAnsiStringToUnicodeString","RtlUnicodeStringToAnsiString","RtlOemStringToUnicodeString",
    "RtlUnicodeStringToOemString","RtlUpcaseUnicodeStringToAnsiString","RtlUpcaseUnicodeStringToOemString",
    "RtlMultiByteToUnicodeN","RtlOemToUnicodeN","RtlUnicodeToMultiByteN","RtlUnicodeToOemN",
    "RtlUpcaseUnicodeToMultiByteN","RtlUpcaseUnicodeToOemN","RtlMultiByteToUnicodeSize",
    "RtlUnicodeToMultiByteSize","RtlAnsiStringToUnicodeSize","RtlxAnsiStringToUnicodeSize",
    "RtlOemStringToUnicodeSize","RtlxOemStringToUnicodeSize","RtlUnicodeStringToAnsiSize",
    "RtlxUnicodeStringToAnsiSize","RtlUnicodeStringToOemSize","RtlxUnicodeStringToOemSize",
    "RtlUTF8ToUnicodeN","RtlUnicodeToUTF8N","RtlAnsiCharToUnicodeChar",
    "RtlCharToInteger","RtlIntegerToChar","RtlUnicodeStringToInteger","RtlIntegerToUnicodeString",
    "RtlInt64ToUnicodeString","RtlHashUnicodeString","RtlDuplicateUnicodeString",
    "RtlFindCharInUnicodeString","RtlComputeCrc32","RtlCompareMemory","RtlCompareMemoryUlong",
    "RtlValidateUnicodeString","RtlStringFromGUID","RtlGUIDFromString","RtlIsTextUnicode",
    "_itoa","_ltoa","_ultoa","_i64toa","_ui64toa","_itow","_ltow","_ultow","_i64tow","_ui64tow",
    "toupper","tolower","towupper","towlower",
    "isalnum","isalpha","iscntrl","isdigit","isgraph","islower","isprint","ispunct","isspace","isupper","isxdigit",
    "iswalpha","iswctype","iswdigit","iswlower","iswspace","iswxdigit",
};

struct Counted {
    std::uint16_t length{}, maximum{};
    Va buffer{};
};

char16_t upcase(char16_t c) { return Text::change_case(c,true); }
char16_t downcase(char16_t c) { return Text::change_case(c,false); }

template<class T>
std::size_t terminated_length(Memory& memory, Va address) {
    std::array<T,128> chunk;
    std::size_t length = 0;
    for (;;) {
        const auto left = (page_size - address % page_size) / sizeof(T);
        const auto count = std::min(chunk.size(),std::max<std::size_t>(1,left));
        memory.read(address,chunk.data(),count*sizeof(T));
        if (const auto* end = std::char_traits<T>::find(chunk.data(),count,T{}))
            return length + (end-chunk.data());
        length += count;
        address += count*sizeof(T);
    }
}

// The N and Size variants have byte counts in both directions. Capture
// short inputs on the stack, including when source and destination overlap.
template<class In, class Out>
Va convert_n(Call& c, Memory& m, bool size_only, bool utf8, bool upper = false) {
    const auto src = c.arg(size_only ? 1 : 3);
    const auto count = Dword(c.arg(size_only ? 2 : 4)) / sizeof(In);
    const auto dest = size_only ? Va{} : c.arg(0);
    const auto written = c.arg(size_only ? 0 : 2);
    std::array<In,256> local;
    std::basic_string<In> large;
    if (count > local.size()) large.resize(count);
    auto* data = large.empty() ? local.data() : large.data();
    if (count) m.read(src,data,count*sizeof(In));
    if (utf8 && !src) return invalid_parameter;
    if (upper) for (std::size_t i = 0; i < count; ++i) data[i] = upcase(data[i]);

    const bool measure = size_only || (utf8 && !dest);
    const auto limit = measure ? SIZE_MAX : Dword(c.arg(1)) / sizeof(Out);
    std::size_t units = count;
    const std::basic_string_view<In> input(data,count);
    if (count <= local.size() && std::ranges::all_of(input, [](In ch) { return unsigned(ch) < 128; })) {
        if (!measure && limit && count) {
            std::array<Out,256> output;
            const auto used = std::min(limit,units);
            std::copy_n(data,used,output.data());
            m.write(dest,output.data(),used*sizeof(Out));
        }
    } else {
        std::basic_string<Out> output;
        if constexpr (sizeof(In) == 1) output = Text::decode_bytes(65001,input);
        else output = Text::encode_bytes(65001,input);
        units = output.size();
        if (!measure && limit && units) m.write(dest,output.data(),std::min(limit,units)*sizeof(Out));
    }
    if (size_only || written) m.write<Dword>(written,Dword(std::min(limit,units)*sizeof(Out)));
    return utf8 && units > limit ? buffer_too_small : success;
}

// NTDLL classifies without a locale: the narrow functions know ASCII and the
// wide ones Latin-1; anything above has no type. Bits are the C1_* flags.
constexpr Dword c1_upper = 1, c1_lower = 2, c1_digit = 4, c1_space = 8, c1_punct = 0x10, c1_control = 0x20,
                c1_blank = 0x40, c1_hex = 0x80, c1_alpha = 0x100;

Dword character_type(Dword ch, bool wide) {
    if (ch >= (wide ? 0x100u : 0x80u)) return 0;
    if (ch == '\t') return c1_control | c1_space | (wide ? c1_blank : 0);
    if (ch >= '\n' && ch <= '\r') return c1_control | c1_space;
    if (ch < 0x20 || (ch >= 0x7f && ch < 0xa0)) return c1_control;
    if (ch == ' ' || ch == 0xa0) return c1_blank | c1_space;
    if (ch >= '0' && ch <= '9') return c1_digit | c1_hex;
    if (ch == 0xb2 || ch == 0xb3 || ch == 0xb9) return c1_digit | c1_punct; // superscripts
    const auto letter = ch & ~0x20u;
    if (letter >= 'A' && letter <= 'Z')
        return c1_alpha | (ch & 0x20 ? c1_lower : c1_upper) | (letter <= 'F' ? c1_hex : 0);
    if (ch == 0xdf) return c1_alpha | c1_lower;
    if (ch >= 0xc0 && letter != 0xd7) return c1_alpha | (ch & 0x20 ? c1_lower : c1_upper);
    return c1_punct;
}

Dword type_mask(Name test) {
    constexpr Dword letter = c1_upper | c1_lower, graph = letter | c1_digit | c1_punct;
    constexpr std::pair<Name,Dword> masks[]{
        {"alnum",letter | c1_digit}, {"alpha",letter}, {"cntrl",c1_control}, {"digit",c1_digit},
        {"graph",graph}, {"lower",c1_lower}, {"print",graph | c1_blank}, {"punct",c1_punct},
        {"space",c1_space}, {"upper",c1_upper}, {"xdigit",c1_hex},
    };
    for (auto [name,mask] : masks) if (name == test) return mask;
    return 0;
}

int compare(std::u16string_view a, std::u16string_view b, bool fold) {
    const auto n = std::min(a.size(),b.size());
    for (std::size_t i = 0; i < n; ++i) {
        int x = a[i], y = b[i];
        if (fold) { x = upcase(char16_t(x)); y = upcase(char16_t(y)); }
        if (x != y) return x - y;
    }
    return int(a.size()) - int(b.size());
}

int compare_bytes(std::string_view a, std::string_view b, bool fold) {
    const auto n = std::min(a.size(),b.size());
    for (std::size_t i = 0; i < n; ++i) {
        int x = static_cast<unsigned char>(a[i]), y = static_cast<unsigned char>(b[i]);
        if (fold) { x = upcase(char16_t(x)); y = upcase(char16_t(y)); }
        if (x != y) return x - y;
    }
    return int(a.size()) - int(b.size());
}

// RtlCharToInteger / RtlUnicodeStringToInteger: optional white space and
// sign, an optional 0x/0o/0b prefix when base is 0, then digits of the base
// until the first character that is not one. The result wraps to 32 bits.
Dword parse_integer(std::u16string_view s, Dword base, Dword& value) {
    std::size_t i = 0;
    while (i < s.size() && s[i] <= u' ' && s[i]) ++i;
    bool negative = false;
    if (i < s.size() && (s[i] == u'+' || s[i] == u'-')) negative = s[i++] == u'-';
    if (!base) {
        base = 10;
        if (i + 1 < s.size() && s[i] == u'0') {
            switch (s[i+1]) {
            case u'x': base = 16; i += 2; break;
            case u'o': base = 8; i += 2; break;
            case u'b': base = 2; i += 2; break;
            }
        }
    } else if (base != 2 && base != 8 && base != 10 && base != 16) return invalid_parameter;
    Dword result = 0;
    for (; i < s.size(); ++i) {
        const auto c = s[i];
        Dword digit;
        if (c >= u'0' && c <= u'9') digit = c - u'0';
        else if (c >= u'a' && c <= u'z') digit = c - u'a' + 10;
        else if (c >= u'A' && c <= u'Z') digit = c - u'A' + 10;
        else break;
        if (digit >= base) break;
        result = result * base + digit;
    }
    value = negative ? Dword(0u - result) : result;
    return success;
}

std::string format_integer(std::uint64_t value, Dword base, bool lower = false) {
    std::string digits;
    do {
        const auto d = value % base;
        digits.insert(digits.begin(),char(d < 10 ? '0' + d : (lower ? 'a' : 'A') + d - 10));
        value /= base;
    } while (value);
    return digits;
}

} // namespace

bool Runtime::nt_string_export(std::string_view library, std::string_view name) {
    return library == "ntdll.dll" && std::ranges::find(names,name) != std::end(names);
}

std::optional<Va> Runtime::nt_string_api(std::string_view name, Call& c) {
    if (std::ranges::find(names,name) == std::end(names)) return std::nullopt;
    auto& m = memory_;
    static_assert(sizeof(Counted) == 16 && offsetof(Counted,buffer) == 8);
    auto get = [&](Va address) { return m.read<Counted>(address); };
    auto put = [&](Va address, std::uint16_t length, std::uint16_t maximum, Va buffer) {
        m.write(address,std::array<std::uint16_t,2>{length,maximum});
        m.write<Va>(address+8,buffer);
    };
    auto wide = [&](Va address) {
        const auto s = get(address);
        std::u16string text(s.length/2,u'\0');
        if (!text.empty()) m.read(s.buffer,text.data(),2*text.size());
        return text;
    };
    auto bytes = [&](Va address) {
        const auto s = get(address);
        std::string text(s.length,'\0');
        if (!text.empty()) m.read(s.buffer,text.data(),text.size());
        return text;
    };
    // Code page of the 8-bit side. The ANSI and OEM code pages, like
    // GetACP and GetOEMCP, are UTF-8.
    constexpr unsigned cp = 65001;
    auto free_buffer = [&](Va address) {
        if (!address) return;
        const auto s = get(address);
        if (s.buffer) vm_.release(s.buffer);
        put(address,0,0,0);
    };
    // Store `text` in a UNICODE_STRING, allocating or filling the caller's
    // buffer. A full caller buffer gets as much as fits.
    auto store_wide = [&](Va dest, std::u16string_view text, bool allocate) -> Dword {
        const auto length = 2 * text.size();
        if (length > 0xfffe) return invalid_parameter_2;
        if (allocate) {
            const auto buffer = vm_.allocate(length + 2,false);
            if (!buffer) return no_memory;
            m.write(buffer,text.data(),length);
            m.write<char16_t>(buffer + length,0);
            put(dest,std::uint16_t(length),std::uint16_t(std::min<std::size_t>(length + 2,0xffff)),buffer);
            return success;
        }
        const auto s = get(dest);
        if (length > s.maximum) {
            const auto fit = s.maximum & ~1u;
            if (fit) m.write(s.buffer,text.data(),fit);
            m.write<std::uint16_t>(dest,std::uint16_t(fit));
            return buffer_overflow;
        }
        if (length) m.write(s.buffer,text.data(),length);
        if (length + 2 <= s.maximum) m.write<char16_t>(s.buffer + length,0);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return success;
    };
    auto store_bytes = [&](Va dest, std::string_view text, bool allocate) -> Dword {
        const auto length = text.size();
        if (length > 0xfffe) return invalid_parameter_2;
        if (allocate) {
            const auto buffer = vm_.allocate(length + 1,false);
            if (!buffer) return no_memory;
            if (length) m.write(buffer,text.data(),length);
            m.write<char>(buffer + length,0);
            put(dest,std::uint16_t(length),std::uint16_t(length + 1),buffer);
            return success;
        }
        const auto s = get(dest);
        if (length >= s.maximum) {
            // The truncated result still ends in a null when there is room.
            const auto fit = s.maximum ? s.maximum - 1 : 0;
            if (fit) m.write(s.buffer,text.data(),fit);
            if (s.maximum) m.write<char>(s.buffer + fit,0);
            m.write<std::uint16_t>(dest,std::uint16_t(fit));
            return buffer_overflow;
        }
        if (length) m.write(s.buffer,text.data(),length);
        m.write<char>(s.buffer + length,0);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return success;
    };

    if (name == "RtlInitUnicodeString" || name == "RtlInitUnicodeStringEx") {
        const auto dest = c.arg(0), source = c.arg(1);
        std::size_t length = source ? 2*terminated_length<char16_t>(m,source) : 0;
        if (name.ends_with("Ex") && length > 0xfffc) return name_too_long;
        length = std::min<std::size_t>(length,0xfffc);
        put(dest,std::uint16_t(length),std::uint16_t(source ? length + 2 : 0),source);
        return name.ends_with("Ex") ? Va{success} : 0;
    }
    if (name == "RtlInitAnsiString" || name == "RtlInitAnsiStringEx" || name == "RtlInitString") {
        const auto dest = c.arg(0), source = c.arg(1);
        std::size_t length = source ? terminated_length<char>(m,source) : 0;
        if (name.ends_with("Ex") && length > 0xfffe) return name_too_long;
        length = std::min<std::size_t>(length,0xfffe);
        put(dest,std::uint16_t(length),std::uint16_t(source ? length + 1 : 0),source);
        return name.ends_with("Ex") ? Va{success} : 0;
    }
    if (name == "RtlCreateUnicodeString") {
        return store_wide(c.arg(0),c.wide(c.arg(1),0x8000),true) == success;
    }
    if (name == "RtlCreateUnicodeStringFromAsciiz") {
        return store_wide(c.arg(0),Text::decode_bytes(cp,c.narrow(c.arg(1),0x10000)),true) == success;
    }
    if (name == "RtlFreeUnicodeString" || name == "RtlFreeAnsiString" || name == "RtlFreeOemString") {
        free_buffer(c.arg(0));
        return 0;
    }
    if (name == "RtlCopyUnicodeString") {
        const auto dest = c.arg(0);
        if (!c.arg(1)) { m.write<std::uint16_t>(dest,0); return 0; }
        const auto d = get(dest);
        const auto text = wide(c.arg(1));
        const auto length = std::min<std::size_t>(2 * text.size(),d.maximum & ~1u);
        if (length) m.write(d.buffer,text.data(),length);
        if (length + 2 <= d.maximum) m.write<char16_t>(d.buffer + length,0);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return 0;
    }
    if (name == "RtlCopyString") {
        const auto dest = c.arg(0);
        if (!c.arg(1)) { m.write<std::uint16_t>(dest,0); return 0; }
        const auto d = get(dest);
        const auto text = bytes(c.arg(1));
        const auto length = std::min<std::size_t>(text.size(),d.maximum);
        if (length) m.write(d.buffer,text.data(),length);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return 0;
    }
    if (name == "RtlAppendUnicodeStringToString" || name == "RtlAppendUnicodeToString") {
        const auto dest = c.arg(0);
        if (!c.arg(1)) return success;
        const auto add = name == "RtlAppendUnicodeToString" ? c.wide(c.arg(1),0x8000) : wide(c.arg(1));
        if (add.empty()) return success;
        const auto d = get(dest);
        const auto length = std::size_t(d.length) + 2 * add.size();
        if (length > d.maximum) return buffer_too_small;
        if (!add.empty()) m.write(d.buffer + d.length,add.data(),2 * add.size());
        if (length + 2 <= d.maximum) m.write<char16_t>(d.buffer + length,0);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return success;
    }
    if (name == "RtlAppendStringToString" || name == "RtlAppendAsciizToString") {
        const auto dest = c.arg(0);
        if (!c.arg(1)) return success;
        const auto add = name == "RtlAppendAsciizToString" ? c.narrow(c.arg(1),0x10000) : bytes(c.arg(1));
        if (add.empty()) return success;
        const auto d = get(dest);
        const auto length = std::size_t(d.length) + add.size();
        if (length > d.maximum) return buffer_too_small;
        if (!add.empty()) m.write(d.buffer + d.length,add.data(),add.size());
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return success;
    }
    if (name == "RtlCompareUnicodeString" || name == "RtlEqualUnicodeString" || name == "RtlPrefixUnicodeString") {
        const auto a = wide(c.arg(0)), b = wide(c.arg(1));
        const bool fold = c.arg(2) & 0xff;
        if (name == "RtlPrefixUnicodeString")
            return a.size() <= b.size() && !compare(a,std::u16string_view(b).substr(0,a.size()),fold);
        const auto order = compare(a,b,fold);
        if (name == "RtlEqualUnicodeString") return a.size() == b.size() && !order;
        return static_cast<std::uint32_t>(order);
    }
    if (name == "RtlCompareUnicodeStrings") {
        std::u16string a(c.arg(1),u'\0'), b(c.arg(3),u'\0');
        if (!a.empty()) m.read(c.arg(0),a.data(),2 * a.size());
        if (!b.empty()) m.read(c.arg(2),b.data(),2 * b.size());
        return static_cast<std::uint32_t>(compare(a,b,c.arg(4) & 0xff));
    }
    if (name == "RtlCompareString" || name == "RtlEqualString" || name == "RtlPrefixString") {
        const auto a = bytes(c.arg(0)), b = bytes(c.arg(1));
        const bool fold = c.arg(2) & 0xff;
        if (name == "RtlPrefixString")
            return a.size() <= b.size() && !compare_bytes(a,std::string_view(b).substr(0,a.size()),fold);
        const auto order = compare_bytes(a,b,fold);
        if (name == "RtlEqualString") return a.size() == b.size() && !order;
        return static_cast<std::uint32_t>(order);
    }
    if (name == "RtlUpcaseUnicodeChar") return upcase(char16_t(c.arg(0)));
    if (name == "RtlDowncaseUnicodeChar") return downcase(char16_t(c.arg(0)));
    if (name == "RtlUpperChar") {
        const auto ch = static_cast<unsigned char>(c.arg(0));
        return ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
    }
    if (name == "RtlUpcaseUnicodeString" || name == "RtlDowncaseUnicodeString") {
        auto text = wide(c.arg(1));
        for (auto& ch : text) ch = name.starts_with("RtlUp") ? upcase(ch) : downcase(ch);
        return store_wide(c.arg(0),text,c.arg(2) & 0xff);
    }
    if (name == "RtlUpperString") {
        auto text = bytes(c.arg(1));
        for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 32;
        const auto d = get(c.arg(0));
        const auto length = std::min<std::size_t>(text.size(),d.maximum);
        if (length) m.write(d.buffer,text.data(),length);
        m.write<std::uint16_t>(c.arg(0),std::uint16_t(length));
        return 0;
    }
    if (name == "RtlAnsiStringToUnicodeString" || name == "RtlOemStringToUnicodeString") {
        return store_wide(c.arg(0),Text::decode_bytes(cp,bytes(c.arg(1))),c.arg(2) & 0xff);
    }
    if (name == "RtlUnicodeStringToAnsiString" || name == "RtlUnicodeStringToOemString" ||
        name == "RtlUpcaseUnicodeStringToAnsiString" || name == "RtlUpcaseUnicodeStringToOemString") {
        auto text = wide(c.arg(1));
        if (name.starts_with("RtlUpcase")) for (auto& ch : text) ch = upcase(ch);
        return store_bytes(c.arg(0),Text::encode_bytes(cp,text),c.arg(2) & 0xff);
    }
    // (destination, destination bytes, result bytes*, source, source bytes)
    if (name == "RtlMultiByteToUnicodeN" || name == "RtlOemToUnicodeN" || name == "RtlUTF8ToUnicodeN")
        return convert_n<char,char16_t>(c,m,false,name == "RtlUTF8ToUnicodeN");
    if (name == "RtlUnicodeToMultiByteN" || name == "RtlUnicodeToOemN" || name == "RtlUnicodeToUTF8N" ||
        name == "RtlUpcaseUnicodeToMultiByteN" || name == "RtlUpcaseUnicodeToOemN")
        return convert_n<char16_t,char>(c,m,false,name == "RtlUnicodeToUTF8N",name.starts_with("RtlUpcase"));
    if (name == "RtlMultiByteToUnicodeSize") return convert_n<char,char16_t>(c,m,true,false);
    if (name == "RtlUnicodeToMultiByteSize") return convert_n<char16_t,char>(c,m,true,false);
    // Sizes include the terminating null.
    if (name.ends_with("StringToUnicodeSize")) return 2 * Text::decode_bytes(cp,bytes(c.arg(0))).size() + 2;
    if (name.ends_with("StringToAnsiSize") || name.ends_with("StringToOemSize"))
        return Text::encode_bytes(cp,wide(c.arg(0))).size() + 1;
    if (name == "RtlAnsiCharToUnicodeChar") {
        // Consumes one (possibly multi-byte) character and advances the pointer.
        const auto cursor = c.arg(0);
        const auto at = m.read<Va>(cursor);
        std::string units;
        for (unsigned i = 0; i < 4; ++i) {
            units.push_back(m.read<char>(at + i));
            const auto text = Text::decode_bytes(cp,units);
            if (text.size() == 1 && text[0] != u'\ufffd') {
                m.write<Va>(cursor,at + units.size());
                return text[0];
            }
        }
        m.write<Va>(cursor,at + 1);
        return u'?';
    }
    if (name == "RtlCharToInteger") {
        const auto text = Text::decode_bytes(cp,c.narrow(c.arg(0),0x10000));
        Dword value = 0;
        const auto status = parse_integer(text,Dword(c.arg(1)),value);
        if (status) return status;
        if (!c.arg(2)) return 0xc0000005; // STATUS_ACCESS_VIOLATION
        m.write<Dword>(c.arg(2),value);
        return status;
    }
    if (name == "RtlUnicodeStringToInteger") {
        Dword value = 0;
        const auto status = parse_integer(wide(c.arg(0)),Dword(c.arg(1)),value);
        if (status) return status;
        if (!c.arg(2)) return 0xc0000005; // STATUS_ACCESS_VIOLATION
        m.write<Dword>(c.arg(2),value);
        return status;
    }
    if (name == "RtlIntegerToChar") {
        // (value, base, length, string): length bounds the output; the null
        // is written only when it fits.
        auto base = Dword(c.arg(1));
        if (!base) base = 10;
        if (base != 2 && base != 8 && base != 10 && base != 16) return invalid_parameter;
        const auto text = format_integer(Dword(c.arg(0)),base);
        const auto length = static_cast<std::int32_t>(c.arg(2));
        if (length < 0 || std::size_t(length) < text.size()) return buffer_overflow;
        if (!c.arg(3)) return 0xc0000005; // STATUS_ACCESS_VIOLATION
        m.write(c.arg(3),text.data(),text.size());
        if (text.size() < std::size_t(length)) m.write<char>(c.arg(3) + text.size(),0);
        return success;
    }
    if (name == "RtlIntegerToUnicodeString" || name == "RtlInt64ToUnicodeString") {
        const bool wide64 = name == "RtlInt64ToUnicodeString";
        auto base = Dword(c.arg(1));
        if (!base) base = 10;
        if (base != 2 && base != 8 && base != 10 && base != 16) return invalid_parameter;
        const auto value = wide64 ? c.arg(0) : Va(Dword(c.arg(0)));
        const auto text = format_integer(value,base);
        const auto dest = c.arg(2);
        const auto d = get(dest);
        const auto length = 2 * text.size();
        if (length >= d.maximum) return buffer_overflow;
        for (std::size_t i = 0; i < text.size(); ++i) m.write<char16_t>(d.buffer + 2*i,char16_t(text[i]));
        m.write<char16_t>(d.buffer + length,0);
        m.write<std::uint16_t>(dest,std::uint16_t(length));
        return success;
    }
    if (name == "RtlHashUnicodeString") {
        // (string, case insensitive, algorithm, hash*). Algorithms 0
        // (default) and 1 are HASH_STRING_ALGORITHM_X65599.
        if (!c.arg(0) || !c.arg(3)) return invalid_parameter;
        const auto algorithm = Dword(c.arg(2));
        if (algorithm > 1) return invalid_parameter;
        Dword hash = 0;
        for (auto ch : wide(c.arg(0))) hash = hash * 65599 + (c.arg(1) & 0xff ? upcase(ch) : ch);
        m.write<Dword>(c.arg(3),hash);
        return success;
    }
    if (name == "RtlDuplicateUnicodeString") {
        // (flags, source, destination). Flag 1 null-terminates the copy and
        // flag 2 allocates an empty string for an empty source.
        const auto flags = Dword(c.arg(0));
        const auto source = c.arg(1), dest = c.arg(2);
        if (flags > 3 || flags == 2 || !dest) return invalid_parameter; // ALLOCATE_NULL_STRING needs NULLTERMINATE
        if (source) {
            const auto s = get(source);
            if ((s.length & 1) || (s.maximum & 1) || s.length > s.maximum || (s.length && !s.buffer) ||
                (s.maximum && !s.buffer)) return invalid_parameter;
        }
        const auto text = source ? wide(source) : std::u16string{};
        if (text.empty() && !(flags & 2)) { put(dest,0,0,0); return success; }
        const auto length = 2 * text.size();
        const auto terminator = (flags & 1) ? 2 : 0;
        if (length + terminator > 0xfffe) return invalid_parameter;
        const auto buffer = vm_.allocate(length + terminator ? length + terminator : 2,false);
        if (!buffer) return no_memory;
        if (length) m.write(buffer,text.data(),length);
        if (terminator) m.write<char16_t>(buffer + length,0);
        put(dest,std::uint16_t(length),std::uint16_t(length + terminator),buffer);
        return success;
    }
    if (name == "RtlFindCharInUnicodeString") {
        // (flags, search, character set, prefix length*). Flag 1 searches
        // from the end, 2 matches characters outside the set, 4 ignores case.
        const auto flags = Dword(c.arg(0));
        if (flags > 7 || !c.arg(1) || !c.arg(2) || !c.arg(3)) return invalid_parameter;
        const auto text = wide(c.arg(1));
        auto set = wide(c.arg(2));
        const bool backward = flags & 1, complement = flags & 2, fold = flags & 4;
        if (fold) for (auto& ch : set) ch = upcase(ch);
        auto matches = [&](char16_t ch) {
            if (fold) ch = upcase(ch);
            return (set.find(ch) != set.npos) != complement;
        };
        m.write<std::uint16_t>(c.arg(3),0);
        if (!backward) {
            for (std::size_t i = 0; i < text.size(); ++i)
                if (matches(text[i])) { m.write<std::uint16_t>(c.arg(3),std::uint16_t(2*(i+1))); return success; }
        } else {
            for (std::size_t i = text.size(); i-- > 0;)
                if (matches(text[i])) { m.write<std::uint16_t>(c.arg(3),std::uint16_t(2*i)); return success; }
        }
        return not_found;
    }
    if (name.starts_with('_') && name.find("to") != name.npos) {
        // _itoa(value, buffer, radix) and relatives. Only radix 10 shows a
        // sign; other radixes format the value as unsigned of its width.
        const bool wide_out = name.back() == 'w';
        const bool is64 = name.find("64") != name.npos;
        const bool is_unsigned = name.starts_with("_ul") || name.starts_with("_ui");
        const auto radix = static_cast<std::int32_t>(c.arg(2));
        const auto buffer = c.arg(1);
        if (radix < 2 || radix > 36) return buffer;
        std::uint64_t value = c.arg(0);
        bool negative = false;
        if (!is64) value &= 0xffffffff;
        if (!is_unsigned && radix == 10) {
            const auto signed_value = is64 ? std::int64_t(value) : std::int64_t(std::int32_t(value));
            if (signed_value < 0) { negative = true; value = std::uint64_t(0) - std::uint64_t(signed_value); }
        }
        auto text = format_integer(value,Dword(radix),true);
        if (negative) text.insert(text.begin(),'-');
        if (wide_out) {
            for (std::size_t i = 0; i < text.size(); ++i) m.write<char16_t>(buffer + 2*i,char16_t(text[i]));
            m.write<char16_t>(buffer + 2*text.size(),0);
        } else m.write(buffer,text.c_str(),text.size() + 1);
        return buffer;
    }
    // NTDLL's narrow case mapping is ASCII only and maps the low byte of its
    // argument. towlower maps within Latin-1, towupper like RtlUpcaseUnicodeChar.
    if (name == "toupper" || name == "tolower") {
        const auto ch = static_cast<unsigned char>(c.arg(0));
        if (name == "toupper" && ch >= 'a' && ch <= 'z') return ch - 32;
        if (name == "tolower" && ch >= 'A' && ch <= 'Z') return ch + 32;
        return static_cast<Va>(static_cast<std::int64_t>(static_cast<std::int8_t>(ch))) & 0xffffffff;
    }
    if (name == "towupper" || name == "towlower") {
        const auto ch = static_cast<char16_t>(c.arg(0));
        if (name == "towupper") return upcase(ch);
        const auto mapped = ch < 0x100 ? downcase(ch) : ch;
        return mapped < 0x100 ? mapped : ch;
    }
    if (name == "iswctype") return character_type(char16_t(c.arg(0)),true) & Dword(std::uint16_t(c.arg(1)));
    if (name == "iswalpha") return character_type(char16_t(c.arg(0)),true) & (c1_alpha | c1_upper | c1_lower);
    if (name.starts_with("isw")) return character_type(char16_t(c.arg(0)),true) & type_mask(name.substr(3));
    if (name.starts_with("is")) return character_type(Dword(c.arg(0)),false) & type_mask(name.substr(2));
    if (name == "RtlIsTextUnicode") {
        // (buffer, byte length, tests in/out): IS_TEXT_UNICODE_* heuristics.
        constexpr Dword ascii16 = 0x1, statistics = 0x2, controls = 0x4, signature = 0x8,
            reverse_ascii16 = 0x10, reverse_statistics = 0x20, reverse_controls = 0x40,
            reverse_signature = 0x80, illegal = 0x100, odd = 0x200, null_bytes = 0x1000,
            not_unicode = 0x0f00, not_ascii = 0xf000;
        const auto address = c.arg(0), tests = c.arg(2);
        const auto length = static_cast<std::int32_t>(c.arg(1));
        if (!address || length < 2) { if (tests) m.write<Dword>(tests,0); return 0; }
        const Dword wanted = tests ? m.read<Dword>(tests) : 0xffffffff;
        std::u16string text(std::size_t(length) / 2,u'\0');
        m.read(address,text.data(),2 * text.size());
        Dword found = 0;
        if (length & 1) found |= odd;
        if (text[0] == 0xfeff) found |= signature;
        if (text[0] == 0xfffe) found |= reverse_signature;
        bool narrow = true, swapped = true;
        unsigned high = 0, low = 0;
        for (auto ch : text) {
            if (ch > 0xff) narrow = false;
            if (ch & 0xff) swapped = false;
            if (ch == u'\r' || ch == u'\n' || ch == u'\t' || ch == u' ' || ch == 0x3000) found |= controls;
            if (ch == 0x0d00 || ch == 0x0a00 || ch == 0x0900 || ch == 0x2000) found |= reverse_controls;
            if (ch == 0xffff || (ch == 0xfffe && &ch != &text[0]) || ch == 0x0a0d || ch == 0x0d0a) found |= illegal;
            if (!(ch & 0xff) || !(ch >> 8)) found |= null_bytes;
            high += (ch >> 8) == 0;
            low += (ch & 0xff) == 0;
        }
        if (narrow) found |= ascii16;
        if (swapped) found |= reverse_ascii16;
        // Most characters of Unicode text have one zero byte on the same side.
        if (high * 2 > text.size()) found |= statistics;
        if (low * 2 > text.size()) found |= reverse_statistics;
        const auto result = found & wanted;
        if (tests) m.write<Dword>(tests,result);
        if (result & not_unicode) return 0;
        if (result & (signature | ascii16 | statistics | controls)) return 1;
        (void)not_ascii;
        return 0;
    }
    if (name == "RtlValidateUnicodeString") {
        // (flags, string): flags must be 0; a null string is valid.
        if (c.arg(0)) return invalid_parameter;
        if (!c.arg(1)) return success;
        const auto s = get(c.arg(1));
        if ((s.length & 1) || (s.maximum & 1) || s.length > s.maximum || (s.maximum && !s.buffer))
            return invalid_parameter;
        return success;
    }
    if (name == "RtlStringFromGUID") {
        // "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" in upper case, allocated.
        std::array<std::uint8_t,16> g;
        m.read(c.arg(0),g.data(),g.size());
        char text[39];
        const auto d1 = std::uint32_t(g[0]) | std::uint32_t(g[1])<<8 | std::uint32_t(g[2])<<16 | std::uint32_t(g[3])<<24;
        std::snprintf(text,sizeof(text),"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",d1,
                      unsigned(g[4] | g[5]<<8),unsigned(g[6] | g[7]<<8),g[8],g[9],g[10],g[11],g[12],g[13],g[14],g[15]);
        const std::u16string wide_text(text,text + 38);
        return store_wide(c.arg(1),wide_text,true);
    }
    if (name == "RtlGUIDFromString") {
        const auto text = wide(c.arg(0));
        if (text.size() != 38 || text[0] != u'{' || text[37] != u'}') return invalid_parameter;
        std::array<std::uint8_t,16> g{};
        // Hex digit groups as (position, byte count, little endian).
        struct Field { unsigned at, count; bool swap; unsigned out; };
        constexpr Field fields[]{{1,4,true,0},{10,2,true,4},{15,2,true,6},{20,1,false,8},{22,1,false,9},
                                 {25,1,false,10},{27,1,false,11},{29,1,false,12},{31,1,false,13},
                                 {33,1,false,14},{35,1,false,15}};
        for (unsigned dash : {9u,14u,19u,24u}) if (text[dash] != u'-') return invalid_parameter;
        auto hex = [](char16_t ch) -> int {
            if (ch >= u'0' && ch <= u'9') return ch - u'0';
            if (ch >= u'a' && ch <= u'f') return ch - u'a' + 10;
            if (ch >= u'A' && ch <= u'F') return ch - u'A' + 10;
            return -1;
        };
        for (const auto& f : fields) {
            for (unsigned i = 0; i < f.count; ++i) {
                const int hi = hex(text[f.at + 2*i]), lo = hex(text[f.at + 2*i + 1]);
                if (hi < 0 || lo < 0) return invalid_parameter;
                const auto index = f.swap ? f.out + f.count - 1 - i : f.out + i;
                g[index] = std::uint8_t(hi << 4 | lo);
            }
        }
        m.write(c.arg(1),g.data(),g.size());
        return success;
    }
    if (name == "RtlComputeCrc32") {
        // (initial, data, length): the reflected IEEE 802.3 CRC-32.
        Dword crc = ~Dword(c.arg(0));
        std::vector<std::uint8_t> data(c.arg(2) & 0xffffffff);
        if (!data.empty()) m.read(c.arg(1),data.data(),data.size());
        for (auto byte : data) {
            crc ^= byte;
            for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
        return ~crc;
    }
    if (name == "RtlCompareMemory") {
        // Number of leading bytes that match.
        const auto a = c.arg(0), b = c.arg(1), length = c.arg(2);
        std::array<std::uint8_t,256> x, y;
        for (Va done = 0; done < length;) {
            const auto chunk = std::min<Va>(length - done,x.size());
            m.read(a + done,x.data(),chunk);
            m.read(b + done,y.data(),chunk);
            for (Va i = 0; i < chunk; ++i) if (x[i] != y[i]) return done + i;
            done += chunk;
        }
        return length;
    }
    if (name == "RtlCompareMemoryUlong") {
        // Bytes from the start, in whole ULONGs, that equal the pattern.
        const auto address = c.arg(0), length = c.arg(1) & ~Va{3};
        const auto pattern = Dword(c.arg(2));
        for (Va i = 0; i < length; i += 4) if (m.read<Dword>(address + i) != pattern) return i;
        return length;
    }
    return std::nullopt;
}

} // namespace transmute::win64
