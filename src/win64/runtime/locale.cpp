#include "win64/runtime/locale.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/code_pages.hpp"
#include "win64/runtime/collation.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/locales.hpp"
#include "win64/runtime/nls/decimal.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/time_zone.hpp"
#include "win64/runtime/user_formats.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <system_error>
#include <unordered_map>

// The macOS SDK ships only some headers of its ICU library.
extern "C" {
std::int32_t u_toupper(std::int32_t);
std::int32_t u_tolower(std::int32_t);
}

namespace transmute::win64 {
namespace {

TM_FUNCTION(libicucore.A, u_toupper);
TM_FUNCTION(libicucore.A, u_tolower);

using Dword = std::uint32_t;
using Text = std::u16string;
using View = std::u16string_view;
using SystemTime = std::array<std::uint16_t, 8>;
constexpr Dword en_us = 0x409, invariant = 0x7f, neutral = 9;
constexpr Dword no_override = 0x80000000u, use_acp = 0x40000000u;
constexpr Dword return_number = 0x20000000u, allow_neutral = 0x08000000u;
constexpr Dword bad_flags = 1004, invalid = 87, insufficient = 122;
constexpr View days[]{u"Sunday", u"Monday", u"Tuesday", u"Wednesday", u"Thursday", u"Friday", u"Saturday"};
constexpr View months[]{u"January", u"February", u"March", u"April", u"May", u"June",
                        u"July", u"August", u"September", u"October", u"November", u"December"};

bool is_ascii_wide(const char16_t* data, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        std::uint64_t w;
        std::memcpy(&w, data + i, 8);
        if (w & 0xff80ff80ff80ff80ULL) return false;
    }
    for (; i < n; ++i) if (data[i] >= 0x80) return false;
    return true;
}

bool is_ascii_narrow(const char* data, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t w;
        std::memcpy(&w, data + i, 8);
        if (w & 0x8080808080808080ULL) return false;
    }
    for (; i < n; ++i) if (static_cast<unsigned char>(data[i]) >= 0x80) return false;
    return true;
}

// Page-bounded chunked NUL-terminated string reader: avoids per-character
// memory.read<T> overhead while never probing past a page containing NUL.
template<class T, std::size_t StackCap>
bool read_terminated(Memory& memory, Va address, std::size_t limit,
                     std::array<T, StackCap>& stack, std::basic_string<T>& heap, std::size_t& out_len) {
    std::size_t total = 0;
    bool spilled = false;
    while (total < limit) {
        const auto cur = address + total * sizeof(T);
        const auto page_left = (page_size - cur % page_size) / sizeof(T);
        const auto step = std::max<std::size_t>(1, page_left);
        if (!spilled) {
            const auto room = std::min<std::size_t>(StackCap - total, limit - total);
            const auto cap = total == 0 ? std::min<std::size_t>(room, 128) : room;
            const auto n = std::min(cap, step);
            memory.read(cur, stack.data() + total, n * sizeof(T));
            if (const auto* end = std::char_traits<T>::find(stack.data() + total, n, T{})) {
                out_len = total + static_cast<std::size_t>(end - (stack.data() + total));
                return true;
            }
            total += n;
            if (total == StackCap && total < limit) {
                heap.assign(stack.data(), StackCap);
                spilled = true;
            }
        } else {
            std::array<T, 256> chunk;
            const auto n = std::min<std::size_t>({chunk.size(), limit - total, step});
            memory.read(cur, chunk.data(), n * sizeof(T));
            if (const auto* end = std::char_traits<T>::find(chunk.data(), n, T{})) {
                heap.append(chunk.data(), static_cast<std::size_t>(end - chunk.data()));
                out_len = heap.size();
                return false;
            }
            heap.append(chunk.data(), n);
            total += n;
        }
    }
    throw std::runtime_error("unterminated guest string");
}

struct LocaleInput {
    std::array<char16_t, 512> stack;
    Text heap;
    const char16_t* data{};
    std::size_t size{};
    bool ascii{};

    View view() const noexcept { return {data, size}; }

    void read(Call& c, unsigned at, bool wide) {
        constexpr int limit = 1 << 24;
        const auto ptr = c.arg(at);
        const auto count = static_cast<int>(c.arg(at + 1));
        if (!ptr || count > limit) throw FileError(invalid, "invalid locale string");
        if (wide) {
            if (count < 0) {
                const bool on_stack = read_terminated(c.memory, ptr, static_cast<std::size_t>(limit), stack, heap, size);
                data = on_stack ? stack.data() : heap.data();
                ascii = is_ascii_wide(data, size);
                return;
            }
            size = static_cast<std::size_t>(count);
            if (size <= stack.size()) {
                if (size) c.memory.read(ptr, stack.data(), size * 2);
                data = stack.data();
            } else {
                heap.resize(size);
                c.memory.read(ptr, heap.data(), size * 2);
                data = heap.data();
            }
            ascii = is_ascii_wide(data, size);
            return;
        }
        if (count < 0) {
            std::array<char, 512> raw_stack;
            std::string raw_heap;
            std::size_t raw_len = 0;
            const bool on_stack = read_terminated(c.memory, ptr, static_cast<std::size_t>(limit),
                                                  raw_stack, raw_heap, raw_len);
            const char* raw_ptr = on_stack ? raw_stack.data() : raw_heap.data();
            if (is_ascii_narrow(raw_ptr, raw_len)) {
                size = raw_len;
                ascii = true;
                if (size <= stack.size()) {
                    for (std::size_t i = 0; i < size; ++i) stack[i] = static_cast<unsigned char>(raw_ptr[i]);
                    data = stack.data();
                } else {
                    heap.resize(size);
                    for (std::size_t i = 0; i < size; ++i) heap[i] = static_cast<unsigned char>(raw_ptr[i]);
                    data = heap.data();
                }
                return;
            }
            heap = utf16(std::string_view(raw_ptr, raw_len));
            data = heap.data();
            size = heap.size();
            ascii = false;
            return;
        }
        const auto raw_len = static_cast<std::size_t>(count);
        if (raw_len <= stack.size()) {
            std::array<char, 512> raw;
            if (raw_len) c.memory.read(ptr, raw.data(), raw_len);
            if (is_ascii_narrow(raw.data(), raw_len)) {
                for (std::size_t i = 0; i < raw_len; ++i) stack[i] = static_cast<unsigned char>(raw[i]);
                data = stack.data();
                size = raw_len;
                ascii = true;
                return;
            }
            heap = utf16(std::string_view(raw.data(), raw_len));
        } else {
            std::string bytes(raw_len, 0);
            c.memory.read(ptr, bytes.data(), raw_len);
            if (is_ascii_narrow(bytes.data(), raw_len)) {
                heap.resize(raw_len);
                for (std::size_t i = 0; i < raw_len; ++i) heap[i] = static_cast<unsigned char>(bytes[i]);
                data = heap.data();
                size = raw_len;
                ascii = true;
                return;
            }
            heap = utf16(bytes);
        }
        data = heap.data();
        size = heap.size();
        ascii = false;
    }
};

struct LocaleNameAscii {
    std::array<char, 96> stack;
    std::string heap;
    std::string_view sv;

    explicit LocaleNameAscii(View name) {
        if (name.empty()) { sv = {}; return; }
        if (name == u"en-US") { sv = "en-US"; return; }
        if (name.size() < stack.size() && is_ascii_wide(name.data(), name.size())) {
            for (std::size_t i = 0; i < name.size(); ++i) stack[i] = static_cast<char>(name[i]);
            stack[name.size()] = '\0';
            sv = {stack.data(), name.size()};
            return;
        }
        heap = utf8(name);
        sv = heap;
    }
    const char* c_str() const noexcept { return sv.empty() ? "" : sv.data(); }
};

bool is_turkic_name(std::string_view name) noexcept {
    if (name.size() < 2) return false;
    const auto c0 = static_cast<unsigned char>(name[0]) | 32u;
    const auto c1 = static_cast<unsigned char>(name[1]) | 32u;
    return ((c0 == 't' && c1 == 'r') || (c0 == 'a' && c1 == 'z')) &&
           (name.size() == 2 || name[2] == '-' || name[2] == '_');
}

// An LCID as written: a language alone stays one.
Dword raw_locale(Dword id) {
    switch (id) {
    case 0: case 0x400: case 0x800: case 0xc00: case 0x1000: case 0x1400: case en_us: return en_us;
    case neutral: case invariant: return id;
    default:
        if (id & ~0xfffffu) break;
        if (const auto other = locales::known(id)) return other;
    }
    throw FileError(invalid, "unsupported guest locale");
}

// Functions that take an LCID use a language's default country.
Dword locale_id(Dword id) {
    const auto raw = raw_locale(id);
    return raw == neutral ? en_us : raw == invariant ? raw : locales::specific(raw);
}

Text bounded_string(Call& c, Va pointer, bool wide, std::size_t limit) {
    if (!pointer) throw FileError(invalid, "missing locale string");
    // Limits are in UTF-16 units. At most three UTF-8 bytes per such unit.
    std::string bytes;
    try {
        if (wide) return c.wide(pointer, limit + 1);
        bytes = c.narrow(pointer, 3 * limit + 1);
    } catch (const MemoryFault&) { throw FileError(998, "inaccessible locale string"); }
    catch (const std::runtime_error&) { throw FileError(invalid, "unterminated locale string"); }
    auto text = utf16(bytes);
    if (text.size() > limit) throw FileError(invalid, "oversized locale string");
    return text;
}

