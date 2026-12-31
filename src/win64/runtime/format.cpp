#include "win64/runtime/format.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace transmute::win64 {
namespace {

constexpr int max_width = 4096;
constexpr std::size_t max_output = 1u << 20;

// The common UCRT entry points receive one 64-bit option word, then
// their normal arguments, a guest locale and a pointer to the va_list.
constexpr Va legacy_termination = 1, standard_snprintf = 2, legacy_wide = 4;
constexpr Va legacy_spelling = 8, three_digit_exponent = 16, standard_rounding = 32;

Va common_options(Call& c, unsigned locale, bool counted) {
    const auto flags = c.arg(0);
    constexpr Va termination = legacy_termination | standard_snprintf;
    constexpr Va supported = legacy_wide | legacy_spelling | three_digit_exponent | standard_rounding;
    // Every supported locale formats numbers like the C locale, so an
    // explicit locale object changes nothing.
    static_cast<void>(locale);
    if ((flags & ~(supported | (counted ? termination : 0))) ||
        (flags & termination) == termination)
        throw FileError(87, "unsupported UCRT printf options or locale");
    return flags;
}

struct RenderOptions {
    bool user{}, indirect{}, positional{};
    std::optional<Va> common{};
    bool legacy{}; // the numbers of msvcrt.dll and msvcr120.dll
    bool loose{};  // and the grammar of msvcrt.dll
    std::size_t longest{}; // of the wsprintf family, when it is not its usual one
};

// msvcrt.dll spells a value that is not finite like a number with the digits
// 1#INF, 1#IND or 1#QNAN, and rounds and pads those digits as usual.
std::string legacy_non_finite(double number, char type, int precision, bool alternate, bool long_exponent) {
    const bool negative = std::signbit(number);
    const auto quiet = std::bit_cast<Va>(number) & (Va{1} << 51);
    std::string digits = std::isinf(number) ? "#INF" : !quiet ? "#SNAN" : negative ? "#IND" : "#QNAN";
    const bool general = type == 'g' || type == 'G';
    const bool hex = type == 'a' || type == 'A';
    if (precision < 0) precision = hex ? 13 : 6;
    const auto places = std::size_t(general ? std::max(precision,1)-1 : precision);
    const bool up = places && places < digits.size() && digits[places] >= '5';
    if (!general || alternate || places < digits.size()) digits.resize(places,'0');
    if (up) ++digits.back();
    std::string text = negative ? "-1" : "1";
    if (!digits.empty() || alternate) text += '.' + digits;
    if (hex) { text.insert(negative,type == 'a' ? "0x" : "0X"); text += type == 'a' ? "p+0" : "P+0"; }
    if (type == 'e' || type == 'E') { text += type; text += long_exponent ? "+000" : "+00"; }
    return text;
}

int bounded(std::int64_t n) {
    if (n > max_width || n < -max_width) throw std::length_error("excessive guest printf width");
    return static_cast<int>(n);
}

template<class Char>
std::basic_string<Char> guest_string(Call& c, Va value, Va limit = 32768, bool bounded = false) {
    const auto n = GuestReader(c.memory).length<Char>(value,limit);
    if (n == limit && !bounded) throw std::runtime_error("unterminated guest string");
    std::basic_string<Char> result(n,Char{});
    if (n) c.memory.read(value,result.data(),n*sizeof(Char));
    return result;
}

std::string read_text(Call& c, Va value, int precision) {
    if (!value) return std::string("(null)").substr(0, precision);
    // Inserted strings are as long as the formatted output allows.
    constexpr std::size_t longest = std::size_t{1} << 20;
    if (precision < 0) return utf8(guest_string<char16_t>(c,value,longest));
    // Precision bounds the read, too. The guest need not supply a terminator.
    std::string text;
    GuestReader reader(c.memory);
    for (Va i = 0; text.size() < static_cast<unsigned>(precision); ++i) {
        const auto ch = reader.read<char16_t>(value + 2*i);
        if (!ch) break;
        if (ch < 0x80) { text += static_cast<char>(ch); continue; }
        const bool pair = ch >= 0xd800 && ch <= 0xdbff;
        const char16_t cp[]{ch,pair ? reader.read<char16_t>(value + 2*++i) : char16_t{}};
        auto bytes = utf8({cp,pair ? 2u : 1u});
        if (text.size() + bytes.size() > static_cast<unsigned>(precision)) break;
        text += bytes;
    }
    return text;
}

std::u16string read_wide(Call& c, Va value, bool wide, int precision) {
    if (!value) return std::u16string(u"(null)").substr(0, precision);
    constexpr std::size_t longest = std::size_t{1} << 20;
    if (precision < 0) return wide ? guest_string<char16_t>(c,value,longest) : utf16(guest_string<char>(c,value,longest));
    if (wide) return guest_string<char16_t>(c,value,precision,true);
    std::u16string result;
    const auto limit = static_cast<std::size_t>(precision);
    GuestReader reader(c.memory);
    while (result.size() < limit) {
        // The virtual ANSI code page is UTF-8. Decode at most one scalar
        // ahead so precision also bounds the source memory access.
        const auto byte = reader.read<std::uint8_t>(value);
        if (!byte) break;
        if (byte < 0x80) { result += byte; ++value; continue; }
        const auto n = byte < 0xe0 ? 2u : byte < 0xf0 ? 3u : 4u;
        char sequence[4];
        c.memory.read(value, sequence, n);
        auto decoded = utf16(std::string_view(sequence, n));
        if (result.size() + decoded.size() > limit) break;
        result += decoded;
        value += n;
    }
    return result;
}

// Before the standard-rounding option, UCRT rounded exact halves away
// from zero. Detect the ties which a nearest-even conversion rounded down
// in magnitude, without perturbing the input by an ulp (which can change
// many digits at high precision).
bool legacy_increment(double number, char type, int precision) {
    if (!number) return false;
    const auto bits = std::bit_cast<Va>(number);
    const int exponent = static_cast<int>((bits >> 52) & 2047);
    const int power = (exponent ? exponent : 1) - 1023;
    auto digits = (bits & ((Va{1} << 52)-1)) | (Va(exponent != 0) << 52);
    const auto zeros = std::countr_zero(digits);
    digits >>= zeros;
    // abs(number) == digits * 2^shift, with digits odd. A tie must
    // leave exactly one fractional bit after scaling. The low two bits
    // distinguish an even lower neighbor from an odd one.
    const int shift = power - 52 + zeros;
    if ((digits & 3) != 1) return false;
    if (type == 'a' || type == 'A') return shift + 4*precision - power == -1;
    int places = precision;
    if (type != 'f' && type != 'F') {
        char probe[40];
        if (std::snprintf(probe, sizeof(probe), "%.17e", number) < 0)
            throw FileError(87, "invalid guest exponent");
        const auto e = std::strchr(probe, 'e');
        if (!e) throw FileError(87, "missing guest exponent");
        if (type == 'g' || type == 'G') places = std::max(precision, 1)-1;
        places -= std::atoi(e+1);
    }
    if (shift + places != -1) return false;
    // Powers of five preserve the low two bits. For rounding to tens,
    // hundreds, etc., division by that power must also be exact.
    for (; places < 0; ++places) {
        if (digits % 5) return false;
        digits /= 5;
    }
    return true;
}

std::string decimal(double number, char type, int precision, bool alternate, std::optional<Va> common, bool legacy) {
    if (legacy) {
        if (!std::isfinite(number)) return legacy_non_finite(number, type, precision, alternate, true);
        common = three_digit_exponent; // and exact halves away from zero
        if (type == 'f' || type == 'e' || type == 'E') {
            // msvcrt.dll computes 17 significant digits. Zeros follow them.
            char probe[40];
            std::snprintf(probe, sizeof(probe), "%.16e", number);
            const int exponent = number ? std::atoi(std::strchr(probe, 'e')+1) : 0;
            const int wanted = precision < 0 ? 6 : precision, most = type == 'f' ? 16-exponent : 16;
            if (wanted > most && most > 0 && number) {
                auto text = decimal(std::strtod(probe, nullptr), type, most, true, common, false);
                const auto e = text.find_first_of("eE");
                text.insert(e == text.npos ? text.size() : e, wanted-most, '0');
                return text;
            }
        } else if (precision > 17 && (type == 'g' || type == 'G') && !alternate) precision = 17;
    }
    if (common && (*common & legacy_spelling) && !std::isfinite(number))
        return legacy_non_finite(number, type, precision, alternate, *common & three_digit_exponent);
    if (common && !std::isfinite(number)) {
        const auto bits = std::bit_cast<Va>(number);
        std::string text = std::isinf(number) ? "inf" :
            bits == 0xfff8000000000000ull ? "nan(ind)" :
            (bits & (Va{1} << 51)) ? "nan" : "nan(snan)";
        if (type >= 'A' && type <= 'Z')
            for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 'a'-'A';
        if (bits >> 63) text.insert(0, 1, '-');
        return text;
    }
    const bool hex = type == 'a' || type == 'A';
    const bool general = type == 'g' || type == 'G';
    if (common && hex && precision < 0) precision = 13;
    const int p = precision < 0 ? 6 : precision;
    const bool increment = common && !(*common & standard_rounding) && legacy_increment(number, type, p);
    // Retain trailing zeroes until the final significant digit is updated.
    const bool restore_point = increment && general && !alternate;
    alternate |= restore_point;
    // Every format supplied to the host is a literal. The guest controls
    // neither native va_list argument types nor destination addresses.
    char buffer[max_width + 352];
    int n = 0;
    switch (type) {
    case 'f': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*f" : "%.*f", p, number); break;
    case 'F': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*F" : "%.*F", p, number); break;
    case 'e': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*e" : "%.*e", p, number); break;
    case 'E': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*E" : "%.*E", p, number); break;
    case 'g': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*g" : "%.*g", p, number); break;
    case 'G': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*G" : "%.*G", p, number); break;
    case 'a': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*a" : "%.*a", precision, number); break;
    case 'A': n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*A" : "%.*A", precision, number); break;
    default: throw std::runtime_error("unsupported guest printf format");
    }
    if (n < 0 || static_cast<unsigned>(n) >= sizeof(buffer)) throw std::runtime_error("guest decimal overflow");
    std::string field(buffer, n);
    if (hex && std::fpclassify(number) == FP_SUBNORMAL) {
        // The CRT keeps the exponent of the smallest normal number and a leading 0.
        const auto shifted = std::copysign(1+std::ldexp(std::fabs(number),1022),number);
        n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*a" : "%.*a", precision, shifted);
        field.assign(buffer, n);
        const auto lead = field.find('x')+1, exponent = field.find('p');
        field[lead] = field.substr(exponent) == "p+0" && field[lead] == '1' ? '0' : '1';
        field.replace(exponent, field.npos, "p-1022");
        if (type == 'A') for (auto& ch : field) if (ch >= 'a' && ch <= 'z') ch -= 'a'-'A';
    }
    if (increment) {
        const auto end = field.find_first_of(hex ? "pP" : "eE");
        auto last = (end == field.npos ? field.size() : end)-1;
        if (field.at(last) == '.') {
            if (restore_point) field.erase(last, 1);
            --last;
        }
        // A downward tie always ends in an even digit, so no carry.
        ++field.at(last);
    }
    if (common && (*common & three_digit_exponent) && !hex) {
        const auto e = field.find_first_of("eE");
        if (e != field.npos && field.size()-e == 4) field.insert(e+2, 1, '0');
    }
    return field;
}

// On Win64 each variadic parameter occupies one eight-byte slot. Direct
// calls have the first few slots in registers, while a va_list points at
// the contiguous guest spill area. No host va_list is reconstructed.
enum class Kind : unsigned char { unused, word, quad, fp, narrow, wide, pointer };
class Arguments {
    Call& call;
    unsigned first, sequential{}, highest{};
    bool indirect, positional;
    Va base;
    std::array<Kind, 100> used{};
public:
    Arguments(Call& c, unsigned arg, bool list, bool numbered)
        : call(c), first(arg), indirect(list), positional(numbered), base(list ? c.arg(arg) : 0) {}

