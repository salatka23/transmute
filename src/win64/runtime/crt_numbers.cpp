#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64::crt {
namespace {

using Name = std::string_view;
constexpr unsigned invalid = 22, range = 34;

// Windows uses LLP64, even on a host where long is 64 bits.
struct Conversion {
    unsigned bits;
    bool signed_value, wide, base_argument;
};

std::optional<Conversion> lookup_conversion(Name name) {
    switch (name.size()) {
    case 4:
        if (name == "atoi" || name == "atol") return Conversion{32, true, false, false};
        break;
    case 5:
        if (name == "atoll") return Conversion{64, true, false, false};
        if (name == "_wtoi" || name == "_wtol") return Conversion{32, true, true, false};
        break;
    case 6:
        if (name == "strtol") return Conversion{32, true, false, true};
        if (name == "wcstol") return Conversion{32, true, true, true};
        if (name == "_wtoll") return Conversion{64, true, true, false};
        break;
    case 7:
        if (name == "strtoul") return Conversion{32, false, false, true};
        if (name == "strtoll") return Conversion{64, true, false, true};
        if (name == "wcstoul") return Conversion{32, false, true, true};
        if (name == "wcstoll") return Conversion{64, true, true, true};
        if (name == "_atoi64") return Conversion{64, true, false, false};
        if (name == "_wtoi64") return Conversion{64, true, true, false};
        break;
    case 8:
        if (name == "strtoull") return Conversion{64, false, false, true};
        if (name == "wcstoull") return Conversion{64, false, true, true};
        break;
    case 9:
        if (name == "_strtoi64") return Conversion{64, true, false, true};
        if (name == "_wcstoi64") return Conversion{64, true, true, true};
        break;
    case 10:
        if (name == "_strtoui64") return Conversion{64, false, false, true};
        if (name == "_wcstoui64") return Conversion{64, false, true, true};
        break;
    default: break;
    }
    return std::nullopt;
}

constexpr auto ascii_digits = [] {
    std::array<std::uint8_t, 256> table{};
    table.fill(36);
    for (unsigned c = '0'; c <= '9'; ++c) table[c] = static_cast<std::uint8_t>(c - '0');
    for (unsigned c = 'A'; c <= 'Z'; ++c) table[c] = static_cast<std::uint8_t>(c - 'A' + 10);
    for (unsigned c = 'a'; c <= 'z'; ++c) table[c] = static_cast<std::uint8_t>(c - 'a' + 10);
    return table;
}();

// The first digits of the decimal digit runs that the wide conversions know.
constexpr std::uint16_t wide_zeros[]{
    0x660, 0x6f0, 0x966, 0x9e6, 0xa66, 0xae6, 0xb66, 0xc66, 0xce6, 0xd66,
    0xe50, 0xed0, 0xf20, 0x1040, 0x17e0, 0x1810, 0xff10
};

inline unsigned narrow_digit(unsigned ch) { return ascii_digits[ch & 0xffu]; }

inline unsigned wide_digit(unsigned ch) {
    if (ch < 128) return ascii_digits[ch];
    if (ch >= 0x660) {
        if (ch >= 0xff10) {
            if (ch <= 0xff19) return ch - 0xff10;
            if (ch >= 0xff21 && ch <= 0xff3a) return ch - 0xff21 + 10;
            if (ch >= 0xff41 && ch <= 0xff5a) return ch - 0xff41 + 10;
            return 36;
        }
        for (const auto zero : wide_zeros)
            if (ch >= zero && ch <= zero + 9u) return ch - zero;
    }
    return 36;
}

// Page-bounded cursor that reads directly from FlatView when available and
// uses a small page-clamped stack chunk in ordered/non-flat mode, keeping
// exact guest fault boundaries at every page edge.
template<class Unit>
class PageCursor {
    static constexpr Va width = sizeof(Unit);
    Memory& m_;
    FlatView view_;
    Va base_{};
    const std::byte* ptr_{};
    std::size_t len_{};
    std::array<std::byte, 64> local_{};

    void refill(Va address) {
        const Va rem = page_size - address % page_size;
        const Va page_units = rem / width;
        if constexpr (width == 2) {
            if (!page_units) {
                const auto v = m_.read<std::uint16_t>(address);
                std::memcpy(local_.data(), &v, 2);
                base_ = address;
                ptr_ = local_.data();
                len_ = 2;
                return;
            }
        }
        const Va page_bytes = page_units * width;
        if (view_.base && address < flat_span && page_bytes <= flat_span - address) {
            if ((__atomic_load_n(&view_.table[address / page_size], __ATOMIC_RELAXED) & fast_read) == fast_read) {
                base_ = address;
                ptr_ = view_.base + address;
                len_ = static_cast<std::size_t>(page_bytes);
                return;
            }
        }
        const Va n = std::min<Va>(page_bytes, local_.size());
        m_.read(address, local_.data(), n);
        base_ = address;
        ptr_ = local_.data();
        len_ = static_cast<std::size_t>(n);
    }

public:
    explicit PageCursor(Memory& m) : m_(m), view_(m.ordered() ? FlatView{} : m.flat()) {}