View read_folded_locale_name(Call& call, Va pointer, std::array<char16_t, 85>& stack, Text& heap) {
    std::size_t len = 0;
    try {
        (void)read_terminated(call.memory, pointer, 85, stack, heap, len);
    } catch (const MemoryFault&) { throw FileError(998, "inaccessible locale string"); }
    catch (const std::runtime_error&) { throw FileError(invalid, "unterminated locale string"); }
    for (std::size_t i = 0; i < len; ++i) {
        auto ch = stack[i];
        if (ch >= 0x80) {
            heap = fold_case(View(stack.data(), len));
            return heap;
        }
        if (ch >= u'A' && ch <= u'Z') stack[i] = static_cast<char16_t>(ch + 32);
    }
    return View(stack.data(), len);
}

Dword resolve_locale_name(View name) {
    if (name.empty()) return invariant;
    if (name == u"en-us" || name == u"!x-sys-default-locale") return en_us;
    if (name == u"en") return neutral;
    if (const auto other = locales::find(name)) return other;
    throw FileError(invalid, "unsupported guest locale name");
}

Dword locale_name(Call& call, Va pointer) {
    if (!pointer) return en_us;
    std::array<char16_t, 85> stack;
    Text heap;
    return resolve_locale_name(read_folded_locale_name(call, pointer, stack, heap));
}

View name_for(Dword id, Dword flags) {
    if (id == invariant) return u"";
    if (id == neutral && (flags & allow_neutral)) return u"en";
    if (id == neutral || id == en_us) return u"en-US";
    return locales::name(locales::neutral(id) && !(flags & allow_neutral) ? locales::specific(id) : id);
}

void check_output(Va output, int capacity, std::size_t needed) {
    if (capacity < 0 || (capacity && !output)) throw FileError(invalid, "invalid locale buffer");
    if (capacity && static_cast<unsigned>(capacity) < needed)
        throw FileError(insufficient, "short locale buffer");
}

Va output_string(Call& c, Va output, int capacity, bool wide, View value) {
    // All these APIs return a size including NUL. The A forms count bytes
    // and the W/Ex forms count UTF-16 code units, even for size-only calls.
    if (wide) {
        const auto count = value.size() + 1;
        check_output(output, capacity, count);
        if (capacity) {
            if (count <= 256) {
                std::array<char16_t, 256> buf;
                if (!value.empty()) std::memcpy(buf.data(), value.data(), value.size() * 2);
                buf[value.size()] = 0;
                c.memory.write(output, buf.data(), count * 2);
            } else {
                c.memory.check_write(output, count * 2);
                c.memory.write(output, value.data(), value.size() * 2);
                c.memory.write<char16_t>(output + value.size() * 2, 0);
            }
        }
        return count;
    }
    if (is_ascii_wide(value.data(), value.size())) {
        const auto count = value.size() + 1;
        check_output(output, capacity, count);
        if (capacity) {
            if (count <= 256) {
                std::array<char, 256> buf;
                for (std::size_t i = 0; i < value.size(); ++i) buf[i] = static_cast<char>(value[i]);
                buf[value.size()] = '\0';
                c.memory.write(output, buf.data(), count);
            } else {
                c.memory.check_write(output, count);
                std::array<char, 256> buf;
                for (std::size_t pos = 0; pos < value.size(); pos += buf.size()) {
                    const auto chunk = std::min(buf.size(), value.size() - pos);
                    for (std::size_t i = 0; i < chunk; ++i) buf[i] = static_cast<char>(value[pos + i]);
                    c.memory.write(output + pos, buf.data(), chunk);
                }
                c.memory.write<char>(output + value.size(), '\0');
            }
        }
        return count;
    }
    const std::string bytes = utf8(value);
    const auto count = bytes.size() + 1;
    check_output(output, capacity, count);
    if (capacity) c.memory.write(output, bytes.c_str(), count);
    return count;
}

SystemTime local_now() {
    using namespace std::chrono;
    const sys_time<milliseconds> now{milliseconds{local_time_now()/10000-11644473600000}};
    const auto today = floor<std::chrono::days>(now);
    const year_month_day date{today};
    const hh_mm_ss time{now - today};
    using Word = std::uint16_t;
    return {Word(int(date.year())), Word(unsigned(date.month())), Word(weekday{today}.c_encoding()),
            Word(unsigned(date.day())), Word(time.hours().count()), Word(time.minutes().count()),
            Word(time.seconds().count()), Word(time.subseconds().count())};
}

unsigned weekday(const SystemTime& value) {
    const auto date = std::chrono::year{value[0]}/std::chrono::month{value[1]}/std::chrono::day{value[3]};
    if (value[0] < 1601 || value[0] > 30827 || value[1] > 12 || value[3] > 31 || !date.ok())
        throw FileError(invalid, "invalid calendar date");
    // SYSTEMTIME.wDayOfWeek is an output hint only. Recompute it even if
    // the caller supplied a plausible but incorrect weekday.
    return std::chrono::weekday{std::chrono::sys_days{date}}.c_encoding();
}

void digits(Text& out, unsigned value, unsigned width) {
    const auto text = std::to_string(value);
    if (text.size() < width) out.append(width-text.size(), u'0');
    out.append(text.begin(), text.end());
}

using locales::Field;

Dword number_in(View text) {
    Dword number = 0;
    for (const auto ch : text) if (ch >= u'0' && ch <= u'9') number = number*10+(ch-u'0');
    return number;
}

Field standard_field(Dword id, Dword type) {
    if (id != en_us && id != invariant && id != neutral) {
        if (const auto field = locales::field(id,type)) return *field;
        throw FileError(bad_flags, "unsupported locale field");
    }
    type &= ~0x10000000u; // English has no genitive names
    if (id == invariant) {
        switch (type) { // where it differs from English (US)
        case 0x1f: return {u"MM/dd/yyyy"};
        case 0x20: return {u"dddd, dd MMMM yyyy"};
        case 0x23: return {u"1",1};
        case 0x79: return {u"HH:mm"};
        case 0x1003: return {u"HH:mm:ss"};
        case 0x1006: return {u"yyyy MMMM"};
        case 0x03: return {u"IVL"};
        case 0x04: case 0x6f: case 0x1001: return {u"Invariant Language"};
        case 0x06: case 0x08: case 0x1002: return {u"Invariant Country"};
        case 0x07: return {u"IVC"};
        case 0x0b: return {u"437",437};
        case 0x1004: return {u"1252",1252};
        case 0x0d: return {u"0",0};
        case 0x14: return {u"\u00a4"};
        case 0x15: return {u"XDR"};
        case 0x22: return {u"1",1};
        case 0x50: return {u"+"};
        case 0x52: return {u"3",3};
        case 0x59: return {u"iv"};
        case 0x5a: return {u"IV"};
        case 0x100a: return {u"9",9};
        case 0x1007: case 0x1008: return {u"International Monetary Fund"};
        }
    }
    for (const auto& [known,name,value] : user_formats)
        if (known == type) return {value, name[0] == u's' ? std::nullopt : std::optional(number_in(value))};
    if (type >= 0x2a && type <= 0x30) return {days[(type-0x2a+1)%7]};
    if (type >= 0x31 && type <= 0x37) return {days[(type-0x31+1)%7].substr(0,3)};
    if (type >= 0x38 && type <= 0x43) return {months[type-0x38]};
    if (type >= 0x44 && type <= 0x4f) return {months[type-0x44].substr(0,3)};
    if (type >= 0x60 && type <= 0x66) return {days[(type-0x60+1)%7].substr(0,2)};
    switch (type) {
    case 1: case 9:
        return id == invariant && type == 1 ? Field{u"007f", 0x7f} : Field{u"0409",en_us};
    case 2: case 0x72: case 0x73: return {id == invariant ? u"Invariant Language (Invariant Country)" : u"English (United States)"};
    case 3: return {u"ENU"};
    case 4: case 0x6f: case 0x1001: return {u"English"};
    case 5: case 0xa: return {u"1",1};
    case 6: case 8: case 0x1002: return {u"United States"};
    case 7: case 0x68: return {u"USA"};
    case 0xb: case 0x1004: return {u"65001",65001};
    case 0x24: return {u"1",1};
    case 0x1a: return {u"2",2};
    case 0x21: case 0x22: case 0x1005: return {u"0",0};
    case 0x25: case 0x26: case 0x27:
        return id == invariant ? Field{u"1",1} : Field{u"0",0};
    case 0x100e: case 0x100f: return {u""};
    case 0x59: return {u"en"};
    case 0x5a: return {u"US"};
    case 0x5c: return {name_for(id, allow_neutral)};
    case 0x67: return {u"eng"};
    case 0x6d: return {id == en_us ? u"en" : u""};
    case 0x70: return {u"0",0};
    case 0x71: return id == neutral ? Field{u"1",1} : Field{u"0",0};
    case 0x78: return {u"MMMM d"};
    case 0x1007: case 0x1008: return {u"US Dollar"};
    case 0x52: case 0x53: return {u"0",0};        // where the signs go: around
    case 0x54: case 0x56: return {u"1",1};        // the symbol comes first
    case 0x55: case 0x57: return {u"0",0};        // without a space
    case 0x6c: return {u"Latn;"};
    case 0x1011: return {u"10000",10000};         // Macintosh Roman
    case 0x1012: return {u"037",37};              // EBCDIC
    case 0x1013: return {u"Default"};             // the sort order
    case 0x100b: return {u"0",0};
    default: throw FileError(bad_flags, "unsupported locale field");
    }
}

// What the user changed. Fields are views of texts that are never released.
inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