    template<class Char>
    unsigned position(const std::basic_string<Char>& text, std::size_t& i) const {
        if (!positional) return 0;
        auto j = i;
        unsigned value = 0;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
            if (value <= used.size()) value = value * 10 + text[j] - '0';
            ++j;
        }
        if (j == i || j == text.size() || text[j] != '$') return 0;
        if (!value || value > used.size()) throw FileError(87, "invalid printf position");
        i = j+1;
        return value;
    }

    Va get(unsigned position, Kind kind) {
        unsigned index;
        if (position) {
            if (sequential) throw FileError(87, "mixed printf argument ordering");
            index = position-1;
            if (used[index] != Kind::unused && used[index] != kind)
                throw FileError(87, "inconsistent printf argument type");
            used[index] = kind;
            highest = std::max(highest, position);
        } else {
            if (highest) throw FileError(87, "mixed printf argument ordering");
            index = sequential++;
        }
        if (!indirect) return call.arg(first+index);
        const auto offset = sizeof(Va)*static_cast<Va>(index);
        if (!base || base > UINT64_MAX - offset - (sizeof(Va)-1))
            throw FileError(998, "invalid guest va_list");
        return call.memory.read<Va>(base+offset);
    }

    void finish() const {
        for (unsigned i = 0; i < highest; ++i)
            if (used[i] == Kind::unused) throw FileError(87, "missing positional printf argument");
    }
};

