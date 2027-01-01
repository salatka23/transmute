#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace transmute::win64::crt {
namespace {
using Name = std::string_view;

void transfer(Memory& m, Va dst, Va src, Va bytes);

inline FlatView flat_view(const Memory& m) {
    return m.ordered() ? FlatView{} : m.flat();
}

// Single-page fast permission check. Caller ensures `bytes <= page_size - address % page_size`.
inline std::byte* page_span(FlatView view, Va address, Va bytes, std::uint8_t permission) {
    if (!view.base || !bytes || address >= flat_span || bytes > flat_span - address) return nullptr;
    const auto page = address / page_size;
    return (__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & permission) == permission
        ? view.base + address
        : nullptr;
}

inline std::byte* multi_span(FlatView view, Va address, Va bytes, std::uint8_t permission) {
    if (!view.base || !bytes || address >= flat_span || bytes > flat_span - address) return nullptr;
    const auto last = (address + bytes - 1) / page_size;
    for (auto page = address / page_size; page <= last; ++page)
        if ((__atomic_load_n(&view.table[page], __ATOMIC_RELAXED) & permission) != permission) return nullptr;
    return view.base + address;
}

template<class Unit>
inline Unit load_unit(const std::byte* p, std::size_t index) {
    Unit v;
    std::memcpy(&v, p + index * sizeof(Unit), sizeof(Unit));
    return v;
}

// SWAR scan for the first zero uint16_t in `units` aligned-or-unaligned elements.
inline std::size_t find_zero_u16(const std::byte* p, std::size_t units) {
    std::size_t i = 0;
    while (i + 4 <= units) {
        std::uint64_t w;
        std::memcpy(&w, p + i * 2, sizeof(w));
        if (((w - 0x0001000100010001ull) & ~w & 0x8000800080008000ull) != 0) {
            for (std::size_t k = 0; k < 4; ++k)
                if (!load_unit<std::uint16_t>(p, i + k)) return i + k;
        }
        i += 4;
    }
    for (; i < units; ++i)
        if (!load_unit<std::uint16_t>(p, i)) return i;
    return units;
}

template<class Unit>
Va fast_length(Memory& m, FlatView view, Va address, Va limit) {
    constexpr Va width = sizeof(Unit);
    Va n = 0;
    std::array<std::byte, 256> scratch;
    Va step = 64;
    while (n < limit) {
        const Va at = address + n * width;
        const Va page_rem = page_size - at % page_size;
        const Va page_units = page_rem / width;
        if constexpr (width == 2) {
            if (!page_units) {
                if (!m.read<std::uint16_t>(at)) return n;
                ++n;
                continue;
            }
        }
        const Va count = std::min(limit - n, page_units);
        if (const auto* p = page_span(view, at, count * width, fast_read)) {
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

// Compact set of narrow or wide characters that avoids 8 KiB stack clears on
// the common ASCII/small-delimiter wide calls (`wcsspn`/`wcscspn`/`wcspbrk`/`wcstok_s`).
template<class Unit>
struct CharSet;

template<>
struct CharSet<std::uint8_t> {
    std::array<std::uint64_t, 4> bits{};
    std::uint8_t c0{};
    unsigned count{};

    void load(Memory& m, FlatView view, Va address) {
        Va off = 0;
        std::array<std::byte, 64> buf;
        for (;;) {
            const Va at = address + off;
            const Va rem = page_size - at % page_size;
            const std::byte* p = page_span(view, at, rem, fast_read);
            Va n = rem;
            if (!p) {
                n = std::min<Va>(rem, buf.size());
                m.read(at, buf.data(), n);
                p = buf.data();
            }
            for (Va i = 0; i < n; ++i) {
                const auto ch = std::to_integer<std::uint8_t>(p[i]);
                if (!ch) return;
                const std::uint64_t mask = std::uint64_t{1} << (ch & 63);
                if (!(bits[ch >> 6] & mask)) {
                    bits[ch >> 6] |= mask;
                    if (!count) c0 = ch;
                    ++count;
                }
            }
            off += n;
        }
    }

    inline bool test(std::uint8_t ch) const {
        return ((bits[ch >> 6] >> (ch & 63)) & 1u) != 0;
    }
};

template<>
struct CharSet<std::uint16_t> {
    std::array<std::uint64_t, 4> latin1{};
    std::array<std::uint16_t, 16> small{};
    std::unique_ptr<std::bitset<65536>> large;
    unsigned small_count{};
    bool all_latin1{true};

    void insert(std::uint16_t ch) {
        if (ch < 256) {
            latin1[ch >> 6] |= std::uint64_t{1} << (ch & 63);
            if (!large && small_count < small.size()) small[small_count++] = ch;
            return;
        }
        all_latin1 = false;
        if (large) {
            large->set(ch);
            return;
        }
        for (unsigned i = 0; i < small_count; ++i)
            if (small[i] == ch) return;
        if (small_count < small.size()) {
            small[small_count++] = ch;
            return;
        }
        large = std::make_unique<std::bitset<65536>>();
        for (unsigned w = 0; w < 4; ++w)
            for (std::uint64_t m = latin1[w]; m; m &= m - 1)
                large->set(w * 64 + static_cast<unsigned>(std::countr_zero(m)));
        for (unsigned i = 0; i < small_count; ++i) large->set(small[i]);
        large->set(ch);
    }

    void load(Memory& m, FlatView view, Va address) {
        Va off = 0;
        std::array<std::byte, 128> buf;
        for (;;) {
            const Va at = address + off * 2;
            const Va page_units = (page_size - at % page_size) / 2;
            if (!page_units) {
                const auto ch = m.read<std::uint16_t>(at);
                if (!ch) return;
                insert(ch);
                ++off;
                continue;
            }
            const std::byte* p = page_span(view, at, page_units * 2, fast_read);
            Va n = page_units;
            if (!p) {
                n = std::min<Va>(page_units, buf.size() / 2);
                m.read(at, buf.data(), n * 2);
                p = buf.data();
            }
            for (Va i = 0; i < n; ++i) {
                const auto ch = load_unit<std::uint16_t>(p, static_cast<std::size_t>(i));
                if (!ch) return;
                insert(ch);
            }
            off += n;
        }
    }

    inline bool test(std::uint16_t ch) const {
        if (ch < 256) return ((latin1[ch >> 6] >> (ch & 63)) & 1u) != 0;
        if (all_latin1) return false;
        if (large) return large->test(ch);
        for (unsigned i = 0; i < small_count; ++i)
            if (small[i] == ch) return true;
        return false;
    }
};

enum class StrOp : std::uint8_t {
    none,
    memchr,
    strcmp, wcscmp, strncmp, wcsncmp,
    stricmp, wcsicmp, strnicmp, wcsnicmp,
    strspn, wcsspn, strcspn, wcscspn, strpbrk, wcspbrk,
    strchr, strrchr, wcschr,
    strstr, wcsstr,
    strnlen, wcsnlen,
    wcscpy, strncpy, wcsncpy, strcat, wcscat,
    strdup, wcsdup
};

StrOp lookup_string(Name name) {
    switch (name.size()) {
    case 6:
        switch (name[0]) {
        case 'm': if (name == "memchr") return StrOp::memchr; break;
        case 's':
            if (name == "strcmp") return StrOp::strcmp;
            if (name == "strchr") return StrOp::strchr;
            if (name == "strstr") return StrOp::strstr;
            if (name == "strcat") return StrOp::strcat;
            if (name == "strspn") return StrOp::strspn;
            break;
        case 'w':
            if (name == "wcscmp") return StrOp::wcscmp;
            if (name == "wcschr") return StrOp::wcschr;
            if (name == "wcsstr") return StrOp::wcsstr;
            if (name == "wcscpy") return StrOp::wcscpy;
            if (name == "wcscat") return StrOp::wcscat;
            if (name == "wcsspn") return StrOp::wcsspn;
            break;
        default: break;
        }
        break;
    case 7:
        switch (name[0]) {
        case 's':
            if (name == "strncmp") return StrOp::strncmp;
            if (name == "strrchr") return StrOp::strrchr;
            if (name == "strnlen") return StrOp::strnlen;
            if (name == "strncpy") return StrOp::strncpy;
            if (name == "strcspn") return StrOp::strcspn;
            if (name == "strpbrk") return StrOp::strpbrk;
            break;
        case 'w':
            if (name == "wcsncmp") return StrOp::wcsncmp;
            if (name == "wcsnlen") return StrOp::wcsnlen;
            if (name == "wcsncpy") return StrOp::wcsncpy;
            if (name == "wcscspn") return StrOp::wcscspn;
            if (name == "wcspbrk") return StrOp::wcspbrk;
            break;
        case '_':
            if (name == "_strdup") return StrOp::strdup;
            if (name == "_wcsdup") return StrOp::wcsdup;
            break;
        default: break;
        }
        break;
    case 8:
        if (name == "_stricmp") return StrOp::stricmp;
        if (name == "_wcsicmp") return StrOp::wcsicmp;
        break;
    case 9:
        if (name == "_strnicmp") return StrOp::strnicmp;
        if (name == "_wcsnicmp") return StrOp::wcsnicmp;
        break;
    default: break;
    }
    return StrOp::none;
}

template<class Unit>
Va fast_compare(Memory& m, FlatView view, Va a, Va b, Va limit, bool insensitive, bool unit_order) {
    constexpr Va width = sizeof(Unit);
    auto fold = [](unsigned x) -> unsigned { return (x - 'A' <= 'Z' - 'A') ? x + 32 : x; };
    auto diff = [&](unsigned x, unsigned y) -> Va {
        if (unit_order) return x < y ? static_cast<unsigned>(-1) : 1u;
        return static_cast<unsigned>(x - y);
    };
    std::array<std::byte, 256> buf_a, buf_b;
    Va step = 64;
    while (limit) {
        const Va rem_a = (page_size - a % page_size) / width;
        const Va rem_b = (page_size - b % page_size) / width;
        const Va page_units = std::min(rem_a, rem_b);
        if constexpr (width == 2) {
            if (!page_units) {
                unsigned x = m.read<std::uint16_t>(a);
                unsigned y = m.read<std::uint16_t>(b);
                if (insensitive) { x = fold(x); y = fold(y); }
                if (x != y) return diff(x, y);
                if (!x) return 0;
                a += 2;
                b += 2;
                --limit;
                continue;
            }
        }
        Va count = std::min(limit, page_units);
        const std::byte* lhs = page_span(view, a, count * width, fast_read);
        const std::byte* rhs = lhs ? page_span(view, b, count * width, fast_read) : nullptr;
        if (!lhs || !rhs) {
            count = std::min(count, step / width);
            m.read(a, buf_a.data(), count * width);
            m.read(b, buf_b.data(), count * width);
            lhs = buf_a.data();
            rhs = buf_b.data();
            step = buf_a.size();
        }
        if (!insensitive) {
            constexpr std::size_t per_word = sizeof(std::uint64_t) / width;
            constexpr std::uint64_t ones = width == 1 ? 0x0101010101010101ull : 0x0001000100010001ull;
            constexpr std::uint64_t highs = width == 1 ? 0x8080808080808080ull : 0x8000800080008000ull;
            constexpr unsigned lane_mask = width == 1 ? ~7u : ~15u;
            constexpr unsigned unit_mask = width == 1 ? 0xffu : 0xffffu;
            std::size_t i = 0;
            while (i + per_word <= count) {
                std::uint64_t wx, wy;
                std::memcpy(&wx, lhs + i * width, sizeof(wx));
                std::memcpy(&wy, rhs + i * width, sizeof(wy));
                const std::uint64_t neq = wx ^ wy;
                const std::uint64_t zero = (wx - ones) & ~wx & highs;
                if (neq | zero) {
                    const unsigned shift = static_cast<unsigned>(std::countr_zero(neq | zero)) & lane_mask;
                    const unsigned x = static_cast<unsigned>((wx >> shift) & unit_mask);
                    const unsigned y = static_cast<unsigned>((wy >> shift) & unit_mask);
                    if (x != y) return diff(x, y);
                    return 0;
                }
                i += per_word;
            }
            for (; i < count; ++i) {
                const unsigned x = load_unit<Unit>(lhs, i), y = load_unit<Unit>(rhs, i);
                if (x != y) return diff(x, y);
                if (!x) return 0;
            }
            a += count * width;
            b += count * width;
            limit -= count;
            continue;
        }
        constexpr std::size_t per_word = sizeof(std::uint64_t) / width;
        constexpr std::uint64_t ones = width == 1 ? 0x0101010101010101ull : 0x0001000100010001ull;
        constexpr std::uint64_t highs = width == 1 ? 0x8080808080808080ull : 0x8000800080008000ull;
        std::size_t i = 0;
        while (i + per_word <= count) {
            std::uint64_t wx, wy;
            std::memcpy(&wx, lhs + i * width, sizeof(wx));
            std::memcpy(&wy, rhs + i * width, sizeof(wy));
            if (wx == wy) {
                if (((wx - ones) & ~wx & highs) != 0) return 0;
                i += per_word;
                continue;
            }
            for (std::size_t k = 0; k < per_word; ++k) {
                unsigned x = load_unit<Unit>(lhs, i + k), y = load_unit<Unit>(rhs, i + k);
                if (x == y) {
                    if (!x) return 0;
                    continue;
                }
                x = fold(x);
                y = fold(y);
                if (x != y) return diff(x, y);
            }
            i += per_word;
        }
        for (; i < count; ++i) {
            unsigned x = load_unit<Unit>(lhs, i), y = load_unit<Unit>(rhs, i);
            if (x == y) {
                if (!x) return 0;
                continue;
            }
            x = fold(x);
            y = fold(y);
            if (x != y) return diff(x, y);
        }
        a += count * width;
        b += count * width;
        limit -= count;
    }
    return 0;
}

template<class Unit>
Va fast_chr(Memory& m, FlatView view, Va first, Unit sought, bool last) {
    constexpr Va width = sizeof(Unit);
    Va at = first, result = 0;
    std::array<std::byte, 256> buf;
    Va step = 64;
    for (;;) {
        const Va page_units = (page_size - at % page_size) / width;
        if constexpr (width == 2) {
            if (!page_units) {
                const auto v = m.read<std::uint16_t>(at);
                if (v == sought) {
                    result = at;
                    if (!last) return result;
                }
                if (!v) return result;
                at += 2;
                continue;
            }
        }
        Va count = page_units;
        const std::byte* p = page_span(view, at, count * width, fast_read);
        if (!p) {
            count = std::min(count, step / width);
            m.read(at, buf.data(), count * width);
            p = buf.data();
            step = buf.size();
        }
        if constexpr (width == 1) {
            const auto* nul = static_cast<const std::byte*>(std::memchr(p, 0, count));
            const auto span = nul ? static_cast<std::size_t>(nul - p) : static_cast<std::size_t>(count);
            if (!sought) {
                if (nul) return at + span;
            } else if (!last) {
                if (const auto* hit = static_cast<const std::byte*>(std::memchr(p, sought, span)))
                    return at + static_cast<Va>(hit - p);
                if (nul) return 0;
            } else {
                for (std::size_t i = span; i-- > 0;) {
                    if (std::to_integer<std::uint8_t>(p[i]) == sought) {
                        result = at + i;
                        break;
                    }
                }
                if (nul) return result;
            }
        } else {
            for (std::size_t i = 0; i < count; ++i) {
                const auto v = load_unit<std::uint16_t>(p, i);
                if (v == sought) {
                    result = at + i * 2;
                    if (!last) return result;
                }
                if (!v) return result;
            }
        }
        at += count * width;
    }
}

template<class Unit>
bool match_tail(Memory& m, FlatView view, Va address, const Unit* pat, std::size_t pat_len) {
    constexpr Va width = sizeof(Unit);
    std::size_t done = 0;
    std::array<std::byte, 256> buf;
    while (done < pat_len) {
        const Va at = address + done * width;
        const Va page_units = (page_size - at % page_size) / width;
        if constexpr (width == 2) {
            if (!page_units) {
                if (m.read<std::uint16_t>(at) != pat[done]) return false;
                ++done;
                continue;
            }
        }
        Va count = std::min<Va>(pat_len - done, page_units);
        const std::byte* p = page_span(view, at, count * width, fast_read);
        if (!p) {
            count = std::min<Va>(count, buf.size() / width);
            m.read(at, buf.data(), count * width);
            p = buf.data();
        }
        if (std::memcmp(p, pat + done, count * width) != 0) return false;
        done += static_cast<std::size_t>(count);
    }
    return true;
}

template<class Unit>
Va fast_strstr(Memory& m, FlatView view, Va first, Va needle) {
    constexpr Va width = sizeof(Unit);
    const Unit start = m.read<Unit>(needle);
    if (!start) return first;

    // Load the rest of the needle lazily on the first candidate hit so a
    // non-matching search preserves exact guest fault boundaries.
    bool loaded = false;
    std::array<Unit, 256> pat_local;
    std::vector<Unit> pat_large;
    const Unit* pat = nullptr;
    std::size_t pat_len = 0;
    auto ensure_needle = [&] {
        if (loaded) return;
        loaded = true;
        const auto len = static_cast<std::size_t>(fast_length<Unit>(m, view, needle, ~Va{}));
        pat_len = len;
        if (len <= pat_local.size()) {
            m.read(needle, pat_local.data(), len * width);
            pat = pat_local.data();
        } else {
            pat_large.resize(len);
            m.read(needle, pat_large.data(), len * width);
            pat = pat_large.data();
        }
    };

    Va at = first;
    std::array<std::byte, 256> buf;
    Va step = 64;
    for (;;) {
        const Va page_units = (page_size - at % page_size) / width;
        if constexpr (width == 2) {
            if (!page_units) {
                const auto v = m.read<std::uint16_t>(at);
                if (!v) return 0;
                if (v == start) {
                    ensure_needle();
                    if (pat_len == 1 || match_tail<Unit>(m, view, at + width, pat + 1, pat_len - 1)) return at;
                }
                at += 2;
                continue;
            }
        }
        Va count = page_units;
        const std::byte* p = page_span(view, at, count * width, fast_read);
        if (!p) {
            count = std::min(count, step / width);
            m.read(at, buf.data(), count * width);
            p = buf.data();
            step = buf.size();
        }
        std::size_t span;
        bool has_nul;
        if constexpr (width == 1) {
            const auto* nul = static_cast<const std::byte*>(std::memchr(p, 0, count));
            has_nul = nul != nullptr;
            span = has_nul ? static_cast<std::size_t>(nul - p) : static_cast<std::size_t>(count);
        } else {
            span = find_zero_u16(p, static_cast<std::size_t>(count));
            has_nul = span < count;
        }
        std::size_t pos = 0;
        while (pos < span) {
            if constexpr (width == 1) {
                const auto* hit = static_cast<const std::byte*>(std::memchr(p + pos, start, span - pos));
                if (!hit) break;
                pos = static_cast<std::size_t>(hit - p);
            } else {
                while (pos < span && load_unit<std::uint16_t>(p, pos) != start) ++pos;
                if (pos >= span) break;
            }
            ensure_needle();
            if (pat_len == 1) return at + pos * width;
            const std::size_t avail = span - pos;
            if (pat_len <= avail) {
                if (load_unit<Unit>(p, pos + pat_len - 1) == pat[pat_len - 1] &&
                    std::memcmp(p + (pos + 1) * width, pat + 1, (pat_len - 1) * width) == 0)
                    return at + pos * width;
            } else if (!has_nul) {
                if ((avail == 1 || std::memcmp(p + (pos + 1) * width, pat + 1, (avail - 1) * width) == 0) &&
                    match_tail<Unit>(m, view, at + span * width, pat + avail, pat_len - avail))
                    return at + pos * width;
            } else {
                return 0; // remaining haystack before NUL is shorter than needle
            }
            ++pos;
        }
        if (has_nul) return 0;
        at += count * width;
    }
}

template<class Unit>
Va string_call(StrOp op, Call& c, VirtualMemory& heap) {
    constexpr Va width = sizeof(Unit);
    auto& m = c.memory;
    const FlatView view = flat_view(m);
    const Va first = c.arg(0);

    if (op == StrOp::memchr) {
        const auto needle = static_cast<std::uint8_t>(c.arg(1));
        const auto count = c.arg(2);
        if (!count) return 0;
        // Keep each read within the current guest page, including a match
        // immediately before a guard page or an uncommitted reservation.
        std::array<std::uint8_t, 512> buffer;
        for (Va offset = 0; offset < count;) {
            Va n = std::min<Va>(count - offset, page_size - ((first + offset) % page_size));
            const auto* p = page_span(view, first + offset, n, fast_read);
            if (!p) {
                n = std::min<Va>(n, buffer.size());
                m.read(first + offset, buffer.data(), n);
                p = reinterpret_cast<const std::byte*>(buffer.data());
            }
            if (auto* match = std::memchr(p, needle, n))
                return first + offset + static_cast<Va>(static_cast<const std::byte*>(match) - p);
            offset += n;
        }
        return 0;
    }

    if (op == StrOp::strspn || op == StrOp::wcsspn || op == StrOp::strcspn ||
        op == StrOp::wcscspn || op == StrOp::strpbrk || op == StrOp::wcspbrk) {
        CharSet<Unit> members;
        members.load(m, view, c.arg(1));
        const bool pointer = op == StrOp::strpbrk || op == StrOp::wcspbrk;
        const bool reject = pointer || op == StrOp::strcspn || op == StrOp::wcscspn;

        // Single-byte delimiter fast path for strcspn / strpbrk (e.g. "\n", "=").
        if constexpr (width == 1) {
            if (reject && members.count <= 1) {
                Va off = 0;
                std::array<std::byte, 256> buf;
                Va step = 64;
                for (;;) {
                    const Va at = first + off;
                    Va n = page_size - at % page_size;
                    const std::byte* p = page_span(view, at, n, fast_read);
                    if (!p) {
                        n = std::min(n, step);
                        m.read(at, buf.data(), n);
                        p = buf.data();
                        step = buf.size();
                    }
                    const auto* nul = static_cast<const std::byte*>(std::memchr(p, 0, n));
                    const auto span = nul ? static_cast<std::size_t>(nul - p) : static_cast<std::size_t>(n);
                    if (members.count == 1) {
                        if (const auto* hit = static_cast<const std::byte*>(std::memchr(p, members.c0, span))) {
                            const auto pos = off + static_cast<Va>(hit - p);
                            return pointer ? first + pos : pos;
                        }
                    }
                    if (nul) return pointer ? 0 : off + span;
                    off += n;
                }
            }
        }

        Va off = 0;
        std::array<std::byte, 256> buf;
        Va step = 64;
        for (;;) {
            const Va at = first + off * width;
            const Va page_units = (page_size - at % page_size) / width;
            if constexpr (width == 2) {
                if (!page_units) {
                    const auto unit = m.read<std::uint16_t>(at);
                    if (!unit) return pointer ? 0 : off;
                    if (members.test(unit) == reject) return pointer ? at : off;
                    ++off;
                    continue;
                }
            }
            Va n = page_units;
            const std::byte* p = page_span(view, at, n * width, fast_read);
            if (!p) {
                n = std::min(n, step / width);
                m.read(at, buf.data(), n * width);
                p = buf.data();
                step = buf.size();
            }
            for (Va i = 0; i < n; ++i) {
                const auto unit = load_unit<Unit>(p, static_cast<std::size_t>(i));
                if (!unit) return pointer ? 0 : off + i;
                if (members.test(unit) == reject) return pointer ? at + i * width : off + i;
            }
            off += n;
        }
    }

    if (op == StrOp::strnlen || op == StrOp::wcsnlen) {
        return fast_length<Unit>(m, view, first, c.arg(1));
    }

    if (op == StrOp::strcmp || op == StrOp::wcscmp || op == StrOp::strncmp || op == StrOp::wcsncmp ||
        op == StrOp::stricmp || op == StrOp::wcsicmp || op == StrOp::strnicmp || op == StrOp::wcsnicmp) {
        const bool insensitive = op == StrOp::stricmp || op == StrOp::wcsicmp ||
                                 op == StrOp::strnicmp || op == StrOp::wcsnicmp;
        const bool counted = op == StrOp::strncmp || op == StrOp::wcsncmp ||
                             op == StrOp::strnicmp || op == StrOp::wcsnicmp;
        const bool unit_order = op == StrOp::strcmp || op == StrOp::wcscmp || op == StrOp::strncmp;
        return fast_compare<Unit>(m, view, first, c.arg(1), counted ? c.arg(2) : ~Va{}, insensitive, unit_order);
    }

    if (op == StrOp::strchr || op == StrOp::strrchr || op == StrOp::wcschr) {
        return fast_chr<Unit>(m, view, first, static_cast<Unit>(c.arg(1)), op == StrOp::strrchr);
    }

    if (op == StrOp::strstr || op == StrOp::wcsstr) {
        return fast_strstr<Unit>(m, view, first, c.arg(1));
    }

    if (op == StrOp::strdup || op == StrOp::wcsdup) {
        if (!first) return 0;
        const auto n = fast_length<Unit>(m, view, first, ~Va{});
        const auto out = heap.allocate((n + 1) * width);
        if (out) transfer(m, out, first, (n + 1) * width);
        return out;
    }

    const auto src = c.arg(1);
    const bool padded = op == StrOp::strncpy || op == StrOp::wcsncpy;
    const auto limit = padded ? c.arg(2) : ~Va{};
    Va off = 0;
    if (op == StrOp::strcat || op == StrOp::wcscat) off = fast_length<Unit>(m, view, first, ~Va{});
    GuestReader reader(m);
    for (Va i = 0; i < limit;) {
        const auto in = src + width * i, out = first + width * (off + i);
        const auto count = std::min({limit - i, (page_size - in % page_size) / width, (page_size - out % page_size) / width});
        // Keep the original forward-copy behavior for overlapping strings
        // and the precise order of faults on split or inaccessible pages.
        const auto* p = count && (out <= in || out - in >= count * width)
            ? page_span(view, in, count * width, fast_read)
            : nullptr;
        if (auto* q = p ? page_span(view, out, count * width, fast_write) : nullptr) {
            Va n;
            if constexpr (width == 1) {
                const auto* nul = static_cast<const std::byte*>(std::memchr(p, 0, count));
                n = nul ? static_cast<Va>(nul - p) : count;
            } else {
                n = find_zero_u16(p, static_cast<std::size_t>(count));
            }
            const bool terminated = n < count;
            std::memmove(q, p, (n + terminated) * width);
            i += n + terminated;
            if (!terminated) continue;
        } else {
            const auto stop = i + std::max<Va>(1, count);
            Unit ch;
            do {
                ch = reader.read<Unit>(src + i * width);
                m.write(first + width * (off + i), ch);
                ++i;
            } while (ch && i < stop);
            if (ch) continue;
        }
        if (padded && i < limit) {
            const Va pad_bytes = (limit - i) * width;
            if (auto* dst_pad = multi_span(view, first + width * i, pad_bytes, fast_write)) {
                std::memset(dst_pad, 0, pad_bytes);
                i = limit;
            } else {
                static constexpr std::array<Unit, 256> zeros{};
                while (i < limit) {
                    const auto n = std::min<Va>(limit - i, zeros.size());
                    m.write(first + width * i, zeros.data(), n * width);
                    i += n;
                }
            }
        }
        break;
    }
    return first;
}

// Keep the checked UCRT entry points separate from the legacy export set.
enum class Op : std::uint8_t { copy, copy_n, append, append_n, copy_memory, move_memory, token, set, set_n };
struct CheckedEntry { Op op; bool wide; };

std::optional<CheckedEntry> checked_name(Name name) {
    if (name.size() < 8 || name.size() > 10 || !name.ends_with("_s")) return std::nullopt;
    switch (name[0]) {
    case 's':
        if (name == "strcpy_s") return CheckedEntry{Op::copy, false};
        if (name == "strncpy_s") return CheckedEntry{Op::copy_n, false};
        if (name == "strcat_s") return CheckedEntry{Op::append, false};
        if (name == "strncat_s") return CheckedEntry{Op::append_n, false};
        if (name == "strtok_s") return CheckedEntry{Op::token, false};
        break;
    case 'w':
        if (name == "wcscpy_s") return CheckedEntry{Op::copy, true};
        if (name == "wcsncpy_s") return CheckedEntry{Op::copy_n, true};
        if (name == "wcscat_s") return CheckedEntry{Op::append, true};
        if (name == "wcsncat_s") return CheckedEntry{Op::append_n, true};
        if (name == "wcstok_s") return CheckedEntry{Op::token, true};
        if (name == "wmemcpy_s") return CheckedEntry{Op::copy_memory, true};
        if (name == "wmemmove_s") return CheckedEntry{Op::move_memory, true};
        break;
    case 'm':
        if (name == "memcpy_s") return CheckedEntry{Op::copy_memory, false};
        if (name == "memmove_s") return CheckedEntry{Op::move_memory, false};
        break;
    case '_':
        if (name == "_strset_s") return CheckedEntry{Op::set, false};
        if (name == "_wcsset_s") return CheckedEntry{Op::set, true};
        if (name == "_strnset_s") return CheckedEntry{Op::set_n, false};
        if (name == "_wcsnset_s") return CheckedEntry{Op::set_n, true};
        break;
    default: break;
    }
    return std::nullopt;
}

constexpr unsigned invalid = 22, range = 34, bad_address = 14, truncated = 80;
constexpr Va truncate_count = ~Va{}, rsize_max = truncate_count >> 1;

// Multi-store operations can end on a page with different permissions.
// Validate the bytes that will change, without probing unused capacity.
void check_split_write(Memory& m, FlatView view, Va dst, Va bytes) {
    if (bytes > page_size - dst % page_size && !multi_span(view, dst, bytes, fast_write))
        m.check_write(dst, bytes);
}

// src == 0 requests the full destination reset required by memcpy_s.
// Keep scratch independent of guest sizes and preserve overlap across blocks.
void transfer(Memory& m, Va dst, Va src, Va bytes) {
    if (!bytes) return;
    const FlatView view = flat_view(m);
    if (auto* out = multi_span(view, dst, bytes, fast_write)) {
        if (!src) { std::memset(out, 0, bytes); return; }
        if (const auto* in = multi_span(view, src, bytes, fast_read)) {
            std::memmove(out, in, bytes);
            return;
        }
    }
    std::array<std::uint8_t, page_size> block;
    if (!src) block.fill(0);
    const bool backwards = src && dst > src && dst - src < bytes;
    for (Va done = 0; done < bytes;) {
        const auto n = std::min<Va>(bytes - done, block.size());
        const auto offset = backwards ? bytes - done - n : done;
        if (src) m.read(src + offset, block.data(), n);
        m.write(dst + offset, block.data(), n);
        done += n;
    }
}

unsigned checked_memory(Call& c, Op op, Va width) {
    const Va dst = c.arg(0), capacity = c.arg(1), src = c.arg(2), count = c.arg(3);
    if (!count) return 0;
    if (!dst || capacity > rsize_max) return invalid;
    // Validate in elements before scaling a possibly enormous wide count.
    const unsigned error = !src ? invalid : count > capacity ? range : 0;
    if (error && op == Op::move_memory) return error;
    const Va bytes = (error ? capacity : count) * width;
    check_split_write(c.memory, flat_view(c.memory), dst, bytes);
    transfer(c.memory, dst, error ? 0 : src, bytes);
    return error;
}

template<class Unit>
unsigned checked_text(Call& c, Op op) {
    constexpr Va width = sizeof(Unit);
    auto& m = c.memory;
    const FlatView view = flat_view(m);
    const Va dst = c.arg(0), capacity = c.arg(1), arg = c.arg(2);
    const bool counted = op == Op::copy_n || op == Op::append_n || op == Op::set_n;
    const Va count = counted ? c.arg(3) : truncate_count;
    if (!count && !dst && !capacity) return 0;
    if (!dst || !capacity || capacity > rsize_max) return invalid;
    auto reset = [&](unsigned error) {
        m.write(dst, Unit{});
        return error;
    };

    const bool setting = op == Op::set || op == Op::set_n;
    if (!setting && count && !arg) return reset(invalid);
    const bool append = op == Op::append || op == Op::append_n;
    const Va length = append || setting ? fast_length<Unit>(m, view, dst, capacity) : 0;
    if (length == capacity) return reset(invalid);
    if (setting) {
        if (counted && count > capacity) return reset(invalid);
        const auto n = std::min(length, count);
        const auto fill_unit = static_cast<Unit>(arg);
        check_split_write(m, view, dst, n * width);
        if constexpr (width == 1) {
            if (auto* out = multi_span(view, dst, n, fast_write)) {
                std::memset(out, fill_unit, n);
                return 0;
            }
        }
        std::array<Unit, 256> chunk;
        const auto chunk_n = std::min<Va>(n, chunk.size());
        std::fill_n(chunk.begin(), chunk_n, fill_unit);
        for (Va done = 0; done < n;) {
            const auto part = std::min<Va>(n - done, chunk.size());
            m.write(dst + done * width, chunk.data(), part * width);
            done += part;
        }
        return 0;
    }
    if (append && !count) return 0;

    const auto room = capacity - length;
    const auto target = dst + length * width;
    if (arg <= target && target - arg <= std::min(room, count) * width &&
        target - arg <= fast_length<Unit>(m, view, arg, std::min(room, count)) * width) {
        // The copy runs forward, so a source that overlaps it repeats.
        for (Va i = 0; i < room; ++i) {
            const auto unit = i < count ? m.read<Unit>(arg + i * width) : Unit{};
            m.write(target + i * width, unit);
            if (!unit) return 0;
        }
        if (count != truncate_count || !counted) return reset(range);
        m.write(dst + (capacity - 1) * width, Unit{});
        return truncated;
    }

    // Inspect at most the available space, including the slot for the NUL.
    // A finite count may end at an unreadable page without a terminator.
    auto n = fast_length<Unit>(m, view, arg, std::min(room, count));
    const bool shortened = n == room;
    const auto out = target;
    if (shortened) {
        if (!counted || count != truncate_count) {
            // Only the first element is cleared after the copy has failed.
            check_split_write(m, view, dst, capacity * width);
            transfer(m, out, arg, room * width);
            return reset(range);
        }
        --n;
    }
    check_split_write(m, view, out, (n + 1) * width);
    transfer(m, out, arg, n * width);
    m.write(out + n * width, Unit{});
    return shortened ? truncated : 0;
}

// nullopt denotes an invalid call. A zero guest pointer with a valid
// context instead means the input is exhausted and leaves errno alone.
template<class Unit>
std::optional<Va> next_token(Call& c) {
    constexpr Va width = sizeof(Unit);
    auto& m = c.memory;
    const FlatView view = flat_view(m);
    const Va input = c.arg(0), delimiters = c.arg(1), context = c.arg(2);
    if (!delimiters || !context) return std::nullopt;
    Va p = input ? input : m.read<Va>(context);
    if (!p) return std::nullopt;
    CharSet<Unit> members;
    members.load(m, view, delimiters);

    auto scan = [&](bool want_member) -> Unit {
        std::array<std::byte, 128> buf;
        for (;;) {
            const Va page_units = (page_size - p % page_size) / width;
            if constexpr (width == 2) {
                if (!page_units) {
                    const auto u = m.read<std::uint16_t>(p);
                    if (!u || members.test(u) != want_member) return u;
                    p += 2;
                    continue;
                }
            }
            Va n = page_units;
            const std::byte* span = page_span(view, p, n * width, fast_read);
            if (!span) {
                n = std::min<Va>(n, buf.size() / width);
                m.read(p, buf.data(), n * width);
                span = buf.data();
            }
            for (Va i = 0; i < n; ++i) {
                const auto u = load_unit<Unit>(span, static_cast<std::size_t>(i));
                if (!u || members.test(u) != want_member) {
                    p += i * width;
                    return u;
                }
            }
            p += n * width;
        }
    };

    // Note: NUL is never in `members`, so `scan(true)` stops on NUL or first non-delimiter.
    auto unit = scan(true);
    const Va start = p;
    if (unit) unit = scan(false);
    m.check_write(context, sizeof(Va));
    if (unit) {
        m.write(p, Unit{});
        p += width;
    }
    m.write(context, p);
    return p == start ? 0 : start;
}
} // namespace

bool string_export(Name name) {
    return lookup_string(name) != StrOp::none;
}

std::optional<Va> strings(Name name, Call& c, VirtualMemory& heap) {
    const auto op = lookup_string(name);
    if (op == StrOp::none) return std::nullopt;
    const bool wide = name.starts_with("wcs") || name.starts_with("_wcs");
    return wide ? string_call<std::uint16_t>(op, c, heap) : string_call<std::uint8_t>(op, c, heap);
}

bool checked_string_export(Name name) {
    return checked_name(name).has_value();
}

std::optional<Va> checked_strings(Name name, Call& c, Streams& streams, Va teb) {
    const auto entry = checked_name(name);
    if (!entry) return std::nullopt;
    const auto op = entry->op;
    const bool wide = entry->wide;
    unsigned error;
    try {
        if (op == Op::token) {
            const auto token = wide ? next_token<std::uint16_t>(c) : next_token<std::uint8_t>(c);
            if (token) return token;
            error = invalid;
        } else if (op == Op::copy_memory || op == Op::move_memory) {
            error = checked_memory(c, op, wide ? 2 : 1);
        } else {
            error = wide ? checked_text<std::uint16_t>(c, op) : checked_text<std::uint8_t>(c, op);
        }
    } catch (const MemoryFault&) { error = bad_address; }
    if (error && error != truncated) c.memory.write(*streams.dispatch("_errno", c, teb), error);
    return op == Op::token ? 0 : error;
}
} // namespace transmute::win64::crt