class StripedRWLock {
    static constexpr std::size_t stripe_count = 32;
    struct alignas(128) Stripe { std::atomic<std::uint32_t> readers{0}; };
    std::array<Stripe, stripe_count> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (stripe_count - 1);
        return slot;
    }
    [[gnu::noinline]] void wait_for_writer() {
        std::unique_lock lk(wait_mutex_);
        reader_cv_.wait(lk, [&] { return !writer_active_.load(std::memory_order_acquire); });
    }
    [[gnu::noinline]] void wake_writer() {
        std::lock_guard lk(wait_mutex_);
        drain_cv_.notify_one();
    }

public:
    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) { wait_for_writer(); continue; }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
            wait_for_writer();
        }
    }
    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
    }
    void lock() {
        writer_mutex_.lock();
        writer_active_.store(true, std::memory_order_seq_cst);
        for (auto& s : stripes_) {
            if (s.readers.load(std::memory_order_seq_cst) == 0) continue;
            for (unsigned spin = 0; spin < 200; ++spin) {
                if (s.readers.load(std::memory_order_acquire) == 0) break;
                cpu_relax();
            }
            if (s.readers.load(std::memory_order_acquire) != 0) {
                std::unique_lock lk(wait_mutex_);
                writer_waiting_.store(true, std::memory_order_seq_cst);
                drain_cv_.wait(lk, [&] { return s.readers.load(std::memory_order_seq_cst) == 0; });
                writer_waiting_.store(false, std::memory_order_relaxed);
            }
        }
    }
    void unlock() {
        {
            std::lock_guard lk(wait_mutex_);
            writer_active_.store(false, std::memory_order_release);
        }
        reader_cv_.notify_all();
        writer_mutex_.unlock();
    }
    struct ReadGuard {
        StripedRWLock& lock;
        std::size_t stripe;
        explicit ReadGuard(StripedRWLock& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { lock.unlock_shared(stripe); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };
    struct WriteGuard {
        StripedRWLock& lock;
        explicit WriteGuard(StripedRWLock& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { lock.unlock(); }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};

struct Changes {
    std::once_flag once;
    StripedRWLock rwlock;
    std::deque<Text> texts;
    std::unordered_map<Dword, Field> fields;
    std::atomic<bool> any{};
    Locale::Reader reader;

    void set(Dword type, Text value) {
        const auto standard = standard_field(en_us, type);
        StripedRWLock::WriteGuard lock(rwlock);
        Field field{texts.emplace_back(std::move(value))};
        if (standard.number) field.number = number_in(field.text);
        fields[type] = field;
        any.store(true, std::memory_order_release);
    }
    void load() {
        if (!reader) return;
        const auto stored = reader();
        for (const auto& [type, name, standard] : user_formats) {
            const auto it = stored.find(fold_case(name));
            if (it != stored.end() && it->second != standard) set(type, it->second);
        }
    }
};
Changes& changes() {
    static Changes all;
    return all;
}

Field locale_field(Dword id, Dword type, bool user = true) {
    if (id == en_us && user) {
        auto& own = changes();
        std::call_once(own.once, [&] { own.load(); });
        if (own.any.load(std::memory_order_acquire)) {
            StripedRWLock::ReadGuard lock(own.rwlock);
            const auto it = own.fields.find(type);
            if (it != own.fields.end()) return it->second;
        }
    }
    return standard_field(id, type);
}

Text picture(const SystemTime& st, View format, bool date, Dword flags, Dword id, bool user) {
    const auto morning = locale_field(id, 0x28, user).text, afternoon = locale_field(id, 0x29, user).text;
    char16_t last = 0; // the token before, D for a day in digits
    // A month beside the number of its day is in the genitive.
    auto day_follows = [&](std::size_t at) {
        bool literal = false;
        for (; at < format.size(); ++at) {
            if (format[at] == u'\'') literal = !literal;
            else if (!literal && View(u"dMyg").find(format[at]) != View::npos) {
                const auto end = format.find_first_not_of(format[at],at);
                return format[at] == u'd' && (end == View::npos ? format.size() : end) - at <= 2;
            }
        }
        return false;
    };
    const auto day = date ? weekday(st) : 0;
    if (!date && (st[4] > 23 || st[5] > 59 || st[6] > 59 || st[7] > 999))
        throw FileError(invalid, "invalid time");
    const View types = date ? u"dMyg" : u"hHmst";
    Text out, separator;
    bool quoted = false, skip_separator = false;
    for (std::size_t i = 0; i < format.size();) {
        const auto ch = format[i++];
        if (ch == u'\'') {
            if (quoted && i < format.size() && format[i] == u'\'') {
                separator += ch;
                ++i;
            } else quoted = !quoted;
            continue;
        }
        if (quoted || types.find(ch) == View::npos) {
            separator += ch;
            continue;
        }
        const auto first = i-1;
        while (i < format.size() && format[i] == ch) ++i;
        const auto n = i - first;
        const auto width = n == 1 ? 1u : 2u;
        if (!date && ((ch == 'm' && (flags & 1)) || (ch == 's' && (flags & 3)) ||
                      (ch == 't' && (flags & 4)))) {
            separator.clear();
            // What stood between it and the next token goes too, up to a space.
            while (i < format.size() && format[i] != u' ' && format[i] != u'\'' && types.find(format[i]) == View::npos) ++i;
            skip_separator = ch == 't';
            continue;
        }
        if (!skip_separator) out += separator;
        separator.clear();
        skip_separator = false;
        switch (ch) {
        case 'd':
            if (n <= 2) digits(out, st[3], width);
            else out += locale_field(id, (n == 3 ? 0x31 : 0x2a) + (day+6)%7, user).text;
            break;
        case 'M':
            if (n <= 2) digits(out, st[1], width);
            else out += locale_field(id, ((n == 3 ? 0x44 : 0x38) + st[1]-1) |
                                           (last == u'D' || day_follows(i) ? 0x10000000u : 0), user).text;
            break;
        case 'y': digits(out, n <= 2 ? st[0] % 100 : st[0], n <= 2 ? 2 : 4); break;
        case 'g': out += u"A.D."; break;
        case 'h': digits(out, flags & 8 ? st[4] : (st[4]+11)%12+1, width); break;
        case 'H': digits(out, st[4], width); break;
        case 'm': digits(out, st[5], width); break;
        case 's': digits(out, st[6], width); break;
        case 't':
            out += (st[4] < 12 ? morning : afternoon).substr(0, n >= 2 ? View::npos : 1);
            break;
        }
        last = ch == u'd' && n <= 2 ? u'D' : ch;
    }
    if (!skip_separator) out += separator;
    return out;
}

Va format(Call& c, bool date, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
    const auto flags = static_cast<Dword>(c.arg(1)) & ~(use_acp | no_override);
    const auto custom = c.arg(3);
    const bool user = !(static_cast<Dword>(c.arg(1)) & no_override);
    if (date && extended && c.arg(6)) throw FileError(invalid, "reserved calendar argument");
    if (custom && custom == c.arg(4)) throw FileError(invalid, "overlapping format and output");
    if (custom && !user) throw FileError(bad_flags, "a format of the caller's has nothing to override");
    Text format;
    if (date) {
        if (flags & ~0xffu || std::popcount(flags & 0x8bu) > 1 || std::popcount(flags & 0x70u) > 1 ||
            (custom && flags)) throw FileError(bad_flags, "invalid date format flags");
        if (flags & 0x30) throw FileError(50, "bidirectional calendar layout unavailable");
        format = locale_field(id, flags & 2 ? 0x20 : flags & 8 ? 0x1006 : flags & 0x80 ? 0x78 : 0x1f, user).text;
    } else {
        if (flags & ~15u) throw FileError(bad_flags, "invalid time format flags");
        format = locale_field(id, 0x1003, user).text;
    }
    if (custom) format = wide ? c.wide(custom) : utf16(c.narrow(custom));
    const auto st = c.arg(2) ? c.memory.read<SystemTime>(c.arg(2)) : local_now();
    return output_string(c, c.arg(4), static_cast<int>(c.arg(5)), wide, picture(st, format, date, flags, id, user));
}

nls::DecimalFormat decimal_format(Call& c, Dword id, Va custom, bool currency, bool wide, bool user) {
    if (!custom) {
        const auto field = [&](Dword type) { return locale_field(id, type, user); };
        // Take defaults from the same fields exposed by GetLocaleInfo.
        return {*field(currency ? 0x19 : 0x11).number, *field(0x12).number,
                nls::grouping_from_locale(field(currency ? 0x18 : 0x10).text),
                *field(currency ? 0x1c : 0x1010).number, *field(0x1b).number,
                Text(field(currency ? 0x16 : 0xe).text),
                Text(field(currency ? 0x17 : 0xf).text), Text(field(0x14).text)};
    }

    // Win64 NUMBERFMT and CURRENCYFMT share their first 36 bytes. Do not
    // consume padding or require the currency tail for a number request.
    struct GuestFormat {
        Dword digits, leading_zero, grouping, padding;
        Va decimal, thousands;
        Dword negative_order, positive_order;
        Va symbol;
    } guest{};
    static_assert(offsetof(GuestFormat, positive_order) == 36 && sizeof(GuestFormat) == 48);
    c.memory.read(custom, &guest, currency ? sizeof(guest) : offsetof(GuestFormat, positive_order));
    auto component = [&](Va pointer, std::size_t limit) {
        auto text = bounded_string(c, pointer, wide, limit);
        if (wide) (void)utf8(text); // Validate surrogate pairs before repeating a separator.
        return text;
    };
    return {guest.digits, guest.leading_zero, guest.grouping, guest.negative_order, guest.positive_order,
            component(guest.decimal, 3), component(guest.thousands, 3),
            currency ? component(guest.symbol, 12) : Text{}};
}

Va format_value(Call& c, bool currency, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
    const auto flags = static_cast<Dword>(c.arg(1)) & ~use_acp;
    const auto input = c.arg(2), custom = c.arg(3), output = c.arg(4);
    const auto capacity = static_cast<int>(c.arg(5));
    if ((flags & ~no_override) || (custom && flags)) throw FileError(bad_flags, "invalid number format flags");
    if (capacity && input == output) throw FileError(invalid, "overlapping number buffers");
    const auto value = bounded_string(c, input, wide, 32767);
    const auto format = decimal_format(c, id, custom, currency, wide, !(flags & no_override));
    const auto result = nls::format_decimal(value, format, currency);
    if (!result) throw FileError(invalid, "invalid decimal or format");
    return output_string(c, output, capacity, wide, *result);
}

// Each enumeration owns a temporary guest page, including reentrant calls.
// Memory::map claims a free page atomically, so no lock crosses guest code.
class Enumeration {
    Call& call;
    Va callback;
    bool wide;
    Va address = 0x62000000000;

public:
    Enumeration(Call& c, bool unicode) : call(c), callback(c.arg(0)), wide(unicode) {
        if (!callback) throw FileError(invalid, "missing NLS callback");
        if (!(c.memory.rights(callback) & Execute) && !(callback >= service_base && callback < return_pc))
            throw FileError(998, "inaccessible NLS callback");
        while (address < 0x62001000000) {
            const auto part = call.memory.region(address);
            if (part.allocation_base) {
                address = part.end;
                continue;
            }
            try {
                call.memory.map(address, page_size, Read | Write);
                return;
            } catch (const std::system_error&) { break; }
            catch (const std::runtime_error&) {
                // A concurrent allocation won the race since region().
                address += page_size;
            }
        }
        throw FileError(8, "no space for NLS callback");
    }
    Enumeration(const Enumeration&) = delete;
    ~Enumeration() { call.memory.unmap(address, page_size); }

    template<typename... Args> bool emit(View text, Args... extra) {
        output_string(call, address, page_size / (wide ? 2 : 1), wide, text);
        const std::array<Va,1 + sizeof...(extra)> args{address, static_cast<Va>(extra)...};
        return static_cast<Dword>(call.callback(callback, args)) != 0;
    }

    // For callbacks whose text is not the first argument.
    Va place(View text, unsigned slot = 0) {
        constexpr unsigned size = page_size / 4;
        const auto target = address + slot * size;
        output_string(call, target, size / (wide ? 2 : 1), wide, text);
        return target;
    }
    bool visit(std::initializer_list<Va> args) {
        return static_cast<Dword>(call.callback(callback, std::vector<Va>(args))) != 0;
    }
};

Text hexadecimal(Dword value, int digits) {
    Text text;
    for (int shift = digits * 4 - 4; shift >= 0; shift -= 4) text += u"0123456789ABCDEF"[(value >> shift) & 15];
    return text;
}

// The seventeen language groups (LGRPID_*), which collect the locales that
// share a script. All of them are installed.
constexpr View language_groups[]{
    u"Western Europe", u"Central Europe", u"Baltic", u"Greek", u"Cyrillic", u"Turkic", u"Japanese", u"Korean",
    u"Traditional Chinese", u"Simplified Chinese", u"Thai", u"Hebrew", u"Arabic", u"Vietnamese", u"Indic",
    u"Georgian", u"Armenian"};

Dword language_group(Dword id) {
    const auto page = id == en_us ? 1252 : locales::field(id, 0x1004)->number.value_or(0);
    switch (page) {
    case 1252: return 1;  case 1250: return 2;  case 1257: return 3;  case 1253: return 4;
    case 1251: return 5;  case 1254: return 6;  case 932: return 7;   case 949: return 8;
    case 950: return 9;   case 936: return 10;  case 874: return 11;  case 1255: return 12;
    case 1256: return 13; case 1258: return 14;
    }
    switch (id & 0x3ff) { // languages that have only Unicode
    case 0x37: return 16;
    case 0x2b: return 17;
    case 0x39: case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c:
    case 0x4d: case 0x4e: case 0x4f: case 0x57: case 0x61: return 15;
    }
    return 0;
}

Va language_group_api(Call& c, std::string_view name, bool wide) {
    constexpr Dword installed = 1, supported = 2, groups = std::size(language_groups);
    if (name == "IsValidLanguageGroup") {
        const auto group = static_cast<Dword>(c.arg(0)), flags = static_cast<Dword>(c.arg(1));
        return group && group <= groups && (flags == installed || flags == supported);
    }
    if (name.starts_with("EnumSystem")) { // (callback, flags, parameter)
        auto flags = static_cast<Dword>(c.arg(1));
        if (!c.arg(0)) throw FileError(invalid, "missing language group callback");
        if (!flags) flags = installed;
        if (flags != installed && flags != supported) throw FileError(bad_flags, "invalid language group flags");
        Enumeration items(c, wide);
        for (Dword group = 1; group <= groups; ++group) {
            const auto number = items.place(hexadecimal(group, group > 15 ? 2 : 1));
            if (!items.visit({group, number, items.place(language_groups[group - 1], 1), flags, c.arg(2)})) break;
        }
        return 1;
    }
    // (callback, group, reserved, parameter)
    const auto group = static_cast<Dword>(c.arg(1));
    if (!c.arg(0) || !group || group > groups || static_cast<Dword>(c.arg(2)))
        throw FileError(invalid, "invalid language group enumeration");
    Enumeration items(c, wide);
    auto emit = [&](Dword id) { return items.visit({group, id, items.place(hexadecimal(id, 8)), c.arg(3)}); };
    if (group == 1 && !emit(en_us)) return 1;
    locales::each([&](Dword id) {
        return id == en_us || locales::neutral(id) || language_group(id) != group || emit(id);
    });
    return 1;
}

Va enumerate_system(Call& c, bool locales, bool extended, bool wide) {
    constexpr Dword installed = 1, supported = 2, alternate = 4;
    constexpr Dword windows = 1, supplemental = 2, neutral_data = 0x10, specific_data = 0x20;
    const auto flags = static_cast<Dword>(c.arg(1));
    const auto context = extended ? c.arg(2) : 0;
    if (!c.arg(0) || (extended && c.arg(3))) throw FileError(invalid, "invalid NLS enumeration arguments");
    if (!locales) {
        if (flags != installed && flags != supported) throw FileError(bad_flags, "invalid code page flags");
    } else if (extended) {
        if (flags & ~(windows | supplemental | alternate | neutral_data | specific_data))
            throw FileError(bad_flags, "invalid locale enumeration flags");
        if ((flags & (windows | supplemental | alternate)) && !(flags & windows)) return 1;
    } else {
        if ((flags & ~(installed | supported | alternate)) || ((flags & installed) && (flags & supported)))
            throw FileError(bad_flags, "invalid LCID enumeration flags");
    }
    Enumeration items(c, wide);
    if (!locales) {
        for (const auto page : TextPage::all()) {
            const auto digits = std::to_string(page);
            if (!items.emit(std::u16string(digits.begin(),digits.end()))) break;
        }
    } else if (!extended) {
        bool more = true;
        auto emit = [&](Dword id) {
            return more = items.emit(hexadecimal(id, 8));
        };
        if (flags != alternate) emit(en_us);
        if (more && (flags & supported))
            locales::each([&](Dword id) { return id == en_us || locales::neutral(id) || emit(id); });
        if (more && (flags & alternate)) locales::each_sort([&](Dword id) { return id <= 0xffff || emit(id); });
    } else {
        const auto kinds = flags & (neutral_data | specific_data);
        if ((!kinds || (kinds & neutral_data)) &&
            !items.emit(name_for(neutral, allow_neutral), windows | neutral_data, context))
            return 1;
        if ((!kinds || (kinds & specific_data)) && !items.emit(name_for(en_us, 0), windows | specific_data, context))
            return 1;
        locales::each([&](Dword id) {
            const auto kind = locales::neutral(id) ? neutral_data : specific_data;
            if (id == en_us || id == neutral || (kinds && !(kinds & kind))) return true;
            return items.emit(locales::name(id), windows | kind, context);
        });
    }
    return 1; // A callback returning FALSE requests a successful early stop.
}

Va enumerate_formats(Call& c, std::string_view name, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(1)) : locale_id(static_cast<Dword>(c.arg(1)));
    const auto flags = static_cast<Dword>(c.arg(2)) & ~use_acp;
    const bool date = name.starts_with("EnumDateFormats");
    Dword field;
    if (date) {
        switch (flags) {
        case 0: case 1: field = 0x1f; break;
        case 2: field = 0x20; break;
        case 8: field = 0x1006; break;
        case 0x80: field = 0x78; break;
        default: throw FileError(bad_flags, "invalid date enumeration flags");
        }
    } else {
        if (flags && (!wide || flags != 2)) throw FileError(bad_flags, "invalid time enumeration flags");
        field = flags ? 0x79 : 0x1003;
    }
    // This profile defines one pattern per category and one calendar.
    // Only the locale-name APIs take LPARAM. Date ExA/W also supply CALID.
    Enumeration items(c, wide);
    const auto pattern = locale_field(id, field).text;
    if (name.starts_with("EnumDateFormatsEx")) {
        const auto calendar = *locale_field(id, 0x1009).number;
        if (extended) items.emit(pattern, calendar, c.arg(3));
        else items.emit(pattern, calendar);
    } else if (extended) items.emit(pattern, c.arg(3));
    else items.emit(pattern);
    return 1;
}

// Mapping and comparison are linguistic operations. Keep their explicit
// guest locale separate from CompareStringOrdinal's binary UTF-16 ordering.
using LocalString = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>,decltype(&CFRelease)>;
using LocalLocale = std::unique_ptr<std::remove_pointer_t<CFLocaleRef>,decltype(&CFRelease)>;

Text read_text(Call& c, unsigned at, bool wide) {
    constexpr int limit = 1 << 24;
    auto ptr = c.arg(at);
    const auto count = static_cast<int>(c.arg(at+1));
    if (!ptr || count > limit) throw FileError(invalid,"invalid locale string");
    if (count < 0) return wide ? c.wide(ptr,limit) : utf16(c.narrow(ptr,limit));
    if (wide) {
        Text text(count,0);
        if (count) c.memory.read(ptr,text.data(),count*2);
        return text;
    }
    std::string bytes(count,0);
    if (count) c.memory.read(ptr,bytes.data(),count);
    return utf16(bytes);
}

LocalString local_string(View text) {
    LocalString result(CFStringCreateMutable(nullptr,0),CFRelease);
    if (!result) throw FileError(8,"cannot allocate locale string");
    if (!text.empty())
        CFStringAppendCharacters(result.get(),reinterpret_cast<const UniChar*>(text.data()),text.size());
    return result;
}

void transform(CFMutableStringRef text, CFStringRef operation, bool reverse = false) {
    if (!CFStringTransform(text,nullptr,operation,reverse))
        throw FileError(1113,"unsupported Unicode transformation");
}

using collation::symbol;

// Arrows and box lines have a form of the other width that Windows does not use.
Text change_width(View text, bool full) {
    const auto kept = [](char16_t ch) { return (ch >= 0x2190 && ch <= 0x25ff) || (ch >= 0xffe8 && ch <= 0xffee); };
    Text result;
    for (std::size_t i = 0; i < text.size();) {
        const bool keep = kept(text[i]);
        auto end = i + 1;
        while (end < text.size() && kept(text[end]) == keep) ++end;
        auto part = local_string(text.substr(i,end-i));
        if (!keep) transform(part.get(),kCFStringTransformFullwidthHalfwidth,full);
        const auto at = result.size();
        result.resize(at + CFStringGetLength(part.get()));
        CFStringGetCharacters(part.get(),CFRangeMake(0,result.size() - at),reinterpret_cast<UniChar*>(result.data() + at));
        i = end;
    }
    return result;
}

// LCMAP_SORTKEY: a string of bytes whatever the form of the function. A short
// buffer receives the levels that fit.
Va sort_key(Call& c, bool wide, std::string_view locale, Dword flags) {
    constexpr Dword reverse = 0x800, key = 0x400;
    if (flags & ~(collation::all_flags | reverse | key)) throw FileError(bad_flags,"invalid sort key flags");
    const auto dst = c.arg(4);
    const auto capacity = static_cast<int>(c.arg(5));
    if (!static_cast<int>(c.arg(3)) || capacity < 0 || (capacity && !dst) || (dst && dst == c.arg(2)))
        throw FileError(invalid,"invalid sort key buffer");
    auto result = collation::key(read_text(c,2,wide),flags & collation::all_flags,locale);
    if (flags & reverse)
        for (std::size_t i = 0; i + 1 < result.size(); i += 2) std::swap(result[i],result[i+1]);
    if (!capacity) return result.size();
    if (static_cast<std::size_t>(capacity) < result.size()) {
        const auto end = result.rfind('\1',capacity - 1);
        if (end != std::string::npos) c.memory.write(dst,result.data(),end + 1);
        throw FileError(insufficient,"short sort key buffer");
    }
    c.memory.write(dst,result.data(),result.size());
    return result.size();
}

// One character becomes one character: \u00df stays when made upper case.
void change_case(Text& text, bool upper, bool dotted) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        auto& ch = text[i];
        if (dotted && (upper ? ch == u'i' || ch == 0x131 : ch == u'I' || ch == 0x130)) {
            ch = upper ? (ch == u'i' ? 0x130 : u'I') : ch == u'I' ? 0x131 : u'i';
        } else if ((ch & 0xfc00) == 0xd800 && i + 1 < text.size() && (text[i+1] & 0xfc00) == 0xdc00) {
            const auto point = 0x10000 + ((ch & 0x3ff) << 10) + (text[i+1] & 0x3ff);
            const auto other = (upper ? u_toupper(point) : u_tolower(point)) - 0x10000;
            ch = char16_t(0xd800 + (other >> 10));
            text[++i] = char16_t(0xdc00 + (other & 0x3ff));
        } else {
            ch = win64::Text::change_case(ch,upper);
        }
    }
}