template<class Char>
std::basic_string<Char> render(Call& c, const std::basic_string<Char>& text, unsigned arg,
                               RenderOptions options) {
    constexpr bool wide = sizeof(Char) == 2;
    constexpr std::size_t user_limit = 1024 / sizeof(Char) - 1;
    const bool user = options.user;
    const bool windows_wide = wide && (!options.common || (*options.common & legacy_wide));
    const auto limit = options.longest ? options.longest : user ? user_limit : max_output;
    Arguments arguments(c, arg, options.indirect, options.positional);
    std::basic_string<Char> result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (result.size() >= limit) throw std::length_error("excessive guest printf output");
        if (text[i] != '%') { result += text[i]; continue; }
        if (options.loose && i+1 == text.size()) break;
        if (text.at(++i) == '%') { result += '%'; continue; }
        const auto position = arguments.position(text, i);
        bool left = false, zero = false, plus = false, space = false, alternate = false;
        while (true) {
            const auto flag = text.at(i);
            if (flag == '0') zero = true;
            else if (flag == '-') left = true;
            else if (flag == '+') plus = true;
            else if (flag == ' ') space = true;
            else if (flag == '#') alternate = true;
            else break;
            ++i;
        }
        auto count = [&](bool precision = false) {
            if (text.at(i) == '*') {
                ++i;
                const auto n = static_cast<int>(arguments.get(arguments.position(text, i), Kind::word));
                return precision && n < 0 ? -1 : bounded(n);
            }
            int n = 0;
            while (text.at(i) >= '0' && text[i] <= '9') n = bounded(n*10 + text[i++] - '0');
            return n;
        };
        int width;
        if (text.at(i) == '*') {
            width = count();
            // msvcrt.dll appends digits after the star, and later libraries
            // replace the width with them.
            const int digits = text.at(i) >= '0' && text[i] <= '9' ? count() : -1;
            if (digits >= 0) width = options.loose ? bounded(width*10ll + digits) : digits;
        } else width = count();
        if (width < 0) { left = true; width = -width; }
        int precision = -1;
        if (text.at(i) == '.') { ++i; precision = count(true); }
        unsigned bits = 32; // LLP64: long stays 32 bits
        bool long_type = false, tchar = false;
        if (options.loose) {
            // Size prefixes repeat and combine. A character that is neither
            // a prefix nor a conversion prints itself.
            const auto integer = [&](std::size_t at) {
                return at < text.size() && static_cast<unsigned>(text[at]) < 128 &&
                       std::string_view("diouxX").find(static_cast<char>(text[at])) != std::string_view::npos;
            };
            const auto matches = [&](std::size_t at, std::string_view word) {
                for (std::size_t j = 0; j < word.size(); ++j)
                    if (at+j >= text.size() || text[at+j] != Char(word[j])) return false;
                return true;
            };
            for (;; ++i) {
                if (matches(i, "ll")) { ++i; bits = 64; long_type = true; }
                else if (matches(i, "l") || matches(i, "w")) long_type = true;
                else if (matches(i, "h")) { bits = 16; long_type = false; }
                else if (matches(i, "I64")) { i += 2; bits = 64; }
                else if (matches(i, "I32")) { i += 2; bits = 32; }
                else if ((matches(i, "I") || matches(i, "z") || matches(i, "t") || matches(i, "j")) && integer(i+1)) bits = 64;
                else if (matches(i, "Ts") || matches(i, "Tc")) tchar = true;
                else if (!matches(i, "L") && !matches(i, "F") && !matches(i, "N")) break;
            }
            if (i >= text.size()) break;
        } else if (!user && text.at(i) == 'T') {
            // UCRT's %Ts/%Tc: the string or character width of the
            // function itself (MFC's "%Ts%Ts.dll" in wide code).
            ++i;
            tchar = true;
        } else if (text.at(i) == 'w') {
            ++i;
            long_type = true;
        } else if (text.at(i) == 'l') {
            ++i;
            if (text.at(i) == 'l') { ++i; bits = 64; }
            else long_type = true;
        } else if (text[i] == 'h') {
            ++i;
            bits = 16;
            if (text.at(i) == 'h') { ++i; bits = 8; }
        } else if (!user && text[i] == 'L') {
            ++i; // Microsoft long double uses the same FP representation as double.
        } else if (text[i] == 'z' || text[i] == 't' || text[i] == 'j') {
            ++i;
            bits = 64;
        } else if (text[i] == 'I') {
            ++i;
            bits = 64;
            if (text.at(i) == '6' && text.at(i+1) == '4') i += 2;
            else if (text[i] == '3' && text.at(i+1) == '2') { i += 2; bits = 32; }
        }
        if (options.common && (*options.common & legacy_spelling))
            while (text.at(i) == 'F' || text[i] == 'N') ++i; // prefixes without effect
        const auto type = static_cast<char>(text.at(i));
        if (user && (static_cast<unsigned>(text[i]) > 127 ||
                     std::string_view("sScCdiuxXp").find(type) == std::string_view::npos)) {
            result += text[i];
            continue;
        }
        if (options.loose && (static_cast<unsigned>(text[i]) > 127 ||
                               std::string_view("sScCdiouxXpneEfgGaA").find(type) == std::string_view::npos)) {
            result += text[i];
            continue;
        }
        if (options.loose && type == 'n') {
            const auto target = arguments.get(position, Kind::pointer);
            if (bits == 16) c.memory.write(target, static_cast<std::uint16_t>(result.size()));
            else c.memory.write(target, static_cast<std::uint32_t>(result.size()));
            continue;
        }
        const bool string = type == 's' || type == 'S';
        // ISO wide formatting takes narrow %s/%c by default. Windows'
        // legacy profile reverses the defaults for %s/%S and %c/%C.
        const bool source_wide = tchar ? wide :
            long_type || (bits >= 32 && (windows_wide == (type == 's' || type == 'c')));
        Kind kind;
        if (static_cast<unsigned>(text[i]) > 127) throw FileError(87, "invalid printf conversion");
        if (string) kind = source_wide ? Kind::wide : Kind::narrow;
        else if (type == 'c' || type == 'C') kind = Kind::word;
        else if (type == 'p') kind = Kind::pointer;
        else if (std::string_view("diuxXo").find(type) != std::string_view::npos)
            kind = bits == 64 ? Kind::quad : Kind::word;
        else if (std::string_view("fFeEgGaA").find(type) != std::string_view::npos) kind = Kind::fp;
        else throw FileError(87, "unsupported printf conversion");
        const auto value = arguments.get(position, kind);
        std::string decimal_field, prefix;
        std::string_view field;
        char buffer[32];
        std::size_t precision_zeros = 0;
        std::basic_string<Char> characters;
        bool signed_type = false;
        if (string) {
            if constexpr (wide) characters = read_wide(c, value, source_wide, precision);
            else if (!source_wide && value) {
                const auto bound = precision < 0 ? max_output : static_cast<std::size_t>(precision);
                const auto n = GuestReader(c.memory).length<char>(value,bound);
                if (precision < 0 && n == bound) throw std::runtime_error("unterminated guest string");
                if (const auto* p = direct_span(c.memory,value,n,fast_read))
                    field = {reinterpret_cast<const char*>(p),n};
                else if (n) {
                    characters.resize(n);
                    c.memory.read(value,characters.data(),n);
                }
            } else characters = read_text(c,value,precision);
            zero = zero && options.loose;
        } else if (type == 'c' || type == 'C') {
            const auto ch = static_cast<char16_t>(value & (source_wide ? 0xffffu : 0xffu));
            if (ch || !user) {
                if constexpr (wide) characters += ch;
                else if (source_wide) characters = utf8(std::u16string(1, ch));
                else characters += static_cast<char>(ch);
            }
            zero = zero && options.loose;
        } else if (std::string_view("diuxXop").find(type) != std::string_view::npos) {
            if (user && precision == 0) precision = 1;
            if (type == 'p') { bits = 64; precision = 16; }
            const auto mask = UINT64_MAX >> (64 - bits);
            auto magnitude = value & mask;
            signed_type = type == 'd' || type == 'i';
            if (signed_type && magnitude >> (bits - 1)) {
                magnitude = (-magnitude) & mask;
                prefix = "-";
            }
            const int radix = type == 'o' ? 8 : type == 'x' || type == 'X' || type == 'p' ? 16 : 10;
            if (magnitude || precision != 0) {
                auto end = std::to_chars(buffer, buffer + sizeof(buffer), magnitude, radix).ptr;
                if (type == 'X' || type == 'p')
                    for (auto* p = buffer; p != end; ++p) if (*p >= 'a' && *p <= 'f') *p -= 'a'-'A';
                field = {buffer,static_cast<std::size_t>(end-buffer)};
            }
            if (precision >= 0) {
                zero = false;
                if (field.size() < static_cast<unsigned>(precision)) precision_zeros = precision-field.size();
            }
            if (alternate && radix == 16 && magnitude) prefix = type == 'x' ? "0x" : "0X";
            if (alternate && radix == 8 && !precision_zeros && (field.empty() || field.front() != '0')) prefix = "0";
        } else {
            const auto number = std::bit_cast<double>(value);
            decimal_field = decimal(number, type, precision, alternate, options.common, options.legacy);
            field = decimal_field;
            signed_type = true;
            if (field.starts_with('-')) { prefix = "-"; field.remove_prefix(1); }
            const bool digits = options.legacy || (options.common && (*options.common & legacy_spelling));
            if (!std::isfinite(number)) zero = zero && digits;
        }
        if (signed_type && prefix.empty()) prefix = plus ? "+" : space ? " " : "";
        if (kind == Kind::fp && (field.starts_with("0x") || field.starts_with("0X"))) {
            prefix += field.substr(0, 2);
            field.remove_prefix(2);
        }
        const auto chars = field.size() + prefix.size() + precision_zeros + characters.size();
        const auto pad = chars >= static_cast<unsigned>(width) ? 0 : width - chars;
        if (result.size() + chars + pad > limit) throw std::length_error("excessive guest printf output");
        if (!left && !zero) result.append(pad, ' ');
        result.append(prefix.begin(), prefix.end());
        if (!left && zero) result.append(pad, '0');
        if (precision_zeros) result.append(precision_zeros,'0');
        if (!field.empty()) result.append(field.begin(), field.end());
        result += characters;
        if (left) result.append(pad, ' ');
    }
    arguments.finish();
    return result;
}

