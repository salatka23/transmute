#include "win64/runtime/text.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/code_pages.hpp"
#include "win64/runtime/collation.hpp"
#include "win64/runtime/darwin_framework.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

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

// Terminated strings stop at the current guest page until we know the
// next page is needed. A split UTF-16 unit is checked as one operand.
template<class T, std::size_t StackCap = 1024>
struct UtfInput {
    std::array<T, StackCap> local;
    std::basic_string<T> large;

    // Borrow only for operations which finish reading before any guest
    // store. A counted input must be completely accessible, even if an
    // early difference would decide an ordinal comparison.
    std::basic_string_view<T> view(Memory& memory, Va src, int n,
                                   std::size_t limit = max_length, bool include_nul = true) {
        if (src % alignof(T) == 0) {
            if (n >= 0) {
                const auto count = static_cast<std::size_t>(n);
                if (auto* p = direct_span(memory, src, count * sizeof(T), fast_read))
                    return {reinterpret_cast<const T*>(p), count};
            } else {
                const T* first = nullptr;
                for (std::size_t done = 0; done < limit;) {
                    const auto cur = src + done * sizeof(T);
                    const auto count = std::min<std::size_t>(limit - done, (page_size - cur % page_size) / sizeof(T));
                    const auto* p = reinterpret_cast<const T*>(direct_span(memory, cur, count * sizeof(T), fast_read));
                    if (!p) break;
                    if (!done) first = p;
                    if (const auto* end = std::char_traits<T>::find(p, count, T{}))
                        return {first, done + static_cast<std::size_t>(end - p) + include_nul};
                    done += count;
                }
            }
        }
        return read(memory, src, n, limit, include_nul);
    }

    std::basic_string_view<T> read(Memory& memory, Va src, int n,
                                   std::size_t limit = max_length, bool include_nul = true) {
        if (n >= 0) {
            const auto count = static_cast<std::size_t>(n);
            if (count > local.size()) large.resize(count);
            T* data = large.empty() ? local.data() : large.data();
            if (count) memory.read(src, data, count * sizeof(T));
            return {data, count};
        }
        std::size_t total = 0;
        bool spilled = false;
        while (total < limit) {
            const auto cur = src + total * sizeof(T);
            const auto left = (page_size - cur % page_size) / sizeof(T);
            const auto step = std::max<std::size_t>(1, left);
            if (!spilled) {
                const auto room = std::min<std::size_t>(local.size() - total, limit - total);
                const auto cap = total == 0 ? std::min<std::size_t>(room, 128) : room;
                const auto count = std::min(cap, step);
                memory.read(cur, local.data() + total, count * sizeof(T));
                if (const auto* end = std::char_traits<T>::find(local.data() + total, count, T{})) {
                    const auto used = total + static_cast<std::size_t>(end - (local.data() + total)) + (include_nul ? 1u : 0u);
                    return {local.data(), used};
                }
                total += count;
                if (total == local.size() && total < limit) {
                    large.assign(local.data(), local.size());
                    spilled = true;
                }
            } else {
                const auto count = std::min<std::size_t>({local.size(), limit - total, step});
                memory.read(cur, local.data(), count * sizeof(T));
                if (const auto* end = std::char_traits<T>::find(local.data(), count, T{})) {
                    const auto used = static_cast<std::size_t>(end - local.data()) + (include_nul ? 1u : 0u);
                    large.append(local.data(), used);
                    return large;
                }
                large.append(local.data(), count);
                total += count;
            }
        }
        throw std::runtime_error("unterminated guest string");
    }
};

template<class T>
bool ascii(std::basic_string_view<T> text) {
    constexpr std::uint64_t mask = sizeof(T) == 1 ? 0x8080808080808080ULL : 0xff80ff80ff80ff80ULL;
    constexpr auto units = sizeof(mask) / sizeof(T);
    const T* p = text.data();
    std::size_t n = text.size();
#if defined(__aarch64__)
    while (n >= 32 / sizeof(T)) {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(p);
        const auto merged = vorrq_u8(vld1q_u8(bytes), vld1q_u8(bytes + 16));
        if constexpr (sizeof(T) == 1) {
            if (vmaxvq_u8(merged) >= 128) return false;
        } else {
            if (vmaxvq_u16(vreinterpretq_u16_u8(merged)) >= 128) return false;
        }
        p += 32 / sizeof(T);
        n -= 32 / sizeof(T);
    }
#else
    while (n >= 4 * units) {
        std::uint64_t w[4];
        std::memcpy(w, p, sizeof(w));
        if ((w[0] | w[1] | w[2] | w[3]) & mask) return false;
        p += 4 * units;
        n -= 4 * units;
    }
#endif
    while (n >= units) {
        std::uint64_t word;
        std::memcpy(&word, p, sizeof(word));
        if (word & mask) return false;
        p += units;
        n -= units;
    }
    for (std::size_t i = 0; i < n; ++i)
        if (static_cast<unsigned>(p[i]) >= 128) return false;
    return true;
}