Va map_string(Call& c, bool wide, Dword id, const LocaleNameAscii& sort_name, Dword flags) {
    constexpr Dword lower=0x100, upper=0x200, reverse=0x800, hiragana=0x100000, katakana=0x200000;
    constexpr Dword half=0x400000, full=0x800000, linguistic=0x1000000, accents=2, symbols=4;
    const auto which = flags & (lower|upper);
    const auto dst = c.arg(4);
    const auto count = static_cast<int>(c.arg(3)), capacity = static_cast<int>(c.arg(5));
    if (!count || (dst && dst == c.arg(2) && which != lower && which != upper))
        throw FileError(invalid,"invalid mapping buffer");
    if (!(flags & ~linguistic) || (!wide && which == (lower|upper)) ||
        (flags & ~(lower|upper|reverse|hiragana|katakana|half|full|linguistic|accents|symbols)) ||
        ((flags & (symbols|accents)) && (flags & ~(symbols|accents|reverse))) ||
        ((flags & linguistic) && !which) || ((flags & hiragana) && (flags & katakana)) ||
        ((flags & half) && (flags & full))) throw FileError(bad_flags,"invalid mapping flags");
    LocaleInput input;
    input.read(c, 2, wide);
    const bool dotted = (flags & linguistic) && is_turkic_name(sort_name.sv);
    // Zero-allocation ASCII fast path: skips CFLocaleCreate, CFStringCreateMutable,
    // and heap buffers for the dominant LCMAP_LOWERCASE / LCMAP_UPPERCASE calls.
    if (input.ascii && !dotted && !(flags & (accents | half | full | symbols)) &&
        which != (lower | upper) && (wide || !(flags & reverse))) {
        const auto in = input.view();
        const auto out_len = in.size() + (count < 0 ? 1u : 0u);
        check_output(dst, capacity, out_len);
        if (!capacity || !out_len) return out_len;
        const bool to_lower = which == lower;
        const bool to_upper = which == upper;
        const bool do_rev = (flags & reverse) != 0;
        if (wide) {
            auto transform_unit = [&](char16_t ch) noexcept -> char16_t {
                if (to_lower) { if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32); }
                else if (to_upper) { if (ch >= u'a' && ch <= u'z') ch = static_cast<char16_t>(ch - 32); }
                if (do_rev) ch = __builtin_bswap16(ch);
                return ch;
            };
            if (out_len <= 512) {
                std::array<char16_t, 512> out;
                for (std::size_t i = 0; i < in.size(); ++i) out[i] = transform_unit(in[i]);
                if (count < 0) out[in.size()] = 0;
                c.memory.write(dst, out.data(), out_len * 2);
            } else {
                c.memory.check_write(dst, out_len * 2);
                std::array<char16_t, 512> out;
                for (std::size_t pos = 0; pos < in.size(); pos += out.size()) {
                    const auto chunk = std::min(out.size(), in.size() - pos);
                    for (std::size_t i = 0; i < chunk; ++i) out[i] = transform_unit(in[pos + i]);
                    c.memory.write(dst + pos * 2, out.data(), chunk * 2);
                }
                if (count < 0) c.memory.write<char16_t>(dst + in.size() * 2, 0);
            }
            return out_len;
        }
        auto transform_byte = [&](char16_t ch) noexcept -> char {
            if (to_lower) { if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32); }
            else if (to_upper) { if (ch >= u'a' && ch <= u'z') ch = static_cast<char16_t>(ch - 32); }
            return static_cast<char>(ch);
        };
        if (out_len <= 512) {
            std::array<char, 512> out;
            for (std::size_t i = 0; i < in.size(); ++i) out[i] = transform_byte(in[i]);
            if (count < 0) out[in.size()] = '\0';
            c.memory.write(dst, out.data(), out_len);
        } else {
            c.memory.check_write(dst, out_len);
            std::array<char, 512> out;
            for (std::size_t pos = 0; pos < in.size(); pos += out.size()) {
                const auto chunk = std::min(out.size(), in.size() - pos);
                for (std::size_t i = 0; i < chunk; ++i) out[i] = transform_byte(in[pos + i]);
                c.memory.write(dst + pos, out.data(), chunk);
            }
            if (count < 0) c.memory.write<char>(dst + in.size(), '\0');
        }
        return out_len;
    }
    Text text = input.data == input.heap.data() ? std::move(input.heap) : Text(input.view());
    if (flags & symbols) std::erase_if(text,symbol);
    if (flags & full) text = change_width(text,true);
    if (flags & hiragana)
        for (auto& ch : text) if ((ch >= 0x30a1 && ch <= 0x30f6) || ch == 0x30fd || ch == 0x30fe) ch -= 0x60;
    if (flags & katakana)
        for (auto& ch : text) if ((ch >= 0x3041 && ch <= 0x3096) || ch == 0x309d || ch == 0x309e) ch += 0x60;
    if (flags & half) text = change_width(text,false);
    if ((flags & accents) || which == (lower|upper)) {
        auto mapped = local_string(text);
        if (flags & accents) transform(mapped.get(),kCFStringTransformStripCombiningMarks);
        if (which == (lower|upper)) {
            const auto host = CFStringCreateWithCString(nullptr,sort_name.c_str(),kCFStringEncodingUTF8);
            LocalLocale locale(CFLocaleCreate(nullptr,id == invariant ? CFSTR("en_US_POSIX") : host),CFRelease);
            CFRelease(host);
            if (!locale) throw FileError(8,"cannot allocate guest locale");
            CFStringCapitalize(mapped.get(),locale.get());
        }
        text.resize(CFStringGetLength(mapped.get()));
        if (!text.empty()) CFStringGetCharacters(mapped.get(),CFRangeMake(0,text.size()),
                                                 reinterpret_cast<UniChar*>(text.data()));
    }
    if (which == lower || which == upper) change_case(text,which == upper,dotted);
    if (flags & reverse) for (auto& ch : text) ch = __builtin_bswap16(ch);
    if (count < 0) text += u'\0';
    if (wide) {
        check_output(dst,capacity,text.size());
        if (capacity && !text.empty()) c.memory.write(dst,text.data(),text.size()*2);
        return text.size();
    }
    const auto bytes = utf8(text);
    check_output(dst,capacity,bytes.size());
    if (capacity && !bytes.empty()) c.memory.write(dst,bytes.data(),bytes.size());
    return bytes.size();
}