template<class Char>
Va put_user(Call& c, const std::basic_string<Char>& format, bool indirect) {
    const auto result = render(c, format, 2, {.user=true, .indirect=indirect});
    // Check and store the complete destination in one Memory operation.
    c.memory.write(c.arg(0), result.c_str(), (result.size()+1) * sizeof(Char));
    return result.size();
}

enum class Policy { full, count, c99, legacy, secure, limit, positional, bounded };
struct Entry {
    std::string_view name;
    Policy policy;
    bool indirect{}, wide{};
};
constexpr Entry buffers[]{
    {"sprintf", Policy::full}, {"vsprintf", Policy::full, true},
    {"swprintf", Policy::full, false, true}, {"vswprintf", Policy::full, true, true},
    {"_scprintf", Policy::count}, {"_vscprintf", Policy::count, true},
    {"_scwprintf", Policy::count, false, true}, {"_vscwprintf", Policy::count, true, true},
    {"snprintf", Policy::c99}, {"vsnprintf", Policy::c99, true},
    {"_snprintf", Policy::legacy}, {"_vsnprintf", Policy::legacy, true},
    {"_snwprintf", Policy::legacy, false, true}, {"_vsnwprintf", Policy::legacy, true, true},
    {"sprintf_s", Policy::secure}, {"vsprintf_s", Policy::secure, true},
    {"swprintf_s", Policy::secure, false, true}, {"vswprintf_s", Policy::secure, true, true},
    {"_snprintf_s", Policy::limit}, {"_vsnprintf_s", Policy::limit, true},
    {"_snwprintf_s", Policy::limit, false, true}, {"_vsnwprintf_s", Policy::limit, true, true},
    {"_sprintf_p", Policy::positional}, {"_vsprintf_p", Policy::positional, true},
    {"_swprintf_p", Policy::positional, false, true}, {"_vswprintf_p", Policy::positional, true, true},
    {"__stdio_common_vsprintf", Policy::bounded, true},
    {"__stdio_common_vswprintf", Policy::bounded, true, true},
    {"__stdio_common_vsprintf_s", Policy::secure, true},
    {"__stdio_common_vswprintf_s", Policy::secure, true, true},
    {"__stdio_common_vsnprintf_s", Policy::limit, true},
    {"__stdio_common_vsnwprintf_s", Policy::limit, true, true},
    {"__stdio_common_vsprintf_p", Policy::positional, true},
    {"__stdio_common_vswprintf_p", Policy::positional, true, true},
};
const Entry* buffer_entry(std::string_view name) {
    if (name.size() < 7 || name.find("printf") == name.npos) return nullptr;
    for (const auto& entry : buffers) if (name == entry.name) return &entry;
    return nullptr;
}