// The required capacity is bounded by the input length, even when the
// caller passes a very large buffer. No need to initialize unused units.
template<class T>
struct UtfOutput {
    std::array<T, 1024> local;
    std::unique_ptr<T[]> large;

    T* buffer(std::size_t count) {
        if (count <= local.size()) return local.data();
        large.reset(new T[count]);
        return large.get();
    }
};

template<class Out, class In>
Va ascii_output(Call& c, Va dst, int capacity, std::basic_string_view<In> text) {
    if (!capacity) return text.size();
    const auto count = std::min<std::size_t>(static_cast<std::size_t>(capacity), text.size());
    // Stage the entire result, including for overlapping or aliased views.
    // A checked destination that faults must not receive a partial store.
    UtfOutput<Out> output;
    Out* data = output.buffer(count);
    std::size_t i = 0;
#if defined(__aarch64__)
    for (; i + 16 <= count; i += 16) {
        auto* out = reinterpret_cast<std::uint8_t*>(data + i);
        const auto* in = reinterpret_cast<const std::uint8_t*>(text.data() + i);
        if constexpr (sizeof(In) == 1) {
            const auto v = vld1q_u8(in);
            vst1q_u8(out, vreinterpretq_u8_u16(vmovl_u8(vget_low_u8(v))));
            vst1q_u8(out + 16, vreinterpretq_u8_u16(vmovl_high_u8(v)));
        } else {
            vst1q_u8(out, vuzp1q_u8(vld1q_u8(in), vld1q_u8(in + 16)));
        }
    }
#endif
    for (; i < count; ++i) data[i] = static_cast<Out>(static_cast<unsigned char>(text[i]));
    c.memory.write(dst, data, count * sizeof(Out));
    if (count == text.size()) return count;
    c.error(122);
    return 0;
}

// Single-pass UTF-8 -> UTF-16 decoder into a stack buffer (no heap allocation
// for outputs up to 1024 code units or size-only queries, and no exception
// unwinding on invalid sequences).
Va convert_utf8_to_utf16(Call& c, Va dst, int capacity, std::string_view bytes, bool strict) {
    if (ascii(bytes)) return ascii_output<char16_t>(c, dst, capacity, bytes);

    const std::size_t cap = std::min<std::size_t>(capacity, bytes.size());
    UtfOutput<char16_t> output;
    auto* out = output.buffer(cap);
    std::size_t total = 0;

    auto emit = [&](char16_t ch) {
        if (total < cap) out[total] = ch;
        ++total;
    };

    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::size_t len = bytes.size();
    for (std::size_t pos = 0; pos < len;) {
        const unsigned first = p[pos];
        if (first < 0x80) {
            emit(static_cast<char16_t>(first));
            ++pos;
            continue;
        }
        const unsigned n = first < 0xc2 || first > 0xf4 ? 0u : first < 0xe0 ? 2u : first < 0xf0 ? 3u : 4u;
        unsigned i = 1;
        while (i < n && pos + i < len) {
            const unsigned b = p[pos + i];
            if ((b & 0xc0u) != 0x80u) break;
            if (i == 1 && ((first == 0xe0 && b < 0xa0) || (first == 0xed && b > 0x9f) ||
                           (first == 0xf0 && b < 0x90) || (first == 0xf4 && b > 0x8f))) break;
            ++i;
        }
        if (i == n && n != 0) {
            if (n == 2) {
                emit(static_cast<char16_t>(((first & 0x1fu) << 6) | (p[pos + 1] & 0x3fu)));
            } else if (n == 3) {
                emit(static_cast<char16_t>(((first & 0x0fu) << 12) | ((p[pos + 1] & 0x3fu) << 6) |
                                           (p[pos + 2] & 0x3fu)));
            } else {
                const std::uint32_t cp = (((first & 0x07u) << 18) | ((p[pos + 1] & 0x3fu) << 12) |
                                          ((p[pos + 2] & 0x3fu) << 6) | (p[pos + 3] & 0x3fu)) - 0x10000u;
                emit(static_cast<char16_t>(0xd800u | (cp >> 10)));
                emit(static_cast<char16_t>(0xdc00u | (cp & 0x3ffu)));
            }
            pos += n;
        } else {
            if (strict) {
                c.error(1113);
                return 0;
            }
            emit(u'\ufffd');
            pos += i;
        }
    }

    if (!cap) return total;
    const std::size_t written = std::min(total, cap);
    if (written) c.memory.write(dst, out, written * sizeof(char16_t));
    if (total > cap) {
        c.error(122);
        return 0;
    }
    return total;
}

