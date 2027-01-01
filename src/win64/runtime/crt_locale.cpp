#include "win64/runtime/crt_locale.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace transmute::win64::crt {
namespace {

enum Category : unsigned { all, collate, ctype, monetary, numeric, time, count };
enum class Profile { c, en_us };
using Settings = std::array<Profile, count>;
constexpr std::array<std::string_view, count> categories{
    "LC_ALL", "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME"
};
constexpr std::string_view english = "English_United States.65001";
constexpr unsigned local_mode = 1, shared_mode = 2;

// crt_extra.cpp owns mbrtowc, mbrlen, wcrtomb, the collation functions and
// wctob/btowc; this file converts whole strings.
bool restartable(std::string_view name) { return name == "mbsrtowcs"; }

bool conversion(std::string_view name) {
    return name == "mbstowcs" || name == "wcstombs" || name == "mbstowcs_s" || name == "wcstombs_s" ||
           name == "mbtowc" || name == "mblen" || name == "wctomb" || name == "wctomb_s" || restartable(name);
}

struct ConversionError { unsigned code; };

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

// Zero-allocation decoded scalar for single-character operations.
struct DecodedBytes {
    char16_t words[2]{};
    unsigned word_count{};
    unsigned byte_count{};
};

struct EncodedWords {
    char bytes[4]{};
    unsigned byte_count{};
    unsigned word_count{};
};

// Inspect just one source character. A counted conversion may stop exactly
// at the last accessible byte of a page, with no trailing NUL in that page.
DecodedBytes decode_one_bytes(Memory& memory, FlatView view, Va address, Va available, bool unicode) {
    if (!available) throw ConversionError{42};
    const auto rem = page_size - address % page_size;
    const auto* direct = page_read_span(view, address, std::min<Va>(available, rem));
    const auto lead = direct ? std::to_integer<std::uint8_t>(direct[0]) : memory.read<std::uint8_t>(address);
    if (!unicode || lead < 0x80) return {{static_cast<char16_t>(lead), 0}, 1, 1};
    if (lead < 0xc2 || lead >= 0xf5) throw ConversionError{42};
    const unsigned size = lead < 0xe0 ? 2u : lead < 0xf0 ? 3u : 4u;
    if (available < size) throw ConversionError{42};
    std::uint8_t b[4]{lead, 0, 0, 0};
    if (direct && rem >= size) {
        for (unsigned i = 1; i < size; ++i) {
            b[i] = std::to_integer<std::uint8_t>(direct[i]);
            if ((b[i] & 0xc0u) != 0x80u) throw ConversionError{42};
        }
    } else {
        for (unsigned i = 1; i < size; ++i) {
            b[i] = memory.read<std::uint8_t>(address + i);
            if ((b[i] & 0xc0u) != 0x80u) throw ConversionError{42};
        }
    }
    if (size == 2) {
        const auto cp = static_cast<char16_t>(((b[0] & 0x1fu) << 6) | (b[1] & 0x3fu));
        return {{cp, 0}, 1, 2};
    }
    if (size == 3) {
        if ((b[0] == 0xe0 && b[1] < 0xa0) || (b[0] == 0xed && b[1] >= 0xa0)) throw ConversionError{42};
        const auto cp = static_cast<char16_t>(((b[0] & 0x0fu) << 12) | ((b[1] & 0x3fu) << 6) | (b[2] & 0x3fu));
        return {{cp, 0}, 1, 3};
    }
    if ((b[0] == 0xf0 && b[1] < 0x90) || (b[0] == 0xf4 && b[1] >= 0x90)) throw ConversionError{42};
    const std::uint32_t cp = (((b[0] & 0x07u) << 18) | ((b[1] & 0x3fu) << 12) |
                              ((b[2] & 0x3fu) << 6) | (b[3] & 0x3fu)) - 0x10000u;
    return {{static_cast<char16_t>(0xd800u | (cp >> 10)), static_cast<char16_t>(0xdc00u | (cp & 0x3ffu))}, 2, 4};
}

EncodedWords encode_one_word(char16_t lead, char16_t trail, bool has_trail, bool unicode) {
    if (!unicode) {
        // The guest C locale is single byte. It widens each unsigned byte
        // directly and cannot encode UTF-16 code units outside that range.
        if (lead > 0xff) throw ConversionError{42};
        return {{static_cast<char>(lead), 0, 0, 0}, 1, 1};
    }
    if (lead < 0x80) return {{static_cast<char>(lead), 0, 0, 0}, 1, 1};
    if (lead < 0x800) {
        return {{static_cast<char>(0xc0u | (lead >> 6)), static_cast<char>(0x80u | (lead & 0x3fu)), 0, 0}, 2, 1};
    }
    if (lead >= 0xd800 && lead <= 0xdbff) {
        if (!has_trail || trail < 0xdc00 || trail > 0xdfff) throw ConversionError{42};
        const std::uint32_t cp = 0x10000u + ((static_cast<std::uint32_t>(lead - 0xd800u)) << 10) + (trail - 0xdc00u);
        return {{static_cast<char>(0xf0u | (cp >> 18)), static_cast<char>(0x80u | ((cp >> 12) & 0x3fu)),
                 static_cast<char>(0x80u | ((cp >> 6) & 0x3fu)), static_cast<char>(0x80u | (cp & 0x3fu))}, 4, 2};
    }
    if (lead >= 0xdc00 && lead <= 0xdfff) throw ConversionError{42};
    return {{static_cast<char>(0xe0u | (lead >> 12)), static_cast<char>(0x80u | ((lead >> 6) & 0x3fu)),
             static_cast<char>(0x80u | (lead & 0x3fu)), 0}, 3, 1};
}

EncodedWords decode_one_words(Memory& memory, FlatView view, Va address, bool unicode) {
    const auto rem = page_size - address % page_size;
    const auto* direct = rem >= 2 ? page_read_span(view, address, std::min<Va>(rem, 4)) : nullptr;
    char16_t lead;
    if (direct) std::memcpy(&lead, direct, 2);
    else lead = memory.read<char16_t>(address);
    if (unicode && lead >= 0xd800 && lead <= 0xdbff) {
        char16_t trail;
        if (direct && rem >= 4) std::memcpy(&trail, direct + 2, 2);
        else trail = memory.read<char16_t>(address + 2);
        return encode_one_word(lead, trail, true, true);
    }
    return encode_one_word(lead, 0, false, unicode);
}

// Stack-backed output collector (zero heap allocations for strings <= 1023 units).
template<class Unit, std::size_t StackCap = 1024>
class SmallBuffer {
    std::array<Unit, StackCap> local_;
    std::basic_string<Unit> heap_;
    std::size_t size_{};
    bool spilled_{};
public:
    void push(Unit u) {
        if (!spilled_) {
            if (size_ < local_.size()) { local_[size_++] = u; return; }
            heap_.assign(local_.data(), size_);
            spilled_ = true;
        }
        heap_.push_back(u);
        ++size_;
    }
    void append(const Unit* data, std::size_t n) {
        if (!spilled_) {
            if (size_ + n <= local_.size()) {
                std::memcpy(local_.data() + size_, data, n * sizeof(Unit));
                size_ += n;
                return;
            }
            heap_.reserve(size_ + n + 64);
            heap_.assign(local_.data(), size_);
            spilled_ = true;
        }
        heap_.append(data, n);
        size_ += n;
    }
    const Unit* data() const { return spilled_ ? heap_.data() : local_.data(); }
};

template<class Unit>
Va convert_string(Call& c, bool secure, bool unicode) {
    constexpr bool widening = std::is_same_v<Unit, char16_t>;
    auto& memory = c.memory;
    const FlatView view = flat_view(memory);
    const Va result = secure ? c.arg(0) : 0;
    const Va out = c.arg(secure ? 1 : 0), src = c.arg(secure ? 3 : 1);
    const Va capacity = c.arg(2), count = secure ? c.arg(4) : capacity;
    const bool truncate = secure && count == ~Va{};
    if (result) memory.write(result, Va{});
    if (capacity > INT_MAX || (secure && bool(out) != bool(capacity))) throw ConversionError{22};
    if (secure && out) memory.write(out, Unit{});
    if (!src || (out && !truncate && count > INT_MAX)) throw ConversionError{22};
    // Query mode ignores count. Secure writes reserve one output unit for
    // NUL and report it in the resulting size. Raw calls may fill exactly.
    const Va limit = out && !truncate ? count : ~Va{};
    const Va room = !out ? ~Va{} : capacity - unsigned(secure);
    Va read = src, written = 0;
    bool terminated = false, shortened = false;
    SmallBuffer<Unit, 1024> buffer;

    if constexpr (widening) {
        std::array<std::byte, 256> chunk;
        Va step = 64;
        while (written < limit) {
            const Va rem = page_size - read % page_size;
            const std::byte* p = page_read_span(view, read, rem);
            Va avail = rem;
            if (!p) {
                avail = std::min(rem, step);
                memory.read(read, chunk.data(), avail);
                p = chunk.data();
                step = chunk.size();
            }
            Va i = 0;
            while (i < avail && written < limit) {
                const auto b0 = std::to_integer<std::uint8_t>(p[i]);
                if (!b0) { terminated = true; break; }
                if (!unicode || b0 < 0x80) {
                    if (written >= room) {
                        if (!truncate) throw ConversionError{34};
                        shortened = true;
                        break;
                    }
                    if (out) buffer.push(static_cast<char16_t>(b0));
                    ++written;
                    ++i;
                    continue;
                }
                const auto value = decode_one_bytes(memory, view, read + i, 4, true);
                const Va units = value.word_count;
                if (units > limit - written) { read += i; goto done_wide; }
                if (units > room - written) {
                    if (!truncate) throw ConversionError{34};
                    shortened = true;
                    read += i;
                    goto done_wide;
                }
                if (out) buffer.append(value.words, value.word_count);
                written += units;
                i += value.byte_count;
                if (i >= avail) break;
            }
            read += i;
            if (terminated || shortened) break;
        }
    done_wide:;
    } else {
        std::array<std::byte, 256> chunk;
        Va step = 64;
        while (written < limit) {
            const Va page_units = (page_size - read % page_size) / 2;
            if (!page_units) {
                const auto value = decode_one_words(memory, view, read, unicode);
                if (!value.bytes[0] && value.byte_count == 1) { terminated = true; break; }
                const Va units = value.byte_count;
                if (units > limit - written) break;
                if (units > room - written) {
                    if (!truncate) throw ConversionError{34};
                    shortened = true;
                    break;
                }
                if (out) buffer.append(value.bytes, value.byte_count);
                written += units;
                read += value.word_count * 2;
                continue;
            }
            Va avail_units = page_units;
            const std::byte* p = page_read_span(view, read, avail_units * 2);
            if (!p) {
                avail_units = std::min(avail_units, step / 2);
                memory.read(read, chunk.data(), avail_units * 2);
                p = chunk.data();
                step = chunk.size();
            }
            Va i = 0;
            while (i < avail_units && written < limit) {
                char16_t ch;
                std::memcpy(&ch, p + i * 2, 2);
                if (!ch) { terminated = true; break; }
                if (ch < 0x80 || (!unicode && ch <= 0xff)) {
                    if (written >= room) {
                        if (!truncate) throw ConversionError{34};
                        shortened = true;
                        break;
                    }
                    if (out) buffer.push(static_cast<char>(ch));
                    ++written;
                    ++i;
                    continue;
                }
                const auto value = decode_one_words(memory, view, read + i * 2, unicode);
                const Va units = value.byte_count;
                if (units > limit - written) { read += i * 2; goto done_narrow; }
                if (units > room - written) {
                    if (!truncate) throw ConversionError{34};
                    shortened = true;
                    read += i * 2;
                    goto done_narrow;
                }
                if (out) buffer.append(value.bytes, value.byte_count);
                written += units;
                i += value.word_count;
                if (i >= avail_units) break;
            }
            read += i * 2;
            if (terminated || shortened) break;
        }
    done_narrow:;
    }

    if (out) {
        if (secure || terminated) buffer.push(Unit{});
        const auto size = (written + (secure || terminated)) * sizeof(Unit);
        if (size) memory.write(out, buffer.data(), size);
    }
    if (result) memory.write(result, written + 1);
    if (!secure) return written;
    return shortened ? 80 : 0; // STRUNCATE is a successful partial conversion.
}

// mbsrtowcs keeps no shift state: every supported encoding is stateless.
Va convert_restartable(Call& c, bool unicode) {
    auto& m = c.memory;
    const FlatView view = flat_view(m);
    const Va out = c.arg(0), source = c.arg(1), limit = c.arg(2);
    Va read = source ? m.read<Va>(source) : 0;
    if (!read) throw ConversionError{22};
    Va written = 0;
    std::array<char16_t, 256> out_buf;
    std::size_t out_n = 0;
    Va out_base = out;
    auto flush_out = [&] {
        if (out && out_n) {
            m.write(out_base, out_buf.data(), out_n * 2);
            out_base += out_n * 2;
            out_n = 0;
        }
    };
    try {
        std::array<std::byte, 256> chunk;
        Va step = 64;
        while (!out || written < limit) {
            const Va rem = page_size - read % page_size;
            const std::byte* p = page_read_span(view, read, rem);
            Va avail = rem;
            if (!p) {
                avail = std::min(rem, step);
                m.read(read, chunk.data(), avail);
                p = chunk.data();
                step = chunk.size();
            }
            Va i = 0;
            while (i < avail && (!out || written < limit)) {
                const auto b0 = std::to_integer<std::uint8_t>(p[i]);
                if (!b0) {
                    if (out) {
                        if (out_n == out_buf.size()) flush_out();
                        out_buf[out_n++] = 0;
                        flush_out();
                        m.write(source, Va{});
                    }
                    return written;
                }
                char16_t unit;
                unsigned consumed;
                if (!unicode || b0 < 0x80) {
                    unit = static_cast<char16_t>(b0);
                    consumed = 1;
                } else {
                    const auto value = decode_one_bytes(m, view, read + i, 4, true);
                    if (value.word_count != 1) throw ConversionError{42};
                    unit = value.words[0];
                    consumed = value.byte_count;
                }
                if (out) {
                    if (out_n == out_buf.size()) flush_out();
                    out_buf[out_n++] = unit;
                }
                ++written;
                i += consumed;
                if (i >= avail) break;
            }
            read += i;
        }
        flush_out();
    } catch (ConversionError) {
        flush_out();
        throw;
    }
    m.write(source, read);
    return written;
}

Va convert(std::string_view name, Call& c, bool unicode) {
    auto& m = c.memory;
    if (restartable(name)) return convert_restartable(c, unicode);
    const bool secure = name.ends_with("_s");
    if (name.starts_with("mbstowcs")) return convert_string<char16_t>(c, secure, unicode);
    if (name.starts_with("wcstombs")) return convert_string<char>(c, secure, unicode);
    if (name == "mbtowc" || name == "mblen") {
        const bool length = name == "mblen";
        const auto src = c.arg(length ? 0 : 1);
        if (!src) return 0;
        const auto value = decode_one_bytes(m, flat_view(m), src, c.arg(length ? 1 : 2), unicode);
        if (!length) {
            if (value.word_count != 1) throw ConversionError{42};
            if (c.arg(0)) m.write(c.arg(0), value.words[0]);
        }
        return value.words[0] ? value.byte_count : 0;
    }
    const auto out = c.arg(secure ? 1 : 0);
    const auto capacity = secure ? c.arg(2) : 4;
    const auto written = secure ? c.arg(0) : 0;
    if (secure && (capacity > INT_MAX || bool(out) != bool(capacity))) throw ConversionError{22};
    if (!out) {
        if (written) m.write(written, 0);
        return 0;
    }
    const auto unit = static_cast<char16_t>(c.arg(secure ? 3 : 1));
    if ((unit >= 0xd800 && unit <= 0xdfff) || (!unicode && unit > 0xff)) {
        if (written) m.write(written, -1);
        throw ConversionError{42};
    }
    const auto encoded = encode_one_word(unit, 0, false, unicode);
    if (capacity < encoded.byte_count) throw ConversionError{22};
    m.write(out, encoded.bytes, encoded.byte_count);
    if (written) m.write(written, static_cast<int>(encoded.byte_count));
    return secure ? 0 : encoded.byte_count;
}

std::optional<Profile> parse_profile(std::string_view value) {
    if (value.size() > 64) return std::nullopt;
    std::array<char, 64> buf;
    for (std::size_t i = 0; i < value.size(); ++i) {
        char ch = value[i];
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        buf[i] = ch;
    }
    std::string_view key(buf.data(), value.size());
    if (key == "c") return Profile::c;
    if (key.empty() || key == "en-us" || key == "english" || key == "english_united states")
        return Profile::en_us;
    if (const auto dot = key.rfind('.'); dot != key.npos) {
        const auto page = key.substr(dot + 1);
        key = key.substr(0, dot);
        if ((key.empty() || key == "english_united states" || key == "en-us") &&
            (page == "65001" || page == "utf-8" || page == "utf8"))
            return Profile::en_us;
    }
    return std::nullopt;
}

bool apply(Settings& settings, unsigned category, std::string_view value) {
    if (category != all || !value.starts_with("LC_")) {
        const auto profile = parse_profile(value);
        if (!profile) return false;
        if (category == all) settings.fill(*profile);
        else settings[category] = *profile;
        return true;
    }
    // A mixed LC_ALL query is itself a valid string for restoring state.
    // Parse into a copy so a bad later category cannot partially commit.
    do {
        const auto separator = value.find(';');
        const auto field = value.substr(0, separator);
        const auto equals = field.find('=');
        if (equals == field.npos) return false;
        const auto found = std::ranges::find(categories, field.substr(0, equals));
        if (found == categories.end() || found == categories.begin()) return false;
        const auto profile = parse_profile(field.substr(equals + 1));
        if (!profile) return false;
        settings[static_cast<std::size_t>(found - categories.begin())] = *profile;
        if (separator == value.npos) break;
        value.remove_prefix(separator + 1);
    } while (!value.empty());
    return true;
}

std::string describe(const Settings& settings, unsigned category) {
    auto name = [&](unsigned i) -> std::string_view { return settings[i] == Profile::c ? "C" : english; };
    if (category != all) return std::string(name(category));
    if (std::all_of(settings.begin() + 1, settings.end(), [&](Profile p) { return p == settings[1]; }))
        return std::string(name(1));
    std::string result;
    for (unsigned i = 1; i < count; ++i) {
        if (i > 1) result += ';';
        result += categories[i];
        result += '=';
        result += name(i);
    }
    return result;
}

constexpr unsigned narrow_slot = 0, wide_slot = 256, data_slot = 768, data_size = 512;

Va conventions(Memory& memory, Va address, const Settings& settings) {
    // Win64 lconv has ten byte-string pointers, eight one-byte conventions
    // and eight UTF-16 pointers. Grouping fields always contain byte counts.
    const bool n = settings[numeric] == Profile::en_us;
    const bool m = settings[monetary] == Profile::en_us;
    const std::array<std::string_view, 10> strings{
        ".", n ? "," : "", n ? "\x03" : "", m ? "USD " : "", m ? "$" : "",
        m ? "." : "", m ? "," : "", m ? "\x03" : "", "", m ? "-" : ""
    };
    std::array<std::uint8_t, data_size> bytes{};
    constexpr std::array<std::uint8_t, 8> money{2, 2, 1, 0, 1, 0, 3, 3};
    if (m) std::copy(money.begin(), money.end(), bytes.begin() + 80);
    else std::fill_n(bytes.begin() + 80, 8, std::uint8_t{127});
    std::size_t next = 152;
    auto reference = [&](unsigned field) {
        const auto pointer = address + next;
        std::memcpy(bytes.data() + field, &pointer, sizeof(pointer));
    };
    unsigned wide = 88;
    for (unsigned i = 0; i < strings.size(); ++i) {
        reference(8 * i);
        const auto value = strings[i];
        for (auto ch : value) bytes[next++] = static_cast<std::uint8_t>(ch);
        ++next;
        if (i == 2 || i == 7) continue;
        next += next & 1;
        reference(wide);
        wide += 8;
        for (auto ch : value) { bytes[next] = static_cast<std::uint8_t>(ch); next += 2; }
        next += 2;
    }
    memory.write(address, bytes);
    return address;
}

} // namespace

