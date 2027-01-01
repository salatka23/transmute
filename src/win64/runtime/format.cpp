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

inline FlatView flat_view(const Memory& m) {
    return m.ordered() ? FlatView{} : m.flat();
}

inline const std::byte* page_read_span(FlatView view, Va address, Va bytes) {
    if (!view.base || !bytes || address >= flat_span || bytes > flat_span - address) return nullptr;
    const auto page = address / page_size;
    return (__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & fast_read) == fast_read
        ? view.base + address
        : nullptr;
}

inline const std::byte* multi_read_span(FlatView view, Va address, Va bytes) {
    if (!view.base || !bytes || address >= flat_span || bytes > flat_span - address) return nullptr;
    const auto last = (address + bytes - 1) / page_size;
    for (auto page = address / page_size; page <= last; ++page)
        if ((__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & fast_read) != fast_read) return nullptr;
    return view.base + address;
}

inline std::size_t find_zero_u16(const std::byte* p, std::size_t units) {
    std::size_t i = 0;
    while (i + 4 <= units) {
        std::uint64_t w;
        std::memcpy(&w, p + i * 2, sizeof(w));
        if (((w - 0x0001000100010001ull) & ~w & 0x8000800080008000ull) != 0) {
            for (std::size_t k = 0; k < 4; ++k) {
                char16_t ch;
                std::memcpy(&ch, p + (i + k) * 2, 2);
                if (!ch) return i + k;
            }
        }
        i += 4;
    }
    for (; i < units; ++i) {
        char16_t ch;
        std::memcpy(&ch, p + i * 2, 2);
        if (!ch) return i;
    }
    return units;
}

template<class Char>
Va fast_length(Memory& m, FlatView view, Va address, Va limit) {
    constexpr Va width = sizeof(Char);
    Va n = 0;
    std::array<std::byte, 256> scratch;
    Va step = 64;
    while (n < limit) {
        const Va at = address + n * width;
        const Va page_units = (page_size - at % page_size) / width;
        if constexpr (width == 2) {
            if (!page_units) {
                if (!m.read<char16_t>(at)) return n;
                ++n;
                continue;
            }
        }
        const Va count = std::min(limit - n, page_units);
        if (const auto* p = page_read_span(view, at, count * width)) {
            if constexpr (width == 1) {
                if (const auto* z = static_cast<const std::byte*>(std::memchr(p, 0, count)))
                    return n + static_cast<Va>(z - p);
            } else {
                const auto z = find_zero_u16(p, static_cast<std::size_t>(count));
                if (z < count) return n + z;
            }
            n += count;
            continue;
        }
        const Va chunk_units = std::min(count, step / width);
        m.read(at, scratch.data(), chunk_units * width);
        if constexpr (width == 1) {
            if (const auto* z = static_cast<const std::byte*>(std::memchr(scratch.data(), 0, chunk_units)))
                return n + static_cast<Va>(z - scratch.data());
        } else {
            const auto z = find_zero_u16(scratch.data(), static_cast<std::size_t>(chunk_units));
            if (z < chunk_units) return n + z;
        }
        n += chunk_units;
        step = scratch.size();
    }
    return n;
}

// Stack-backed output buffer avoiding heap allocations for formatted strings <= 1023 units.
template<class Char, std::size_t StackCap = 1024>
class FormatOut {
    std::array<Char, StackCap> local_;
    std::basic_string<Char> heap_;
    std::size_t size_{};
    bool spilled_{};

    void ensure(std::size_t extra) {
        if (spilled_ || size_ + extra <= local_.size()) return;
        heap_.reserve(std::max<std::size_t>(local_.size() * 2, size_ + extra + 64));
        heap_.assign(local_.data(), size_);
        spilled_ = true;
    }

public:
    std::size_t size() const { return size_; }
    const Char* data() const { return spilled_ ? heap_.data() : local_.data(); }

    void push(Char ch) {
        ensure(1);
        if (spilled_) heap_.push_back(ch);
        else local_[size_] = ch;
        ++size_;
    }

    void append(const Char* s, std::size_t n) {
        if (!n) return;
        ensure(n);
        if (spilled_) heap_.append(s, n);
        else std::memcpy(local_.data() + size_, s, n * sizeof(Char));
        size_ += n;
    }

    void append_guest(Memory& memory, Va address, std::size_t n) {
        ensure(n);
        if (spilled_) heap_.resize(size_ + n);
        memory.read(address, (spilled_ ? heap_.data() : local_.data()) + size_, n * sizeof(Char));
        size_ += n;
    }

    void append_ascii(const char* s, std::size_t n) {
        if (!n) return;
        ensure(n);
        if constexpr (sizeof(Char) == 1) {
            if (spilled_) heap_.append(s, n);
            else std::memcpy(local_.data() + size_, s, n);
        } else {
            if (spilled_) {
                const auto old = heap_.size();
                heap_.resize(old + n);
                for (std::size_t i = 0; i < n; ++i) heap_[old + i] = static_cast<unsigned char>(s[i]);
            } else {
                for (std::size_t i = 0; i < n; ++i) local_[size_ + i] = static_cast<unsigned char>(s[i]);
            }
        }
        size_ += n;
    }