template<class Char>
Va put_buffer(Call& c, const Entry& entry) {
    auto policy = entry.policy;
    const bool common = entry.name.starts_with("__stdio_common_");
    const unsigned first = common ? 1 : 0;
    const bool count = policy == Policy::count;
    const unsigned index = first + (count ? 0 : policy == Policy::full ? 1 : policy == Policy::limit ? 3 : 2);
    const auto dst = count ? 0 : c.arg(first);
    const auto capacity = count ? 0 : policy == Policy::full ? UINT64_MAX : c.arg(first+1);
    const auto maximum = policy == Policy::limit ? c.arg(first+2) : UINT64_MAX;
    RenderOptions options{.indirect=entry.indirect, .positional=policy == Policy::positional};
    options.legacy = !common && c.legacy_crt;
    options.loose = !common && c.msvcrt;
    if (common) {
        const auto flags = common_options(c, index+1, policy == Policy::bounded);
        options.common = flags;
        if (flags & legacy_termination) policy = Policy::legacy;
        if (flags & standard_snprintf) policy = Policy::c99;
    }
    const bool secure = policy == Policy::secure || policy == Policy::limit || policy == Policy::positional;
    const bool query = common && policy == Policy::positional && !dst && !capacity;
    if (!dst && !capacity && !maximum) return 0;
    if ((!dst && capacity) || (secure && !capacity && !query)) throw FileError(87, "invalid CRT output buffer");
    const auto address = c.arg(index);
    if (!address) {
        if (secure && dst) c.memory.write<Char>(dst, 0);
        throw FileError(87, "null CRT format");
    }
    if (!maximum) { c.memory.write<Char>(dst, 0); return common ? ~Va{} : 0; }
    std::basic_string<Char> text;
    try {
        const unsigned args = index + (common ? 2 : 1);
        text = render(c, guest_string<Char>(c,address), args, options);
    } catch (const std::exception&) {
        if (common && secure && dst) c.memory.write<Char>(dst, 0);
        throw;
    }
    const Va length = text.size();
    if (!capacity && (!dst || policy == Policy::c99)) return length;
    if (!capacity && policy == Policy::bounded) return ~Va{};
    if (policy == Policy::legacy && length >= capacity) {
        // A legacy exact fit does not include a terminator. Only losing
        // actual content is reported as truncation.
        if (capacity) c.memory.write(dst, text.data(), capacity * sizeof(Char));
        return length == capacity ? length : ~Va{};
    }
    if (secure && length >= capacity && maximum >= capacity &&
        !(policy == Policy::limit && maximum == UINT64_MAX)) {
        c.memory.write<Char>(dst, 0);
        throw FileError(122, "CRT output buffer too small");
    }
    const Va copied = std::min({length, capacity-1, maximum});
    text.resize(copied);
    // Include the terminator in the same checked write. A fault on the
    // following guest page cannot silently leave a partially updated result.
    c.memory.write(dst, text.c_str(), (copied+1) * sizeof(Char));
    if (copied == length) return length;
    return policy == Policy::bounded ? static_cast<Va>(-2) : secure ? ~Va{} : length;
}