// Single-pass UTF-16 -> UTF-8 encoder into a stack buffer. Tracks whole
// codepoint truncation boundaries inline without std::function or a second pass.
Va convert_utf16_to_utf8(Call& c, Va dst, int capacity, std::u16string_view text, bool strict) {
    if (ascii(text)) return ascii_output<char>(c, dst, capacity, text);

    const std::size_t cap = std::min<std::size_t>(capacity, text.size() * 3);
    UtfOutput<char> output;
    auto* out = output.buffer(cap);
    std::size_t total = 0, whole = 0;

    auto emit_seq = [&](const char* seq, std::size_t n) {
        if (total + n <= cap) {
            std::memcpy(out + total, seq, n);
            whole = total + n;
        }
        total += n;
    };

    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t cp = text[i];
        if (cp < 0x80) {
            const char b = static_cast<char>(cp);
            emit_seq(&b, 1);
            continue;
        }
        if (cp >= 0xd800 && cp <= 0xdfff) {
            if (cp <= 0xdbff && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
                cp = 0x10000u + ((cp - 0xd800u) << 10) + (text[++i] - 0xdc00u);
            } else {
                if (strict) {
                    c.error(1113);
                    return 0;
                }
                cp = 0xfffdu;
            }
        }
        char buf[4];
        if (cp <= 0x7ffu) {
            buf[0] = static_cast<char>(0xc0u | (cp >> 6));
            buf[1] = static_cast<char>(0x80u | (cp & 0x3fu));
            emit_seq(buf, 2);
        } else if (cp <= 0xffffu) {
            buf[0] = static_cast<char>(0xe0u | (cp >> 12));
            buf[1] = static_cast<char>(0x80u | ((cp >> 6) & 0x3fu));
            buf[2] = static_cast<char>(0x80u | (cp & 0x3fu));
            emit_seq(buf, 3);
        } else {
            buf[0] = static_cast<char>(0xf0u | (cp >> 18));
            buf[1] = static_cast<char>(0x80u | ((cp >> 12) & 0x3fu));
            buf[2] = static_cast<char>(0x80u | ((cp >> 6) & 0x3fu));
            buf[3] = static_cast<char>(0x80u | (cp & 0x3fu));
            emit_seq(buf, 4);
        }
    }

    if (!cap) return total;
    if (total > cap) {
        if (whole) c.memory.write(dst, out, whole);
        c.error(122);
        return 0;
    }
    if (total) c.memory.write(dst, out, total);
    return total;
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
// Single-pass inline decoding without inner heap allocations per codepoint.
std::u16string decode_lossy(std::string_view bytes) {
    std::u16string out;
    if (ascii(bytes)) {
        out.resize(bytes.size());
        for (std::size_t i = 0; i < bytes.size(); ++i)
            out[i] = static_cast<unsigned char>(bytes[i]);
        return out;
    }
    out.reserve(bytes.size());
    const auto* p = reinterpret_cast<const unsigned char*>(bytes.data());
    const std::size_t len = bytes.size();
    for (std::size_t pos = 0; pos < len;) {
        const unsigned first = p[pos];
        if (first < 0x80) { out.push_back(static_cast<char16_t>(first)); ++pos; continue; }
        const unsigned n = first < 0xc2 || first > 0xf4 ? 0u : first < 0xe0 ? 2u : first < 0xf0 ? 3u : 4u;
        unsigned i = 1;
        while (i < n && pos + i < len) {
            const unsigned b = p[pos + i];
            if ((b & 0xc0u) != 0x80u) break;
            if (i == 1 && ((first == 0xe0 && b < 0xa0) || (first == 0xed && b > 0x9f) ||
                           (first == 0xf0 && b < 0x90) || (first == 0xf4 && b > 0x8f))) break;
            ++i;
        }
        if (i == n && n != 0) {
            if (n == 2) {
                out.push_back(static_cast<char16_t>(((first & 0x1fu) << 6) | (p[pos + 1] & 0x3fu)));
            } else if (n == 3) {
                out.push_back(static_cast<char16_t>(((first & 0x0fu) << 12) | ((p[pos + 1] & 0x3fu) << 6) |
                                                    (p[pos + 2] & 0x3fu)));
            } else {
                const std::uint32_t cp = (((first & 0x07u) << 18) | ((p[pos + 1] & 0x3fu) << 12) |
                                          ((p[pos + 2] & 0x3fu) << 6) | (p[pos + 3] & 0x3fu)) - 0x10000u;
                out.push_back(static_cast<char16_t>(0xd800u | (cp >> 10)));
                out.push_back(static_cast<char16_t>(0xdc00u | (cp & 0x3ffu)));
            }
            pos += n;
        } else {
            out.push_back(u'\ufffd');
            pos += i;
        }
    }
    return out;
}