    void append_fill(std::size_t n, Char ch) {
        if (!n) return;
        ensure(n);
        if (spilled_) {
            heap_.append(n, ch);
        } else if constexpr (sizeof(Char) == 1) {
            std::memset(local_.data() + size_, static_cast<unsigned char>(ch), n);
        } else {
            std::fill_n(local_.data() + size_, n, ch);
        }
        size_ += n;
    }

    void truncate(std::size_t n) {
        if (n >= size_) return;
        size_ = n;
        if (spilled_) heap_.resize(n);
    }

    std::basic_string<Char> to_string() {
        if (spilled_) return std::move(heap_);
        return std::basic_string<Char>(local_.data(), size_);
    }
};

template<class Char, std::size_t StackCap = 256>
struct GuestText {
    std::array<Char, StackCap> local;
    std::basic_string<Char> heap;

    std::basic_string_view<Char> read(Memory& m, FlatView view, Va address, bool snapshot = false) {
        constexpr Va limit = 32768;
        const auto n = fast_length<Char>(m, view, address, limit);
        if (n == limit) throw std::runtime_error("unterminated guest string");
        const auto count = static_cast<std::size_t>(n);
        if (!count) return {};
        // Only the loose grammar permits %n, which can overwrite the format
        // while we are still parsing it. Other outputs are staged until done.
        const auto* p = multi_read_span(view, address, count * sizeof(Char));
        if (p && !snapshot && address % alignof(Char) == 0) return {reinterpret_cast<const Char*>(p), count};
        if (count > local.size()) heap.resize(count);
        auto* dst = heap.empty() ? local.data() : heap.data();
        if (p) std::memcpy(dst, p, count * sizeof(Char));
        else m.read(address, dst, count * sizeof(Char));
        return {dst, count};
    }
};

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
    const auto places = std::size_t(general ? std::max(precision, 1) - 1 : precision);
    const bool up = places && places < digits.size() && digits[places] >= '5';
    if (!general || alternate || places < digits.size()) digits.resize(places, '0');
    if (up) ++digits.back();
    std::string text = negative ? "-1" : "1";
    if (!digits.empty() || alternate) text += '.' + digits;
    if (hex) { text.insert(negative, type == 'a' ? "0x" : "0X"); text += type == 'a' ? "p+0" : "P+0"; }
    if (type == 'e' || type == 'E') { text += type; text += long_exponent ? "+000" : "+00"; }
    return text;
}

int bounded(std::int64_t n) {
    if (n > max_width || n < -max_width) throw std::length_error("excessive guest printf width");
    return static_cast<int>(n);
}

template<class Char>
std::basic_string<Char> guest_string(Call& c, FlatView view, Va value, Va limit = 32768, bool bounded_read = false) {
    const auto n = fast_length<Char>(c.memory, view, value, limit);
    if (n == limit && !bounded_read) throw std::runtime_error("unterminated guest string");
    std::basic_string<Char> result(static_cast<std::size_t>(n), Char{});
    if (n) {
        if (const auto* p = multi_read_span(view, value, n * sizeof(Char)))
            std::memcpy(result.data(), p, n * sizeof(Char));
        else
            c.memory.read(value, result.data(), n * sizeof(Char));
    }
    return result;
}

std::string read_text(Call& c, FlatView view, Va value, int precision) {
    if (!value) return std::string("(null)").substr(0, precision < 0 ? 6 : static_cast<std::size_t>(precision));
    // Inserted strings are as long as the formatted output allows.
    constexpr std::size_t longest = std::size_t{1} << 20;
    if (precision < 0) return utf8(guest_string<char16_t>(c, view, value, longest));
    // Precision bounds the read, too. The guest need not supply a terminator.
    std::string text;
    GuestReader reader(c.memory);
    for (Va i = 0; text.size() < static_cast<unsigned>(precision); ++i) {
        const auto ch = reader.read<char16_t>(value + 2 * i);
        if (!ch) break;
        if (ch < 0x80) { text += static_cast<char>(ch); continue; }
        const bool pair = ch >= 0xd800 && ch <= 0xdbff;
        const char16_t cp[]{ch, pair ? reader.read<char16_t>(value + 2 * ++i) : char16_t{}};
        auto bytes = utf8({cp, pair ? 2u : 1u});
        if (text.size() + bytes.size() > static_cast<unsigned>(precision)) break;
        text += bytes;
    }
    return text;
}