// FindNLSString[Ex](locale, flags, source, count, value, count, found, ...):
// a linguistic search returning the match index and its source length.
Va find_string(Call& c, CFLocaleRef locale, Dword flags) {
    constexpr Dword nocase=1, accents=2, symbols=4, linguistic_case=0x10, diacritics=0x20,
        kana=0x10000, width=0x20000, casing=0x08000000;
    constexpr Dword starts=0x00100000, ends=0x00200000, from_start=0x00400000, from_end=0x00800000;
    const auto direction = flags & (starts|ends|from_start|from_end);
    if ((flags & ~(nocase|accents|symbols|linguistic_case|diacritics|kana|width|casing|direction)) ||
        (direction && std::popcount(direction) != 1))
        throw FileError(bad_flags,"unsupported search flags");
    // Ignored characters are removed; `origin` maps back to source units.
    std::vector<std::size_t> origin;
    if (static_cast<int>(c.arg(3)) < -1 || static_cast<int>(c.arg(5)) < -1) throw FileError(invalid,"invalid search length");
    auto read = [&](unsigned at, bool source) {
        auto text = read_text(c,at,true);
        Text kept;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto ch = text[i];
            if (ch == 0x640 || ((flags & symbols) && symbol(ch))) continue;
            kept += ch;
            if (source) origin.push_back(i);
        }
        if (source) origin.push_back(text.size());
        auto value = local_string(kept);
        if (flags & kana) transform(value.get(),kCFStringTransformHiraganaKatakana);
        return value;
    };
    auto source = read(2,true), value = read(4,false);
    CFStringCompareFlags options = kCFCompareNonliteral;
    if (flags & (nocase|linguistic_case)) options |= kCFCompareCaseInsensitive;
    if (flags & (accents|diacritics)) options |= kCFCompareDiacriticInsensitive;
    if (flags & width) options |= kCFCompareWidthInsensitive;
    if (direction == starts || direction == ends) options |= kCFCompareAnchored;
    if (direction == ends || direction == from_end) options |= kCFCompareBackwards;
    const auto length = CFStringGetLength(source.get());
    CFRange found{};
    c.error(0);
    if (!CFStringGetLength(value.get())) {
        found = CFRangeMake(options & kCFCompareBackwards ? length : 0,0);
    } else if (!CFStringFindWithOptionsAndLocale(source.get(),value.get(),CFRangeMake(0,length),options,locale,&found)) {
        return UINT32_MAX;
    }
    const auto first = origin[found.location];
    const auto last = found.length ? origin[found.location + found.length - 1] + 1 : first;
    if (c.arg(6)) c.memory.write<std::int32_t>(c.arg(6),static_cast<std::int32_t>(last - first));
    return first;
}