struct Locale::Impl {
    struct Thread {
        std::optional<Settings> local;
        Va buffer{};
    };
    explicit Impl(VirtualMemory& vm) : vm(vm) {}
    VirtualMemory& vm;
    std::mutex mutex;
    Settings shared{};
    std::unordered_map<Va, Thread> threads;
    // Lock-free fast path for the common case where no thread enables
    // per-thread locales via _configthreadlocale(_ENABLE_PER_THREAD_LOCALE).
    std::atomic<std::uint32_t> local_count{0};
    std::atomic<bool> shared_unicode_ctype{false};
    std::atomic<bool> shared_english_time{false};

    bool query_unicode_ctype(Va teb) {
        if (!local_count.load(std::memory_order_acquire))
            return shared_unicode_ctype.load(std::memory_order_acquire);
        std::lock_guard lock(mutex);
        const auto it = threads.find(teb);
        const auto& current = it != threads.end() && it->second.local ? *it->second.local : shared;
        return current[ctype] == Profile::en_us;
    }

    bool query_english_time(Va teb) {
        if (!local_count.load(std::memory_order_acquire))
            return shared_english_time.load(std::memory_order_acquire);
        std::lock_guard lock(mutex);
        const auto it = threads.find(teb);
        const auto& current = it != threads.end() && it->second.local ? *it->second.local : shared;
        return current[time] == Profile::en_us;
    }