std::u16string read_wide(Call& c, FlatView view, Va value, bool wide, int precision) {
    if (!value) return std::u16string(u"(null)").substr(0, precision < 0 ? 6 : static_cast<std::size_t>(precision));
    constexpr std::size_t longest = std::size_t{1} << 20;
    if (precision < 0) return wide ? guest_string<char16_t>(c, view, value, longest) : utf16(guest_string<char>(c, view, value, longest));
    if (wide) return guest_string<char16_t>(c, view, value, static_cast<Va>(precision), true);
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
    auto digits = (bits & ((Va{1} << 52) - 1)) | (Va(exponent != 0) << 52);
    const auto zeros = std::countr_zero(digits);
    digits >>= zeros;
    // abs(number) == digits * 2^shift, with digits odd. A tie must
    // leave exactly one fractional bit after scaling. The low two bits
    // distinguish an even lower neighbor from an odd one.
    const int shift = power - 52 + zeros;
    if ((digits & 3) != 1) return false;
    if (type == 'a' || type == 'A') return shift + 4 * precision - power == -1;
    int places = precision;
    if (type != 'f' && type != 'F') {
        char probe[40];
        if (std::snprintf(probe, sizeof(probe), "%.17e", number) < 0)
            throw FileError(87, "invalid guest exponent");
        const auto* e = std::strchr(probe, 'e');
        if (!e) throw FileError(87, "missing guest exponent");
        if (type == 'g' || type == 'G') places = std::max(precision, 1) - 1;
        places -= std::atoi(e + 1);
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
            const int exponent = number ? std::atoi(std::strchr(probe, 'e') + 1) : 0;
            const int wanted = precision < 0 ? 6 : precision, most = type == 'f' ? 16 - exponent : 16;
            if (wanted > most && most > 0 && number) {
                auto text = decimal(std::strtod(probe, nullptr), type, most, true, common, false);
                const auto e = text.find_first_of("eE");
                text.insert(e == text.npos ? text.size() : e, static_cast<std::size_t>(wanted - most), '0');
                return text;
            }
        } else if (precision > 17 && (type == 'g' || type == 'G') && !alternate) precision = 17;
    }
    if (common && (*common & legacy_spelling) && !std::isfinite(number))
        return legacy_non_finite(number, type, precision, alternate, (*common & three_digit_exponent) != 0);
    if (common && !std::isfinite(number)) {
        const auto bits = std::bit_cast<Va>(number);
        std::string text = std::isinf(number) ? "inf" :
            bits == 0xfff8000000000000ull ? "nan(ind)" :
            (bits & (Va{1} << 51)) ? "nan" : "nan(snan)";
        if (type >= 'A' && type <= 'Z')
            for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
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
    std::string field(buffer, static_cast<std::size_t>(n));
    if (hex && std::fpclassify(number) == FP_SUBNORMAL) {
        // The CRT keeps the exponent of the smallest normal number and a leading 0.
        const auto shifted = std::copysign(1 + std::ldexp(std::fabs(number), 1022), number);
        n = std::snprintf(buffer, sizeof(buffer), alternate ? "%#.*a" : "%.*a", precision, shifted);
        field.assign(buffer, static_cast<std::size_t>(n));
        const auto lead = field.find('x') + 1, exponent = field.find('p');
        field[lead] = field.substr(exponent) == "p+0" && field[lead] == '1' ? '0' : '1';
        field.replace(exponent, field.npos, "p-1022");
        if (type == 'A') for (auto& ch : field) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    }
    if (increment) {
        const auto end = field.find_first_of(hex ? "pP" : "eE");
        auto last = (end == field.npos ? field.size() : end) - 1;
        if (field.at(last) == '.') {
            if (restore_point) field.erase(last, 1);
            --last;
        }
        // A downward tie always ends in an even digit, so no carry.
        ++field.at(last);
    }
    if (common && (*common & three_digit_exponent) && !hex) {
        const auto e = field.find_first_of("eE");
        if (e != field.npos && field.size() - e == 4) field.insert(e + 2, 1, '0');
    }
    return field;
}

// On Win64 each variadic parameter occupies one eight-byte slot. Direct
// calls have the first few slots in registers, while a va_list points at
// the contiguous guest spill area. No host va_list is reconstructed.
enum class Kind : unsigned char { unused, word, quad, fp, narrow, wide, pointer };
class Arguments {
    Call& call;
    FlatView view;
    unsigned first, sequential{}, highest{};
    bool indirect, positional;
    Va base;
    std::array<Kind, 100> used;
public:
    Arguments(Call& c, FlatView flat, unsigned arg, bool list, bool numbered)
        : call(c), view(flat), first(arg), indirect(list), positional(numbered), base(list ? c.arg(arg) : 0) {
        if (positional) used.fill(Kind::unused);
    }