// Zero-allocation ASCII word/string sort matching collation::compare_plain bit-for-bit.
int compare_ascii_fast(View a, View b, Dword flags) {
    static constexpr auto weights = [] {
        constexpr View syms = u" \t\n\v\f\r!\"#$%&()*,./:;?@[\\]^_`{|}~+<=>";
        std::array<std::uint8_t, 128> all{};
        for (std::size_t i = 0; i < syms.size(); ++i) all[syms[i]] = static_cast<std::uint8_t>(0x80 + i);
        for (unsigned i = 0; i < 10; ++i) all['0' + i] = static_cast<std::uint8_t>(0xb0 + i);
        for (unsigned i = 0; i < 26; ++i) all['a' + i] = all['A' + i] = static_cast<std::uint8_t>(0xc0 + i);
        return all;
    }();
    static constexpr auto asides = [] {
        std::array<std::uint8_t, 128> all{};
        for (unsigned ch = 1; ch < 0x20; ++ch) {
            if (ch < 9 || ch > 13) all[ch] = static_cast<std::uint8_t>(ch + 2);
        }
        all[0x7f] = 0x22;
        all['\''] = 0x50;
        all['-'] = 0x60;
        return all;
    }();

    // Skip identical ASCII prefix: both sides emit identical weights, case, and specials.
    const auto min_len = std::min(a.size(), b.size());
    std::size_t prefix = 0;
    while (prefix + 4 <= min_len) {
        std::uint64_t wa, wb;
        std::memcpy(&wa, a.data() + prefix, 8);
        std::memcpy(&wb, b.data() + prefix, 8);
        if (wa != wb) break;
        prefix += 4;
    }
    while (prefix < min_len && a[prefix] == b[prefix]) ++prefix;
    a.remove_prefix(prefix);
    b.remove_prefix(prefix);

    struct Aside {
        std::size_t position{};
        std::uint8_t weight{};
        bool operator==(const Aside&) const = default;
    };
    struct Reader {
        View text;
        Dword flags;
        std::size_t at{}, kept{}, special_len{};
        std::array<Aside, 64> special_buf;
        std::vector<Aside> special_heap;

        Reader(View t, Dword f) noexcept : text(t), flags(f) {}

        void push_aside(std::size_t pos, std::uint8_t w) {
            if (special_heap.empty() && special_len < special_buf.size()) {
                special_buf[special_len++] = {pos, w};
                return;
            }
            if (special_heap.empty()) {
                special_heap.assign(special_buf.begin(), special_buf.end());
            }
            special_heap.push_back({pos, w});
            special_len = special_heap.size();
        }
        const Aside* specials() const noexcept {
            return special_heap.empty() ? special_buf.data() : special_heap.data();
        }
        unsigned next(bool& upper) {
            while (at < text.size()) {
                const auto ch = text[at++];
                if (!ch) continue;
                unsigned weight = weights[ch];
                if (weight < 0xb0 && (flags & collation::ignore_symbols)) continue;
                if (!weight) {
                    weight = asides[ch];
                    if (!(flags & collation::string_sort)) {
                        push_aside(kept, static_cast<std::uint8_t>(weight));
                        continue;
                    }
                }
                ++kept;
                upper = ch >= u'A' && ch <= u'Z';
                return weight;
            }
            return 0;
        }
    };
    Reader left{a, flags}, right{b, flags};
    int by_case = 0;
    for (;;) {
        bool upper_left = false, upper_right = false;
        const auto x = left.next(upper_left), y = right.next(upper_right);
        if (x != y) return x < y ? -1 : 1;
        if (!x) break;
        if (!by_case) by_case = int(upper_left) - int(upper_right);
    }
    if (by_case && !(flags & (collation::ignore_case | collation::linguistic_ignore_case))) return by_case;
    const auto common = std::min(left.special_len, right.special_len);
    const auto* ls = left.specials();
    const auto* rs = right.specials();
    for (std::size_t i = 0; i < common; ++i) {
        const auto &x = ls[i], &y = rs[i];
        if (x == y) continue;
        return x.position != y.position ? (x.position < y.position ? -1 : 1) : x.weight < y.weight ? -1 : 1;
    }
    return int(left.special_len > common) - int(right.special_len > common);
}

Va compare_strings(Call& c, bool wide, std::string_view locale, Dword flags) {
    if ((flags & ~collation::all_flags) || (!wide && (flags & collation::digits_as_numbers)))
        throw FileError(bad_flags,"unsupported comparison flags");
    // A count may reach past the memory of a string whose difference comes
    // before that.
    bool complete = true;
    auto read = [&](unsigned at, LocaleInput& out) {
        try { out.read(c, at, wide); }
        catch (const MemoryFault&) {
            if (!wide || static_cast<int>(c.arg(at+1)) < 0) throw;
            out.heap.clear();
            try {
                for (auto address = c.arg(at);; address += 2) out.heap += c.memory.read<char16_t>(address);
            } catch (const MemoryFault&) {}
            if (out.heap.empty()) throw;
            out.data = out.heap.data();
            out.size = out.heap.size();
            out.ascii = is_ascii_wide(out.data, out.size);
            complete = false;
        }
    };
    LocaleInput a, b;
    read(2, a);
    read(4, b);
    const auto va = a.view(), vb = b.view();
    int order;
    if (va == vb) order = 0;
    else if (a.ascii && b.ascii && !(flags & (collation::digits_as_numbers | collation::linguistic_casing)))
        order = compare_ascii_fast(va, vb, flags);
    else order = collation::compare(va, vb, flags, locale);
    if (!order && !complete) throw FileError(998,"inaccessible comparison string");
    return order < 0 ? 1 : order > 0 ? 3 : 2;
}