    Va run(std::string_view name, Call& c, Va teb) {
        if (conversion(name)) {
            return convert(name, c, query_unicode_ctype(teb));
        }
        std::unique_lock lock(mutex);
        auto& state = threads[teb];
        if (name == "_configthreadlocale") {
            const auto prior = state.local ? local_mode : shared_mode;
            const auto mode = static_cast<unsigned>(c.arg(0));
            if (mode == local_mode) {
                if (!state.local) {
                    state.local = shared;
                    local_count.fetch_add(1, std::memory_order_release);
                }
            } else if (mode == shared_mode) {
                if (state.local) {
                    state.local.reset();
                    local_count.fetch_sub(1, std::memory_order_release);
                }
            } else if (mode != 0) {
                throw FileError(87, "invalid thread locale setting");
            }
            return prior;
        }
        auto& current = state.local ? *state.local : shared;
        if (!state.buffer) {
            state.buffer = vm.allocate(data_slot + data_size, true);
            if (!state.buffer) throw FileError(8, "CRT locale buffer");
        }
        if (name == "localeconv") return conventions(c.memory, state.buffer + data_slot, current);
        const auto category = static_cast<unsigned>(c.arg(0));
        if (category >= count) throw FileError(87, "invalid CRT locale category");
        auto next = current;
        const bool wide = name == "_wsetlocale";
        if (const auto src = c.arg(1)) {
            const auto requested = wide ? utf8(c.wide(src)) : c.narrow(src);
            if (!apply(next, category, requested)) return 0;
        }
        const auto result = describe(next, category);
        if (result.size() >= 256) throw FileError(122, "CRT locale description too long");
        const auto dst = state.buffer + (wide ? wide_slot : narrow_slot);
        if (wide) {
            std::array<char16_t, 256> wbuf;
            for (std::size_t i = 0; i < result.size(); ++i) wbuf[i] = static_cast<unsigned char>(result[i]);
            wbuf[result.size()] = 0;
            c.memory.write(dst, wbuf.data(), (result.size() + 1) * sizeof(char16_t));
        } else {
            c.memory.write(dst, result.c_str(), result.size() + 1);
        }
        current = next;
        if (!state.local) {
            shared_unicode_ctype.store(shared[ctype] == Profile::en_us, std::memory_order_release);
            shared_english_time.store(shared[time] == Profile::en_us, std::memory_order_release);
        }
        return dst;
    }
};