    template<class Char>
    unsigned position(std::basic_string_view<Char> text, std::size_t& i) const {
        if (!positional) return 0;
        auto j = i;
        unsigned value = 0;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
            if (value <= used.size()) value = value * 10 + static_cast<unsigned>(text[j] - '0');
            ++j;
        }
        if (j == i || j == text.size() || text[j] != '$') return 0;
        if (!value || value > used.size()) throw FileError(87, "invalid printf position");
        i = j + 1;
        return value;
    }

    Va get(unsigned position, Kind kind) {
        unsigned index;
        if (position) {
            if (sequential) throw FileError(87, "mixed printf argument ordering");
            index = position - 1;
            if (used[index] != Kind::unused && used[index] != kind)
                throw FileError(87, "inconsistent printf argument type");
            used[index] = kind;
            highest = std::max(highest, position);
        } else {
            if (highest) throw FileError(87, "mixed printf argument ordering");
            index = sequential++;
        }
        if (!indirect) return call.arg(first + index);
        const auto offset = sizeof(Va) * static_cast<Va>(index);
        if (!base || base > UINT64_MAX - offset - (sizeof(Va) - 1))
            throw FileError(998, "invalid guest va_list");
        const Va address = base + offset;
        if (address % page_size <= page_size - sizeof(Va)) {
            if (const auto* p = page_read_span(view, address, sizeof(Va))) {
                Va v;
                std::memcpy(&v, p, sizeof(Va));
                return v;
            }
        }
        return call.memory.read<Va>(address);
    }

    void finish() const {
        for (unsigned i = 0; i < highest; ++i)
            if (used[i] == Kind::unused) throw FileError(87, "missing positional printf argument");
    }
};

constexpr bool is_int_conv(char type) {
    switch (type) {
    case 'd': case 'i': case 'u': case 'x': case 'X': case 'o': return true;
    default: return false;
    }
}

constexpr bool is_fp_conv(char type) {
    switch (type) {
    case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': return true;
    default: return false;
    }
}

constexpr bool is_user_conv(char type) {
    switch (type) {
    case 's': case 'S': case 'c': case 'C': case 'd': case 'i': case 'u': case 'x': case 'X': case 'p': return true;
    default: return false;
    }
}

constexpr bool is_loose_conv(char type) {
    return is_int_conv(type) || is_fp_conv(type) || type == 's' || type == 'S' || type == 'c' ||
           type == 'C' || type == 'p' || type == 'n';
}

// Plain narrow conversions have no padding or precision to reconcile. Keep
// the argument reader and output limit shared with the full grammar, so a
// line can mix simple substitutions, widths, floating point and literals.
bool append_plain(FormatOut<char>& out, Arguments& args, Call& c, FlatView view,
                  std::string_view format, std::size_t& i, std::size_t limit) {
    char type = format[i];
    if (type == 'c') {
        out.push(static_cast<char>(args.get(0, Kind::word)));
        return true;
    }
    if (type == 's') {
        const auto src = args.get(0, Kind::narrow);
        const auto n = src ? fast_length<char>(c.memory, view, src, max_output) : 6;
        if (n == max_output) throw std::runtime_error("unterminated guest string");
        if (n > limit - out.size()) throw std::length_error("excessive guest printf output");
        if (!src) out.append("(null)", 6);
        else if (n) {
            if (const auto* p = multi_read_span(view, src, n))
                out.append(reinterpret_cast<const char*>(p), n);
            else
                out.append_guest(c.memory, src, n);
        }
        return true;
    }
    const bool quad = type == 'l' && i + 2 < format.size() && format[i + 1] == 'l';
    if (quad) type = format[i + 2];
    if (!is_int_conv(type) && type != 'p') return false;
    if (quad) i += 2;
    const auto value = args.get(0, type == 'p' ? Kind::pointer : quad ? Kind::quad : Kind::word);
    char buf[32];
    auto* end = buf + sizeof(buf);
    if (type == 'p') {
        for (unsigned j = 0; j < 16; ++j) buf[15 - j] = "0123456789ABCDEF"[(value >> (4 * j)) & 15];
        end = buf + 16;
    } else if (type == 'd' || type == 'i') {
        const auto number = quad ? static_cast<std::int64_t>(value) : static_cast<std::int32_t>(value);
        end = std::to_chars(buf, end, number).ptr;
    } else {
        const auto number = quad ? value : static_cast<std::uint32_t>(value);
        end = std::to_chars(buf, end, number, type == 'u' ? 10 : type == 'o' ? 8 : 16).ptr;
        if (type == 'X') for (auto* p = buf; p != end; ++p) if (*p >= 'a') *p -= 'a' - 'A';
    }
    const auto size = static_cast<std::size_t>(end - buf);
    if (size > limit - out.size()) throw std::length_error("excessive guest printf output");
    out.append(buf, size);
    return true;
}