// CALTYPE values of the Gregorian calendar (CAL_GREGORIAN, 1), the only
// calendar of this locale profile. Names and patterns are the locale's own.
// https://learn.microsoft.com/windows/win32/intl/calendar-type-information
std::optional<Field> calendar_field(Dword id, Dword type) {
    if (type >= 0x07 && type <= 0x0d) return locale_field(id, 0x2a + type - 0x07);
    if (type >= 0x0e && type <= 0x14) return locale_field(id, 0x31 + type - 0x0e);
    if (type >= 0x15 && type <= 0x20) return locale_field(id, 0x38 + type - 0x15);
    if (type >= 0x22 && type <= 0x2d) return locale_field(id, 0x44 + type - 0x22);
    if (type >= 0x31 && type <= 0x37) return locale_field(id, 0x60 + type - 0x31);
    switch (type) {
    case 0x01: return Field{u"1", 1};                 // CAL_ICALINTVALUE
    case 0x02: return Field{u"Gregorian Calendar"};   // CAL_SCALNAME
    case 0x03: return Field{u"0", 0};                 // CAL_IYEAROFFSETRANGE
    case 0x04: case 0x3b: return Field{u"A.D."};      // CAL_SERASTRING, CAL_SENGLISHERANAME
    case 0x39: case 0x3c: return Field{u"AD"};        // abbreviated era names
    case 0x05: return locale_field(id, 0x1f);         // CAL_SSHORTDATE
    case 0x06: return locale_field(id, 0x20);         // CAL_SLONGDATE
    case 0x21: case 0x2e: return Field{u""};          // thirteenth month
    case 0x2f: return locale_field(id, 0x1006);       // CAL_SYEARMONTH
    case 0x30: return Field{u"2049", 2049};           // CAL_ITWODIGITYEARMAX
    case 0x38: case 0x3a: return Field{u"MMMM d"};    // CAL_SMONTHDAY, CAL_SRELATIVELONGDATE
    default: return std::nullopt;
    }
}

constexpr Dword all_calendars = 0xffffffffu, gregorian = 1;
constexpr Dword cal_return_number = 0x20000000u, cal_flags = 0x80000000u | 0x40000000u | 0x10000000u;

// GetCalendarInfoEx(name, calendar, reserved, type, data, count, value) and
// GetCalendarInfo{W,A}(lcid, calendar, type, data, count, value).
Va calendar_info(Call& c, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
    const unsigned at = extended ? 3 : 2;
    const auto type = static_cast<Dword>(c.arg(at));
    // Every calendar has the last year of a two-digit range.
    const bool window = (type & 0xffff) == 0x30 && static_cast<Dword>(c.arg(1))-1 < 23;
    if ((static_cast<Dword>(c.arg(1)) != gregorian && !window) || (extended && c.arg(2)))
        throw FileError(invalid, "unsupported calendar");
    const auto field = calendar_field(id, type & ~(cal_return_number | cal_flags));
    if (!field) throw FileError(bad_flags, "unsupported calendar field");
    const auto output = c.arg(at + 1), value = c.arg(at + 3);
    const auto capacity = static_cast<int>(c.arg(at + 2));
    if (!(type & cal_return_number)) return output_string(c, output, capacity, wide, field->text);
    if (!field->number) throw FileError(bad_flags, "nonnumeric calendar field");
    if (!value) throw FileError(invalid, "missing calendar value");
    c.memory.write(value, *field->number);
    return wide ? 2 : 4;
}

// EnumCalendarInfoExEx(proc, name, calendar, reserved, type, lParam).
Va enumerate_calendar(Call& c) {
    const auto id = locale_name(c, c.arg(1));
    const auto calendar = static_cast<Dword>(c.arg(2));
    if ((calendar != gregorian && calendar != all_calendars) || c.arg(3)) throw FileError(invalid, "unsupported calendar");
    const auto type = static_cast<Dword>(c.arg(4));
    const auto field = calendar_field(id, type & ~cal_flags);
    if (!field || (type & cal_return_number)) throw FileError(bad_flags, "unsupported calendar field");
    Enumeration items(c, true);
    items.emit(field->text, gregorian, 0, c.arg(5));
    return 1;
}

// Get{User,System,Thread}PreferredUILanguages(flags, count, buffer, size):
// the only UI language is en-US. The list is a double-null-terminated
// multi-string of names (MUI_LANGUAGE_NAME) or hexadecimal ids
// (MUI_LANGUAGE_ID).
Va preferred_languages(Call& c, bool thread, bool system) {
    constexpr Dword by_id = 4, by_name = 8, thread_flags = 0x10 | 0x20 | 0x40 | 0x80 | 0x100;
    const auto flags = static_cast<Dword>(c.arg(0));
    if ((flags & by_id) && (flags & by_name)) throw FileError(invalid, "conflicting language flags");
    // MUI_MACHINE_LANGUAGE_SETTINGS asks the system for the same list.
    if (flags & ~(by_id | by_name | (thread ? thread_flags : system ? 0x400u : 0u))) throw FileError(invalid, "invalid language flags");
    if (!c.arg(1) || !c.arg(3)) throw FileError(invalid, "missing language output");
    const View list = flags & by_id ? View(u"0409\0", 6) : View(u"en-US\0", 7);
    const auto capacity = c.memory.read<Dword>(c.arg(3));
    if (!c.arg(2) && capacity) throw FileError(invalid, "missing language buffer");
    if (c.arg(2) && capacity < list.size()) {
        c.memory.write(c.arg(3), static_cast<Dword>(list.size()));
        throw FileError(insufficient, "language buffer too small");
    }
    if (c.arg(2)) c.memory.write(c.arg(2), list.data(), list.size() * 2);
    c.memory.write(c.arg(1), Dword{1});
    c.memory.write(c.arg(3), static_cast<Dword>(list.size()));
    return 1;
}

Va locale_info(Call& c, Dword id, bool wide) {
    const auto flags = static_cast<Dword>(c.arg(1));
    if (!wide && (flags & 0x10000000u)) throw FileError(bad_flags, "genitive names need the wide form");
    const auto field = locale_field(id, flags & ~(no_override | use_acp | return_number), !(flags & no_override));
    const auto output = c.arg(2);
    const auto capacity = static_cast<int>(c.arg(3));
    if (!(flags & return_number)) {
        if (!wide && capacity > 0 && output) {
            // The narrow form fills even a buffer that is too short.
            if (is_ascii_wide(field.text.data(), field.text.size())) {
                if (field.text.size() >= static_cast<std::size_t>(capacity)) {
                    const auto n = static_cast<std::size_t>(capacity);
                    if (n <= 256) {
                        std::array<char, 256> buf;
                        for (std::size_t i = 0; i < n; ++i) buf[i] = static_cast<char>(field.text[i]);
                        c.memory.write(output, buf.data(), n);
                    } else {
                        std::string text(n, '\0');
                        for (std::size_t i = 0; i < n; ++i) text[i] = static_cast<char>(field.text[i]);
                        c.memory.write(output, text.data(), n);
                    }
                    throw FileError(insufficient, "short locale buffer");
                }
            } else {
                const auto text = utf8(field.text);
                if (text.size() >= static_cast<std::size_t>(capacity)) {
                    c.memory.write(output, text.data(), capacity);
                    throw FileError(insufficient, "short locale buffer");
                }
                c.memory.write(output, text.c_str(), text.size() + 1);
                return text.size() + 1;
            }
        }
        return output_string(c, output, capacity, wide, field.text);
    }
    if (!field.number) throw FileError(bad_flags, "nonnumeric locale field");
    const auto count = wide ? 2u : 4u;
    check_output(output, capacity, count);
    if (capacity) c.memory.write(output, *field.number);
    return count;
}

} // namespace

void Locale::bind(Reader reader) { changes().reader = std::move(reader); }
void Locale::change(unsigned type, std::u16string value) {
    (void)locale_field(en_us,type); // what the registry holds comes first
    changes().set(type,std::move(value));
}

bool Locale::supports(std::string_view name) {
    if (name.size() < 11) return false;
    switch (name[0]) {
    case 'C':
        return name == "CompareStringW" || name == "CompareStringA" || name == "CompareStringEx";
    case 'E':
        switch (name.size()) {
        case 16: return name == "EnumUILanguagesW" || name == "EnumUILanguagesA" ||
                        name == "EnumDateFormatsA" || name == "EnumDateFormatsW" ||
                        name == "EnumTimeFormatsA" || name == "EnumTimeFormatsW";
        case 17: return name == "EnumTimeFormatsEx";
        case 18: return name == "EnumSystemLocalesA" || name == "EnumSystemLocalesW" ||
                        name == "EnumDateFormatsExA" || name == "EnumDateFormatsExW";
        case 19: return name == "EnumSystemLocalesEx" || name == "EnumDateFormatsExEx";
        case 20: return name == "EnumSystemCodePagesA" || name == "EnumSystemCodePagesW" ||
                        name == "EnumCalendarInfoExEx";
        case 25: return name == "EnumSystemLanguageGroupsA" || name == "EnumSystemLanguageGroupsW" ||
                        name == "EnumLanguageGroupLocalesA" || name == "EnumLanguageGroupLocalesW";
        default: return false;
        }
    case 'F':
        return name == "FindNLSString" || name == "FindNLSStringEx";
    case 'G':
        switch (name.size()) {
        case 11: return name == "GetGeoInfoW" || name == "GetGeoInfoA";
        case 12: return name == "GetUserGeoID";
        case 14: return name == "GetLocaleInfoA" || name == "GetLocaleInfoW" ||
                        name == "GetDateFormatA" || name == "GetDateFormatW" ||
                        name == "GetTimeFormatA" || name == "GetTimeFormatW";
        case 15: return name == "GetLocaleInfoEx" || name == "GetDateFormatEx" ||
                        name == "GetTimeFormatEx" || name == "GetThreadLocale";
        case 16: return name == "GetNumberFormatA" || name == "GetNumberFormatW" ||
                        name == "GetCalendarInfoW" || name == "GetCalendarInfoA";
        case 17: return name == "GetNumberFormatEx" || name == "GetCalendarInfoEx";
        case 18: return name == "GetCurrencyFormatA" || name == "GetCurrencyFormatW" ||
                        name == "GetUserDefaultLCID";
        case 19: return name == "GetCurrencyFormatEx" || name == "GetThreadUILanguage";
        case 20: return name == "GetSystemDefaultLCID" || name == "GetUserDefaultLangID";
        case 22: return name == "GetSystemDefaultLangID";
        case 24: return name == "GetUserDefaultUILanguage" || name == "GetUserDefaultLocaleName";
        case 26: return name == "GetSystemDefaultUILanguage" || name == "GetSystemDefaultLocaleName";
        case 27: return name == "GetUserPreferredUILanguages";
        case 29: return name == "GetSystemPreferredUILanguages" || name == "GetThreadPreferredUILanguages";
        default: return false;
        }
    case 'I':
        return name == "IsValidLocale" || name == "IsValidLocaleName" || name == "IsValidLanguageGroup";
    case 'L':
        return name == "LCMapStringA" || name == "LCMapStringW" || name == "LCMapStringEx" ||
               name == "LocaleNameToLCID" || name == "LCIDToLocaleName";
    case 'R':
        return name == "ResolveLocaleName";
    case 'S':
        return name == "SetThreadUILanguage";
    default:
        return false;
    }
}