Locale::Locale(VirtualMemory& vm) : impl_(std::make_unique<Impl>(vm)) {}
Locale::~Locale() = default;

bool Locale::supports(std::string_view name) {
    return name == "setlocale" || name == "_wsetlocale" || name == "localeconv" ||
           name == "_configthreadlocale" || conversion(name);
}

std::optional<Va> Locale::dispatch(std::string_view name, Call& c, Streams& streams, Va teb) {
    if (!supports(name)) return std::nullopt;
    unsigned error;
    try { return impl_->run(name, c, teb); }
    catch (ConversionError failure) { error = failure.code; }
    catch (const MemoryFault&) { error = 14; }
    catch (const FileError& failure) { error = failure.code == 1113 ? 42 : failure.code == 8 ? 12 : 22; }
    catch (const std::bad_alloc&) { error = 12; }
    c.memory.write(*streams.dispatch("_errno", c, teb), error);
    if (conversion(name)) return name.ends_with("_s") ? Va(error) : ~Va{};
    return name == "_configthreadlocale" ? ~Va{} : 0;
}

bool Locale::english_time(Va teb) const {
    return impl_->query_english_time(teb);
}

bool Locale::unicode_ctype(Va teb) const {
    return impl_->query_unicode_ctype(teb);
}

void Locale::thread_exit(Va teb) {
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->threads.find(teb);
    if (it == impl_->threads.end()) return;
    if (it->second.local) impl_->local_count.fetch_sub(1, std::memory_order_release);
    const Va buf = it->second.buffer;
    impl_->threads.erase(it);
    if (buf) impl_->vm.release(buf);
}

} // namespace transmute::win64::crt