template<class Char, class Out>
void render_into(Out& result, Call& c, FlatView view, std::basic_string_view<Char> text, unsigned arg,
                 RenderOptions options) {
    constexpr bool wide = sizeof(Char) == 2;
    constexpr std::size_t user_limit = 1024 / sizeof(Char) - 1;
    const bool user = options.user;
    const bool windows_wide = wide && (!options.common || (*options.common & legacy_wide));
    const auto limit = options.longest ? options.longest : user ? user_limit : max_output;
    Arguments arguments(c, view, arg, options.indirect, options.positional);

    auto at = [&](std::size_t pos) -> Char {
        if (pos >= text.size()) throw std::out_of_range("incomplete guest format");
        return text[pos];
    };

    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            const Char* start = text.data() + i;
            const std::size_t rem = text.size() - i;
            const Char* pct;
            if constexpr (wide) pct = std::char_traits<char16_t>::find(start, rem, u'%');
            else pct = static_cast<const char*>(std::memchr(start, '%', rem));
            const std::size_t run = pct ? static_cast<std::size_t>(pct - start) : rem;
            if (result.size() + run > limit) throw std::length_error("excessive guest printf output");
            result.append(start, run);
            i += run - 1;
            continue;
        }
        if (result.size() >= limit) throw std::length_error("excessive guest printf output");
        if (options.loose && i + 1 == text.size()) break;
        if (at(++i) == '%') { result.push('%'); continue; }
        if constexpr (!wide) {
            if (!user && !options.positional && append_plain(result, arguments, c, view, text, i, limit)) continue;
        }
        const auto position = arguments.position(text, i);
        bool left = false, zero = false, plus = false, space = false, alternate = false;
        while (true) {
            const auto flag = at(i);
            if (flag == '0') zero = true;
            else if (flag == '-') left = true;
            else if (flag == '+') plus = true;
            else if (flag == ' ') space = true;
            else if (flag == '#') alternate = true;
            else break;
            ++i;
        }
        auto count = [&](bool precision = false) {
            if (at(i) == '*') {
                ++i;
                const auto n = static_cast<int>(arguments.get(arguments.position(text, i), Kind::word));
                return precision && n < 0 ? -1 : bounded(n);
            }
            int n = 0;
            while (at(i) >= '0' && text[i] <= '9') n = bounded(n * 10 + static_cast<int>(text[i++] - '0'));
            return n;
        };
        int width;
        if (at(i) == '*') {
            width = count();
            // msvcrt.dll appends digits after the star, and later libraries
            // replace the width with them.
            const int digits = at(i) >= '0' && text[i] <= '9' ? count() : -1;
            if (digits >= 0) width = options.loose ? bounded(width * 10ll + digits) : digits;
        } else {
            width = count();
        }
        if (width < 0) { left = true; width = -width; }
        int precision = -1;
        if (at(i) == '.') { ++i; precision = count(true); }
        unsigned bits = 32; // LLP64: long stays 32 bits
        bool long_type = false, tchar = false;
        if (options.loose) {
            // Size prefixes repeat and combine. A character that is neither
            // a prefix nor a conversion prints itself.
            const auto integer = [&](std::size_t pos) {
                return pos < text.size() && static_cast<unsigned>(text[pos]) < 128 &&
                       is_int_conv(static_cast<char>(text[pos]));
            };
            const auto matches = [&](std::size_t pos, std::string_view word) {
                for (std::size_t j = 0; j < word.size(); ++j)
                    if (pos + j >= text.size() || text[pos + j] != Char(word[j])) return false;
                return true;
            };
            for (;; ++i) {
                if (matches(i, "ll")) { ++i; bits = 64; long_type = true; }
                else if (matches(i, "l") || matches(i, "w")) long_type = true;
                else if (matches(i, "h")) { bits = 16; long_type = false; }
                else if (matches(i, "I64")) { i += 2; bits = 64; }
                else if (matches(i, "I32")) { i += 2; bits = 32; }
                else if ((matches(i, "I") || matches(i, "z") || matches(i, "t") || matches(i, "j")) && integer(i + 1)) bits = 64;
                else if (matches(i, "Ts") || matches(i, "Tc")) tchar = true;
                else if (!matches(i, "L") && !matches(i, "F") && !matches(i, "N")) break;
            }
            if (i >= text.size()) break;
        } else {
            const auto mod = at(i);
            if (!user && mod == 'T') {
                // UCRT's %Ts/%Tc: the string or character width of the
                // function itself (MFC's "%Ts%Ts.dll" in wide code).
                ++i;
                tchar = true;
            } else if (mod == 'w') {
                ++i;
                long_type = true;
            } else if (mod == 'l') {
                ++i;
                if (at(i) == 'l') { ++i; bits = 64; }
                else long_type = true;
            } else if (mod == 'h') {
                ++i;
                bits = 16;
                if (at(i) == 'h') { ++i; bits = 8; }
            } else if (!user && mod == 'L') {
                ++i; // Microsoft long double uses the same FP representation as double.
            } else if (mod == 'z' || mod == 't' || mod == 'j') {
                ++i;
                bits = 64;
            } else if (mod == 'I') {
                ++i;
                bits = 64;
                if (at(i) == '6' && at(i + 1) == '4') i += 2;
                else if (text[i] == '3' && at(i + 1) == '2') { i += 2; bits = 32; }
            }
        }
        if (options.common && (*options.common & legacy_spelling))
            while (at(i) == 'F' || text[i] == 'N') ++i; // prefixes without effect
        const auto raw_type = at(i);
        const auto type = static_cast<char>(raw_type);
        if (user && (static_cast<unsigned>(raw_type) > 127 || !is_user_conv(type))) {
            result.push(raw_type);
            continue;
        }
        if (options.loose && (static_cast<unsigned>(raw_type) > 127 || !is_loose_conv(type))) {
            result.push(raw_type);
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
        if (static_cast<unsigned>(raw_type) > 127) throw FileError(87, "invalid printf conversion");
        if (string) kind = source_wide ? Kind::wide : Kind::narrow;
        else if (type == 'c' || type == 'C') kind = Kind::word;
        else if (type == 'p') kind = Kind::pointer;
        else if (is_int_conv(type)) kind = bits == 64 ? Kind::quad : Kind::word;
        else if (is_fp_conv(type)) kind = Kind::fp;
        else throw FileError(87, "unsupported printf conversion");

        const auto value = arguments.get(position, kind);
        char prefix_buf[4];
        std::size_t prefix_len = 0;
        std::string_view field;
        std::basic_string_view<Char> char_view;
        char buffer[32];
        std::array<Char, 256> small_chars;
        std::string decimal_field;
        std::basic_string<Char> characters;
        std::size_t precision_zeros = 0;
        bool signed_type = false;

        if (string) {
            if constexpr (wide) {
                if (source_wide && value) {
                    const auto bound = precision < 0 ? max_output : static_cast<std::size_t>(precision);
                    const auto n = fast_length<char16_t>(c.memory, view, value, bound);
                    if (precision < 0 && n == bound) throw std::runtime_error("unterminated guest string");
                    if (const auto* p = multi_read_span(view, value, n * 2)) {
                        if (reinterpret_cast<std::uintptr_t>(p) % 2 == 0) {
                            char_view = {reinterpret_cast<const char16_t*>(p), static_cast<std::size_t>(n)};
                        } else if (n <= small_chars.size()) {
                            std::memcpy(small_chars.data(), p, n * 2);
                            char_view = {small_chars.data(), static_cast<std::size_t>(n)};
                        } else {
                            characters.resize(static_cast<std::size_t>(n));
                            std::memcpy(characters.data(), p, n * 2);
                            char_view = characters;
                        }
                    } else if (n) {
                        if (n <= small_chars.size()) {
                            c.memory.read(value, small_chars.data(), n * 2);
                            char_view = {small_chars.data(), static_cast<std::size_t>(n)};
                        } else {
                            characters.resize(static_cast<std::size_t>(n));
                            c.memory.read(value, characters.data(), n * 2);
                            char_view = characters;
                        }
                    }
                } else {
                    characters = read_wide(c, view, value, source_wide, precision);
                    char_view = characters;
                }
            } else if (!source_wide && value) {
                const auto bound = precision < 0 ? max_output : static_cast<std::size_t>(precision);
                const auto n = fast_length<char>(c.memory, view, value, bound);
                if (precision < 0 && n == bound) throw std::runtime_error("unterminated guest string");
                if (const auto* p = multi_read_span(view, value, n)) {
                    field = {reinterpret_cast<const char*>(p), static_cast<std::size_t>(n)};
                } else if (n) {
                    if (n <= small_chars.size()) {
                        c.memory.read(value, small_chars.data(), n);
                        field = {small_chars.data(), static_cast<std::size_t>(n)};
                    } else {
                        characters.resize(static_cast<std::size_t>(n));
                        c.memory.read(value, characters.data(), n);
                        char_view = characters;
                    }
                }
            } else {
                characters = read_text(c, view, value, precision);
                char_view = characters;
            }
            zero = zero && options.loose;
        } else if (type == 'c' || type == 'C') {
            const auto ch = static_cast<char16_t>(value & (source_wide ? 0xffffu : 0xffu));
            if (ch || !user) {
                if constexpr (wide) {
                    small_chars[0] = ch;
                    char_view = {small_chars.data(), 1};
                } else if (source_wide && ch >= 0x80) {
                    characters = utf8(std::u16string_view(&ch, 1));
                    char_view = characters;
                } else {
                    small_chars[0] = static_cast<char>(ch);
                    char_view = {small_chars.data(), 1};
                }
            }
            zero = zero && options.loose;
        } else if (is_int_conv(type) || type == 'p') {
            if (user && precision == 0) precision = 1;
            if (type == 'p') { bits = 64; precision = 16; }
            const auto mask = UINT64_MAX >> (64 - bits);
            auto magnitude = value & mask;
            signed_type = type == 'd' || type == 'i';
            if (signed_type && (magnitude >> (bits - 1))) {
                magnitude = (-magnitude) & mask;
                prefix_buf[prefix_len++] = '-';
            }
            const int radix = type == 'o' ? 8 : (type == 'x' || type == 'X' || type == 'p') ? 16 : 10;
            if (magnitude || precision != 0) {
                char* end = std::to_chars(buffer, buffer + sizeof(buffer), magnitude, radix).ptr;
                if (type == 'X' || type == 'p')
                    for (char* p = buffer; p != end; ++p) if (*p >= 'a' && *p <= 'f') *p -= 'a' - 'A';
                field = {buffer, static_cast<std::size_t>(end - buffer)};
            }
            if (precision >= 0) {
                zero = false;
                if (field.size() < static_cast<unsigned>(precision)) precision_zeros = static_cast<std::size_t>(precision) - field.size();
            }
            if (alternate && radix == 16 && magnitude) {
                prefix_buf[0] = '0';
                prefix_buf[1] = type == 'x' ? 'x' : 'X';
                prefix_len = 2;
            }
            if (alternate && radix == 8 && !precision_zeros && (field.empty() || field.front() != '0')) {
                prefix_buf[0] = '0';
                prefix_len = 1;
            }
        } else {
            const auto number = std::bit_cast<double>(value);
            decimal_field = decimal(number, type, precision, alternate, options.common, options.legacy);
            field = decimal_field;
            signed_type = true;
            if (field.starts_with('-')) { prefix_buf[prefix_len++] = '-'; field.remove_prefix(1); }
            const bool digits = options.legacy || (options.common && (*options.common & legacy_spelling));
            if (!std::isfinite(number)) zero = zero && digits;
        }

        if (signed_type && !prefix_len) {
            if (plus) prefix_buf[prefix_len++] = '+';
            else if (space) prefix_buf[prefix_len++] = ' ';
        }
        if (kind == Kind::fp && (field.starts_with("0x") || field.starts_with("0X"))) {
            prefix_buf[prefix_len++] = field[0];
            prefix_buf[prefix_len++] = field[1];
            field.remove_prefix(2);
        }

        const auto chars = field.size() + prefix_len + precision_zeros + char_view.size();
        const auto pad = chars >= static_cast<unsigned>(width) ? std::size_t{0} : static_cast<std::size_t>(width) - chars;
        if (result.size() + chars + pad > limit) throw std::length_error("excessive guest printf output");
        if (!left && !zero) result.append_fill(pad, ' ');
        if (prefix_len) result.append_ascii(prefix_buf, prefix_len);
        if (!left && zero) result.append_fill(pad, '0');
        if (precision_zeros) result.append_fill(precision_zeros, '0');
        if (!field.empty()) result.append_ascii(field.data(), field.size());
        if (!char_view.empty()) result.append(char_view.data(), char_view.size());
        if (left) result.append_fill(pad, ' ');
    }
    arguments.finish();
}