std::optional<Va> Locale::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try {
        // Fast path for the most frequent read-only default/query APIs.
        if (name == "GetUserDefaultLCID" || name == "GetSystemDefaultLCID" || name == "GetThreadLocale" ||
            name == "GetUserDefaultLangID" || name == "GetSystemDefaultLangID" ||
            name == "GetThreadUILanguage" || name == "GetUserDefaultUILanguage" ||
            name == "GetSystemDefaultUILanguage") return en_us;
        const bool extended = name.ends_with("Ex"), wide = !name.ends_with('A');
        if (name.starts_with("GetLocaleInfo")) {
            const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
            return locale_info(c, id, wide);
        }
        if (name.starts_with("LCMapString") || name.starts_with("CompareString")) {
            // The version and a sort handle change nothing. Only a comparison
            // looks at the reserved word.
            if (name == "CompareStringEx" && c.arg(7)) throw FileError(invalid, "reserved comparison argument");
            const auto flags = static_cast<Dword>(c.arg(1)) & ~use_acp;
            const bool independent = name == "LCMapStringEx" && !(flags & 0x700);
            const auto id = independent ? en_us :
                            extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
            const LocaleNameAscii sort_name(name_for(id, 0));
            if (name.starts_with("CompareString")) return compare_strings(c, wide, sort_name.sv, flags);
            if (flags & 0x400) return sort_key(c, wide, sort_name.sv, flags);
            return map_string(c, wide, id, sort_name, flags);
        }
        if (name.find("LanguageGroup") != name.npos) return language_group_api(c, name, wide);
        if (name.starts_with("EnumSystem"))
            return enumerate_system(c, name.starts_with("EnumSystemLocales"), extended, wide);
        if (name.starts_with("EnumDateFormats") || name.starts_with("EnumTimeFormats"))
            return enumerate_formats(c, name, extended, wide);
        if (name.starts_with("GetNumberFormat") || name.starts_with("GetCurrencyFormat"))
            return format_value(c, name.starts_with("GetCurrency"), extended, wide);
        if (name.starts_with("GetDateFormat") || name.starts_with("GetTimeFormat"))
            return format(c, name.starts_with("GetDate"), extended, wide);
        if (name.starts_with("FindNLSString")) {
            // The version, reserved and sort-handle arguments of the Ex form
            // carry no information here: a sort handle only caches lookups.
            const auto id = extended ? locale_name(c,c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
            LocalLocale locale(CFLocaleCreate(nullptr,id == invariant ? CFSTR("en_US_POSIX") : CFSTR("en_US")),CFRelease);
            if (!locale) throw FileError(8,"cannot allocate guest locale");
            return find_string(c,locale.get(),static_cast<Dword>(c.arg(1)));
        }
        if (name == "IsValidLocaleName") {
            if (!c.arg(0)) return 0;
            std::array<char16_t, 85> stack;
            std::u16string heap;
            const auto folded = read_folded_locale_name(c, c.arg(0), stack, heap);
            if (folded.starts_with(u'!')) return 0;
            return resolve_locale_name(folded) != 0;
        }
        if (name == "IsValidLocale") {
            const auto id = static_cast<Dword>(c.arg(0));
            return id && id != 0x400 && id != 0x800 && raw_locale(id) != 0;
        }
        if (name == "LocaleNameToLCID" || name == "LCIDToLocaleName") {
            const bool to_id = name == "LocaleNameToLCID";
            const auto flags = static_cast<Dword>(c.arg(to_id ? 1 : 3));
            if (flags & ~allow_neutral) throw FileError(bad_flags, "invalid locale flags");
            if (to_id) {
                const auto id = locale_name(c, c.arg(0));
                if (flags & allow_neutral || id == invariant) return id;
                return id == neutral ? en_us : locales::neutral(id) ? locales::specific(id) : id;
            }
            return output_string(c, c.arg(1), static_cast<int>(c.arg(2)), true,
                                 name_for(raw_locale(static_cast<Dword>(c.arg(0))), flags));
        }
        if (name.starts_with("GetCalendarInfo")) return calendar_info(c, extended, wide);
        if (name == "EnumCalendarInfoExEx") return enumerate_calendar(c);
        if (name.ends_with("PreferredUILanguages")) return preferred_languages(c, name.starts_with("GetThread"), name.starts_with("GetSystem"));
        if (name.starts_with("EnumUILanguages")) {
            // (callback, flags, lParam): the one installed UI language, as
            // an ID ("0409") by default or a name with MUI_LANGUAGE_NAME.
            constexpr Dword by_id = 4, by_name = 8, licensed = 0x10;
            const auto flags = static_cast<Dword>(c.arg(1));
            if (!c.arg(0)) throw FileError(invalid, "missing UI language callback");
            if ((flags & ~(by_id | by_name | licensed)) || (flags & by_id && flags & by_name))
                throw FileError(bad_flags, "invalid UI language flags");
            Enumeration items(c, wide);
            items.emit(flags & by_name ? View{u"en-US"} : View{u"0409"}, c.arg(2));
            return 1;
        }
        if (name == "SetThreadUILanguage") {
            // Only en-US resources exist; the request is acknowledged and
            // GetThreadUILanguage keeps reporting the installed language.
            const auto id = static_cast<std::uint16_t>(c.arg(0));
            return id ? id : en_us;
        }
        if (name == "ResolveLocaleName") {
            // (name, output, capacity): the closest supported specific
            // locale, or the invariant one for a language nobody knows.
            const auto output = c.arg(1);
            const auto capacity = static_cast<int>(c.arg(2));
            auto wanted = c.arg(0) ? bounded_string(c, c.arg(0), true, 84) : std::u16string{u"en-US"};
            if (wanted == u"!x-sys-default-locale") wanted = u"en-US";
            for (const auto ch : wanted)
                if (ch != u'-' && ch != u'_' && !(ch < 0x80 && std::isalnum(ch))) throw FileError(invalid, "invalid locale name");
            const auto id = locales::nearest(wanted);
            const auto result = id ? locales::name(locales::specific(id)) : View{};
            if (capacity > 0 && output && result.size() >= static_cast<std::size_t>(capacity)) {
                const auto part = std::u16string(result.substr(0, capacity - 1)) + u'\0';
                c.memory.write(output, part.data(), part.size() * 2);
            }
            return output_string(c, output, capacity, true, result);
        }
        if (name == "GetUserGeoID") {
            // The en-US user's nation is the United States (GEOID 244).
            // Other geographical classes are not configured.
            return static_cast<Dword>(c.arg(0)) == 16 ? 244 : 0xffffffffu; // GEOID_NOT_AVAILABLE
        }
        if (name == "GetGeoInfoW" || name == "GetGeoInfoA") {
            // Only the configured nation is known.
            if (static_cast<Dword>(c.arg(0)) != 244) throw FileError(87, "unknown GEOID");
            View value;
            switch (static_cast<Dword>(c.arg(1))) {
            case 1: value = u"244"; break;            // GEO_NATION
            case 4: value = u"US"; break;             // GEO_ISO2
            case 5: value = u"USA"; break;            // GEO_ISO3
            case 6: value = u"en-US"; break;          // GEO_RFC1766
            case 7: value = u"00000409"; break;       // GEO_LCID
            case 8: value = u"United States"; break;  // GEO_FRIENDLYNAME
            case 9: value = u"United States of America"; break; // GEO_OFFICIALNAME
            case 12: value = u"840"; break;           // GEO_ISO_UN_NUMBER
            default: throw FileError(1004, "unsupported GEOTYPE"); // ERROR_INVALID_FLAGS
            }
            return output_string(c, c.arg(2), static_cast<int>(c.arg(3)), wide, value);
        }
        if (name.ends_with("DefaultLocaleName"))
            return output_string(c, c.arg(0), static_cast<int>(c.arg(1)), true, u"en-US");
        return en_us;
    } catch (const FileError& e) {
        c.error(e.code);
        return name.starts_with("FindNLSString") ? UINT32_MAX : 0; // no position
    }
    catch (const MemoryFault&) {
        // Faults in guest callback code must propagate through the ABI bridge.
        if (name.starts_with("Enum")) throw;
        c.error(998);
        return 0;
    }
    catch (const std::bad_alloc&) { c.error(14); return 0; }
}

} // namespace transmute::win64