template<class F> auto checked_format(F format) {
    try { return format(); }
    catch (const MemoryFault&) { throw FileError(998, "invalid guest formatting address"); }
    catch (const std::length_error&) { throw FileError(122, "guest format limit exceeded"); }
    catch (const std::out_of_range&) { throw FileError(87, "incomplete guest format"); }
    catch (const FileError&) { throw; }
    catch (const std::runtime_error&) { throw FileError(87, "invalid guest format"); }
}

} // namespace

bool supports_buffer_format(std::string_view name) { return buffer_entry(name) != nullptr; }

std::optional<Va> format_buffer(Call& c, std::string_view name) {
    const auto* entry = buffer_entry(name);
    if (!entry) return std::nullopt;
    return checked_format([&] { return entry->wide ? put_buffer<char16_t>(c, *entry) : put_buffer<char>(c, *entry); });
}

std::string format_guest(Call& c, Va address, unsigned first, bool indirect) {
    return checked_format([&] { return render(c, guest_string<char>(c,address), first, {.indirect=indirect, .legacy=c.legacy_crt, .loose=c.msvcrt}); });
}

std::u16string format_guest_wide(Call& c, Va address, unsigned first, bool indirect) {
    return checked_format([&] { return render(c, guest_string<char16_t>(c,address), first, {.indirect=indirect, .legacy=c.legacy_crt, .loose=c.msvcrt}); });
}