std::string encode_lossy(std::u16string_view text) {
    std::string out;
    if (ascii(text)) {
        out.resize(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) out[i] = static_cast<char>(text[i]);
        return out;
    }
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::uint32_t cp = text[i];
        if (cp < 0x80) { out.push_back(static_cast<char>(cp)); continue; }
        if (cp >= 0xd800 && cp <= 0xdfff) {
            if (cp <= 0xdbff && i + 1 < text.size() && text[i + 1] >= 0xdc00 && text[i + 1] <= 0xdfff) {
                cp = 0x10000u + ((cp - 0xd800u) << 10) + (text[++i] - 0xdc00u);
            } else {
                cp = 0xfffdu;
            }
        }
        if (cp <= 0x7ffu) {
            out.push_back(static_cast<char>(0xc0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
        } else if (cp <= 0xffffu) {
            out.push_back(static_cast<char>(0xe0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
        } else {
            out.push_back(static_cast<char>(0xf0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3fu)));
        }
    }
    return out;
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
    const auto column = type == 4 ? 2 : type-1;

    auto emit_types = [&](std::u16string_view view) {
        std::array<std::uint16_t, 512> local;
        std::vector<std::uint16_t> large;
        std::uint16_t* out = local.data();
        if (view.size() > local.size()) {
            large.resize(view.size());
            out = large.data();
        }
        for (std::size_t i = 0; i < view.size(); ++i) {
            const char16_t ch = view[i];
            out[i] = character_types[type_pages[type_index[ch >> 8]][ch & 255]][column];
        }
        c.memory.write(dst, out, view.size() * 2);
    };

    if (name.ends_with('W')) {
        UtfInput<char16_t, 512> captured;
        emit_types(captured.read(c.memory, src, n));
    } else {
        UtfInput<char, 512> captured;
        const auto bytes = captured.read(c.memory, src, n);
        if (ascii(bytes)) {
            std::array<std::uint16_t, 512> local;
            std::vector<std::uint16_t> large;
            std::uint16_t* out = local.data();
            if (bytes.size() > local.size()) {
                large.resize(bytes.size());
                out = large.data();
            }
            const auto& page0 = type_pages[type_index[0]];
            for (std::size_t i = 0; i < bytes.size(); ++i)
                out[i] = character_types[page0[static_cast<unsigned char>(bytes[i])]][column];
            c.memory.write(dst, out, bytes.size() * 2);
        } else {
            const auto text = decode_lossy(bytes); // guest locale and system ACP are UTF-8
            emit_types(text);
        }
    }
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
            const auto text = captured.view(c.memory, src, n);
            return convert_utf8_to_utf16(c, dst, capacity, text, (flags & strict) != 0);
        }
        bool exact{};
        const auto out = page->decode(input<char>(c,src,n),exact);
        return exact || !(flags & strict) ? output(c,dst,capacity,out) : fail(1113);
    }
    if (!page) {
        UtfInput<char16_t> captured;
        auto text = captured.view(c.memory, src, n);
        // Read the input before fetching the last stack argument. Its
        // destination may alias the input, even through a second mapping.
        if (const auto used = c.arg(7)) {
            if (text.data() != captured.local.data() && text.data() != captured.large.data())
                text = captured.read(c.memory, src, static_cast<int>(text.size()));
            c.memory.write<unsigned>(used, 0);
        }
        return convert_utf16_to_utf8(c, dst, capacity, text, (flags & strict) != 0);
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

inline char16_t fast_upper(char16_t ch) {
    if (ch <= 127) return ch >= u'a' && ch <= u'z' ? static_cast<char16_t>(ch - 32) : ch;
    return Text::change_case(ch, true);
}

// Skip equal blocks without comparing the byte order of UTF-16. For a
// mismatch the scalar path still decides the order and applies ICU casing.
int ordinal(std::u16string_view a, std::u16string_view b, bool ignore_case) {
    const std::size_t common = std::min(a.size(), b.size());
    std::size_t i = 0;
#if defined(__aarch64__)
    auto ascii_upper = [](uint16x8_t v) {
        const auto letters = vcleq_u16(vsubq_u16(v, vdupq_n_u16('a')), vdupq_n_u16('z' - 'a'));
        return vsubq_u16(v, vandq_u16(letters, vdupq_n_u16(32)));
    };
    for (; i + 8 <= common; i += 8) {
        auto x = vreinterpretq_u16_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(a.data() + i)));
        auto y = vreinterpretq_u16_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(b.data() + i)));
        if (ignore_case) {
            x = ascii_upper(x);
            y = ascii_upper(y);
        }
        if (!vminvq_u16(vceqq_u16(x, y))) break;
    }