    inline unsigned read(Va address) {
        if (address < base_ || address - base_ + width > len_) refill(address);
        Unit v;
        std::memcpy(&v, ptr_ + (address - base_), width);
        return v;
    }
};

template<class Unit>
Va convert_units(const Conversion& op, Call& c, Streams& streams, Va teb) {
    constexpr bool wide = sizeof(Unit) == 2;
    constexpr Va step = sizeof(Unit);
    auto& m = c.memory;
    auto set_error = [&](unsigned value) { m.write(streams.dispatch("_errno", c, teb).value(), value); };
    const auto first = c.arg(0);
    const auto end = op.base_argument ? c.arg(1) : 0;
    unsigned base = op.base_argument ? static_cast<unsigned>(c.arg(2)) : 10;
    if (!first || base == 1 || base > 36) {
        if (end) m.write(end, first);
        set_error(invalid);
        return 0;
    }

    auto digit_of = [](unsigned ch) -> unsigned {
        if constexpr (wide) return wide_digit(ch);
        else return narrow_digit(ch);
    };

    PageCursor<Unit> cursor(m);
    Va p = first;
    unsigned ch = cursor.read(p);
    auto advance = [&] { p += step; ch = cursor.read(p); };
    while (ch == ' ' || (ch >= 9 && ch <= 13) ||
           (wide && ch > 127 && (Text::character_flags(static_cast<char16_t>(ch)) & 8)))
        advance(); // C1_SPACE
    const bool negative = ch == '-';
    if (negative || ch == '+') advance();
    if ((base == 0 || base == 16) && digit_of(ch) == 0) {
        const auto next = cursor.read(p + step);
        if ((next == 'x' || next == 'X') && (c.msvcrt || digit_of(cursor.read(p + 2 * step)) < 16)) {
            base = 16;
            p += 2 * step;
            ch = cursor.read(p);
        } else if (!base) {
            base = 8;
        }
    }
    if (!base) base = 10;

    const auto start = p;
    const Va mask = op.bits == 32 ? UINT32_MAX : UINT64_MAX;
    const Va limit = op.signed_value ? (mask >> 1) + negative : mask;

    // Legacy atoi/atol wrap modulo 2^32, including arbitrarily long inputs.
    if (c.msvcrt && !op.base_argument && op.bits == 32) {
        unsigned value = 0;
        for (auto d = digit_of(ch); d < 10; d = digit_of(ch)) {
            value = value * 10 + d;
            advance();
        }
        return negative ? -value : value;
    }

    Va value = 0;
    bool overflow = false;
    if (base == 10) {
        const Va quotient = limit / 10, remainder = limit % 10;
        for (;;) {
            const unsigned d = wide ? wide_digit(ch) : static_cast<unsigned>(ch - '0');
            if (d >= 10) break;
            if (value > quotient || (value == quotient && d > remainder)) overflow = true;
            if (!overflow) value = value * 10 + d;
            advance();
        }
    } else if (base == 16) {
        const Va quotient = limit >> 4, remainder = limit & 15;
        for (;;) {
            const unsigned d = digit_of(ch);
            if (d >= 16) break;
            if (value > quotient || (value == quotient && d > remainder)) overflow = true;
            if (!overflow) value = (value << 4) | d;
            advance();
        }
    } else {
        const Va quotient = limit / base, remainder = limit % base;
        for (;;) {
            const unsigned d = digit_of(ch);
            if (d >= base) break;
            // Continue to consume valid digits after saturation. Callers use
            // the end pointer to resume parsing the rest of the record.
            if (value > quotient || (value == quotient && d > remainder)) overflow = true;
            if (!overflow) value = value * base + d;
            advance();
        }
    }

    if (end) m.write(end, p == start ? first : p);
    if (overflow) {
        set_error(range);
        value = limit;
        if (!op.signed_value && !c.msvcrt) return mask;
    }
    return (negative ? -value : value) & mask;
}

} // namespace

bool number_export(Name name) {
    return name == "_set_errno" || name == "_get_errno" || lookup_conversion(name).has_value();
}

std::optional<Va> numbers(Name name, Call& c, Streams& streams, Va teb) {
    if (const auto op = lookup_conversion(name))
        return op->wide ? convert_units<std::uint16_t>(*op, c, streams, teb)
                        : convert_units<std::uint8_t>(*op, c, streams, teb);
    if (name != "_set_errno" && name != "_get_errno") return std::nullopt;
    const auto error = streams.dispatch("_errno", c, teb).value();
    if (name == "_set_errno") {
        c.memory.write<unsigned>(error, static_cast<unsigned>(c.arg(0)));
        return 0;
    }
    if (!c.arg(0)) return invalid; // errno keeps its value
    c.memory.write(c.arg(0), c.memory.read<unsigned>(error));
    return 0;
}

} // namespace transmute::win64::crt