bool supports_common_stream_format(std::string_view name) {
    return name == "__stdio_common_vfprintf" || name == "__stdio_common_vfprintf_s" ||
           name == "__stdio_common_vfprintf_p" || name == "__stdio_common_vfwprintf" ||
           name == "__stdio_common_vfwprintf_s" || name == "__stdio_common_vfwprintf_p";
}

StreamOutput format_common_stream(Call& c, std::string_view name, bool text_mode) {
    return checked_format([&]() -> StreamOutput {
        const RenderOptions options{.indirect=true, .positional=name.ends_with("_p"),
                                    .common=common_options(c, 3, false)};
        const auto address = c.arg(2);
        if (!address) throw FileError(87, "null CRT stream format");
        if (name.starts_with("__stdio_common_vfwprintf")) {
            const auto words = render(c, guest_string<char16_t>(c,address), 4, options);
            if (text_mode) return {utf8(words), words.size()};
            // Binary streams store the original Windows UTF-16 code units.
            return {std::string(reinterpret_cast<const char*>(words.data()), words.size()*2), words.size()};
        }
        auto bytes = render(c, guest_string<char>(c,address), 4, options);
        const auto count = bytes.size();
        return {std::move(bytes), count};
    });
}

Va format_user(Call& c, bool wide, bool indirect) {
    try {
        if (wide) return put_user(c, guest_string<char16_t>(c,c.arg(1)), indirect);
        return put_user(c, guest_string<char>(c,c.arg(1)), indirect);
    } catch (const MemoryFault&) { c.error(998); }
    catch (const FileError& e) { c.error(e.code); }
    catch (const std::length_error&) { c.error(122); }
    catch (const std::out_of_range&) { c.error(87); }
    return 0;
}

std::u16string format_user_text(Call& c, Va format, unsigned first, bool wide, bool indirect, std::size_t limit) {
    // The grammar is the one of NTDLL and msvcrt.dll.
    const RenderOptions options{.indirect=indirect, .legacy=true, .loose=true, .longest=limit};
    if (wide) return render(c, guest_string<char16_t>(c,format), first, options);
    std::u16string units;
    for (const unsigned char byte : render(c, guest_string<char>(c,format), first, options)) units += byte;
    return units;
}

std::u16string format_insert(Call& c, std::u16string_view spec, Va value, bool wide) {
    if (spec.empty() || spec.find_first_not_of(u"-+ #.0123456789hIlw") != spec.size()-1 ||
        std::u16string_view(u"diuXxopsScC").find(spec.back()) == spec.npos)
        throw FileError(87, "unsupported message insertion");
    Call argument(c.memory, std::span(&value, 1));
    const auto text = u"%" + std::u16string(spec);
    if (wide) return render(argument, text, 0, {});
    return utf16(render(argument, utf8(text), 0, {}));
}

} // namespace transmute::win64