#else
    if (!ignore_case) return a.compare(b);
    for (; i + 8 <= common; i += 8)
        if (std::memcmp(a.data() + i, b.data() + i, 16)) break;
#endif
    for (; i < common; ++i) {
        auto x = a[i], y = b[i];
        if (x == y) continue;
        if (ignore_case) {
            x = fast_upper(x);
            y = fast_upper(y);
        }
        if (x != y) return int(x) - int(y);
    }
    return (a.size() > b.size()) - (a.size() < b.size());
}

inline char16_t fast_change_case(char16_t ch, bool upper) {
    if (ch <= 127) {
        if (upper) return ch >= u'a' && ch <= u'z' ? static_cast<char16_t>(ch - 32) : ch;
        return ch >= u'A' && ch <= u'Z' ? static_cast<char16_t>(ch + 32) : ch;
    }
    return Text::change_case(ch, upper);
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
            const std::uint32_t cmp_flags = name.starts_with("lstrcmpi") ? collation::ignore_case : 0u;
            if (wide) {
                UtfInput<char16_t, 512> ca, cb;
                const auto a = ca.read(c.memory, dst, -1, unlimited, false);
                const auto b = cb.read(c.memory, src, -1, unlimited, false);
                const auto order = collation::compare(a, b, cmp_flags, "en-US");
                return static_cast<unsigned>((order > 0) - (order < 0));
            }
            UtfInput<char, 512> na, nb;
            const auto sa = na.read(c.memory, dst, -1, unlimited, false);
            const auto sb = nb.read(c.memory, src, -1, unlimited, false);
            std::array<char16_t, 512> wa, wb;
            std::u16string la, lb;
            auto widen = [](std::string_view s, std::array<char16_t, 512>& buf, std::u16string& big) -> std::u16string_view {
                if (s.size() <= buf.size() && ascii(s)) {
                    for (std::size_t i = 0; i < s.size(); ++i) buf[i] = static_cast<unsigned char>(s[i]);
                    return {buf.data(), s.size()};
                }
                big = utf16(s);
                return big;
            };
            const auto order = collation::compare(widen(sa, wa, la), widen(sb, wb, lb), cmp_flags, "en-US");
            return static_cast<unsigned>((order > 0) - (order < 0));
        }
        if (!src || !dst) return 0;
        const int n=name.starts_with("lstrcpyn") ? static_cast<int>(c.arg(2)) : int(max_length);
        if (n<=0) return dst;
        const auto unit=wide ? 2 : 1;
        std::size_t pos = 0;
        if (name.starts_with("lstrcat")) {
            if (wide) {
                UtfInput<char16_t, 512> cur;
                pos = cur.read(c.memory, dst, -1, 32768, false).size();
            } else {
                UtfInput<char, 512> cur;
                pos = cur.read(c.memory, dst, -1, 32768, false).size();
            }
        }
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
        const auto p0 = c.arg(0), p2 = c.arg(2);
        const auto n0 = static_cast<int>(c.arg(1)), n2 = static_cast<int>(c.arg(3));
        if (!p0 || !p2 || n0 > int(max_length) || n2 > int(max_length)) { c.error(87); return 0; }
        UtfInput<char16_t, 512> ca, cb;
        const auto a = ca.view(c.memory, p0, n0, n0 < 0 ? 32768u : max_length, false);
        const auto b = cb.view(c.memory, p2, n2, n2 < 0 ? 32768u : max_length, false);
        const int cmp = ordinal(a, b, static_cast<unsigned>(c.arg(4)) != 0);
        return 2 + (cmp > 0) - (cmp < 0);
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
        UtfInput<char16_t, 512> src_buf, val_buf;
        auto source = src_buf.read(c.memory, c.arg(1), source_count, source_count < 0 ? 32768u : max_length, false);
        auto value = val_buf.read(c.memory, c.arg(3), value_count, value_count < 0 ? 32768u : max_length, false);
        std::array<char16_t, 512> src_up, val_up;
        std::u16string src_big, val_big;
        if (static_cast<unsigned>(c.arg(5))) {
            auto up = [](std::u16string_view in, std::array<char16_t, 512>& loc, std::u16string& big) -> std::u16string_view {
                char16_t* dst = loc.data();
                if (in.size() > loc.size()) { big.resize(in.size()); dst = big.data(); }
                for (std::size_t i = 0; i < in.size(); ++i) dst[i] = fast_upper(in[i]);
                return {dst, in.size()};
            };
            source = up(source, src_up, src_big);
            value = up(value, val_up, val_big);
        }
        c.error(0);
        std::size_t at=std::u16string_view::npos;
        if (value.size() <= source.size()) {
            if (flags==starts) at=source.starts_with(value) ? 0 : at;
            else if (flags==ends) at=source.ends_with(value) ? source.size()-value.size() : at;
            else if (flags==from_start) at=source.find(value);
            else at=source.rfind(value);
        }
        return at==std::u16string_view::npos ? Va{UINT32_MAX} : Va{at};
    }
    if (name == "CharUpperW" || name == "CharLowerW" || name == "CharUpperBuffW" || name == "CharLowerBuffW") {
        const auto p = c.arg(0);
        const bool upper = name[4] == 'U', counted = name.ends_with("BuffW");
        if (!counted && p <= 65535) return change_case(static_cast<char16_t>(p), upper);
        std::array<char16_t, 512> chunk;
        if (counted) {
            const auto n = static_cast<unsigned>(c.arg(1));
            for (Va done = 0; done < n;) {
                const auto step = std::min<std::size_t>(chunk.size(), n - done);
                c.memory.read(p + 2 * done, chunk.data(), step * 2);
                for (std::size_t i = 0; i < step; ++i) chunk[i] = fast_change_case(chunk[i], upper);
                c.memory.write(p + 2 * done, chunk.data(), step * 2);
                done += step;
            }
            return n;
        }
        Va at = p;
        for (std::size_t total = 0; total < max_length;) {
            const auto left = (page_size - at % page_size) / 2;
            const auto step = std::min({chunk.size(), max_length - total, std::max<std::size_t>(1, left)});
            c.memory.read(at, chunk.data(), step * 2);
            const auto* end = std::char_traits<char16_t>::find(chunk.data(), step, 0);
            const std::size_t len = end ? static_cast<std::size_t>(end - chunk.data()) : step;
            if (len) {
                for (std::size_t i = 0; i < len; ++i) chunk[i] = fast_change_case(chunk[i], upper);
                c.memory.write(at, chunk.data(), len * 2);
            }
            if (end) return p;
            at += step * 2;
            total += step;
        }
        throw std::runtime_error("unterminated guest string");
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