template<class Char>
std::basic_string<Char> render(Call& c, std::basic_string_view<Char> text, unsigned arg, RenderOptions options) {
    FormatOut<Char, 1024> out;
    render_into(out, c, flat_view(c.memory), text, arg, options);
    return out.to_string();
}

template<class Char>
Va put_user(Call& c, Va fmt_addr, bool indirect) {
    const FlatView view = flat_view(c.memory);
    GuestText<Char, 256> fmt;
    const auto format = fmt.read(c.memory, view, fmt_addr);
    FormatOut<Char, 1024> out;
    render_into(out, c, view, format, 2, {.user = true, .indirect = indirect});
    const auto len = out.size();
    out.push(0);
    // Check and store the complete destination in one Memory operation.
    c.memory.write(c.arg(0), out.data(), (len + 1) * sizeof(Char));
    return len;
}

enum class Policy : std::uint8_t { full, count, c99, legacy, secure, limit, positional, bounded };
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
    if (name.size() < 7) return nullptr;
    const char c0 = name[0];
    if (c0 != '_' && c0 != 's' && c0 != 'v') return nullptr;
    // Skip the substring search and table scan on the common narrow paths.
    for (auto index : {0, 1, 8, 9, 26})
        if (name == buffers[index].name) return &buffers[index];
    if (name.find("printf") == name.npos) return nullptr;
    if (c0 == '_' && name[1] == '_') {
        for (std::size_t i = 26; i < std::size(buffers); ++i)
            if (buffers[i].name == name) return &buffers[i];
        return nullptr;
    }
    for (std::size_t i = 0; i < 26; ++i)
        if (buffers[i].name == name) return &buffers[i];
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
    const auto capacity = count ? 0 : policy == Policy::full ? UINT64_MAX : c.arg(first + 1);
    const auto maximum = policy == Policy::limit ? c.arg(first + 2) : UINT64_MAX;
    RenderOptions options{.indirect = entry.indirect, .positional = policy == Policy::positional};
    options.legacy = !common && c.legacy_crt;
    options.loose = !common && c.msvcrt;
    if (common) {
        const auto flags = common_options(c, index + 1, policy == Policy::bounded);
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
    const FlatView view = flat_view(c.memory);
    FormatOut<Char, 1024> text;
    try {
        const unsigned args = index + (common ? 2 : 1);
        GuestText<Char, 256> fmt;
        render_into(text, c, view, fmt.read(c.memory, view, address, options.loose), args, options);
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
    const Va copied = std::min({length, capacity - 1, maximum});
    text.truncate(static_cast<std::size_t>(copied));
    text.push(0);
    // Include the terminator in the same checked write. A fault on the
    // following guest page cannot silently leave a partially updated result.
    c.memory.write(dst, text.data(), (copied + 1) * sizeof(Char));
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
    return checked_format([&] {
        const FlatView view = flat_view(c.memory);
        GuestText<char, 256> fmt;
        return render<char>(c, fmt.read(c.memory, view, address, c.msvcrt), first,
                            {.indirect = indirect, .legacy = c.legacy_crt, .loose = c.msvcrt});
    });
}

std::u16string format_guest_wide(Call& c, Va address, unsigned first, bool indirect) {
    return checked_format([&] {
        const FlatView view = flat_view(c.memory);
        GuestText<char16_t, 256> fmt;
        return render<char16_t>(c, fmt.read(c.memory, view, address, c.msvcrt), first,
                                {.indirect = indirect, .legacy = c.legacy_crt, .loose = c.msvcrt});
    });
}

bool supports_common_stream_format(std::string_view name) {
    return name == "__stdio_common_vfprintf" || name == "__stdio_common_vfprintf_s" ||
           name == "__stdio_common_vfprintf_p" || name == "__stdio_common_vfwprintf" ||
           name == "__stdio_common_vfwprintf_s" || name == "__stdio_common_vfwprintf_p";
}

StreamOutput format_common_stream(Call& c, std::string_view name, bool text_mode) {
    return checked_format([&]() -> StreamOutput {
        const RenderOptions options{.indirect = true, .positional = name.ends_with("_p"),
                                    .common = common_options(c, 3, false)};
        const auto address = c.arg(2);
        if (!address) throw FileError(87, "null CRT stream format");
        const FlatView view = flat_view(c.memory);
        if (name.starts_with("__stdio_common_vfwprintf")) {
            GuestText<char16_t, 256> fmt;
            FormatOut<char16_t, 1024> words;
            render_into(words, c, view, fmt.read(c.memory, view, address), 4, options);
            const std::u16string_view wv(words.data(), words.size());
            if (text_mode) return {utf8(wv), wv.size()};
            // Binary streams store the original Windows UTF-16 code units.
            return {std::string(reinterpret_cast<const char*>(wv.data()), wv.size() * 2), wv.size()};
        }
        GuestText<char, 256> fmt;
        auto bytes = render<char>(c, fmt.read(c.memory, view, address), 4, options);
        const auto count = bytes.size();
        return {std::move(bytes), count};
    });
}

Va format_user(Call& c, bool wide, bool indirect) {
    try {
        if (wide) return put_user<char16_t>(c, c.arg(1), indirect);
        return put_user<char>(c, c.arg(1), indirect);
    } catch (const MemoryFault&) { c.error(998); }
    catch (const FileError& e) { c.error(e.code); }
    catch (const std::length_error&) { c.error(122); }
    catch (const std::out_of_range&) { c.error(87); }
    return 0;
}

std::u16string format_user_text(Call& c, Va format, unsigned first, bool wide, bool indirect, std::size_t limit) {
    // The grammar is the one of NTDLL and msvcrt.dll.
    const RenderOptions options{.indirect = indirect, .legacy = true, .loose = true, .longest = limit};
    const FlatView view = flat_view(c.memory);
    if (wide) {
        GuestText<char16_t, 256> fmt;
        return render<char16_t>(c, fmt.read(c.memory, view, format), first, options);
    }
    GuestText<char, 256> fmt;
    FormatOut<char, 1024> bytes;
    render_into(bytes, c, view, fmt.read(c.memory, view, format), first, options);
    std::u16string units(bytes.size(), u'\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) units[i] = static_cast<unsigned char>(bytes.data()[i]);
    return units;
}

std::u16string format_insert(Call& c, std::u16string_view spec, Va value, bool wide) {
    if (spec.empty() || spec.find_first_not_of(u"-+ #.0123456789hIlw") != spec.size() - 1 ||
        std::u16string_view(u"diuXxopsScC").find(spec.back()) == spec.npos)
        throw FileError(87, "unsupported message insertion");
    Call argument(c.memory, std::span(&value, 1));
    if (wide) {
        std::array<char16_t, 32> buf;
        if (spec.size() + 1 <= buf.size()) {
            buf[0] = u'%';
            std::memcpy(buf.data() + 1, spec.data(), spec.size() * 2);
            return render<char16_t>(argument, {buf.data(), spec.size() + 1}, 0, {});
        }
        const auto text = u"%" + std::u16string(spec);
        return render<char16_t>(argument, text, 0, {});
    }
    std::array<char, 32> buf;
    if (spec.size() + 1 <= buf.size()) {
        buf[0] = '%';
        for (std::size_t i = 0; i < spec.size(); ++i) buf[i + 1] = static_cast<char>(spec[i]);
        return utf16(render<char>(argument, {buf.data(), spec.size() + 1}, 0, {}));
    }
    const auto text = u"%" + std::u16string(spec);
    return utf16(render<char>(argument, utf8(text), 0, {}));
}

} // namespace transmute::win64
