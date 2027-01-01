#include "win64/runtime/crt_time.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/crt_locale.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/time_zone.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace transmute::win64::crt {
namespace {
using namespace std::chrono;
using Name = std::string_view;
using Seconds = std::int64_t;
using Word = std::uint16_t;
struct Error { unsigned number; };
constexpr unsigned invalid = 22, range = 34, bad_address = 14;
constexpr Seconds max32 = 2147471999;  // 2038-01-18 23:59:59 UTC, documented CRT cutoff.
constexpr Seconds max64 = 32535215999; // 3000-12-31 23:59:59 UTC.

struct Tm {
    std::int32_t sec, min, hour, mday, mon, year, wday, yday, isdst;
};
static_assert(sizeof(Tm) == 36);
constexpr Tm invalid_tm{-1, -1, -1, -1, -1, -1, -1, -1, -1};

enum class Op : std::uint8_t { now, fraction, split, make, difference, format, ascii, calendar, zone, reset, zone_name, unknown };
struct Service { Name name; Op op; };
constexpr Service services[]{
    {"time", Op::now}, {"_time32", Op::now}, {"_time64", Op::now},
    {"_ftime", Op::fraction}, {"_ftime32", Op::fraction}, {"_ftime64", Op::fraction},
    {"_ftime32_s", Op::fraction}, {"_ftime64_s", Op::fraction},
    {"gmtime", Op::split}, {"gmtime_s", Op::split}, {"_gmtime32", Op::split}, {"_gmtime64", Op::split},
    {"_gmtime32_s", Op::split}, {"_gmtime64_s", Op::split},
    {"localtime", Op::split}, {"localtime_s", Op::split}, {"_localtime32", Op::split}, {"_localtime64", Op::split},
    {"_localtime32_s", Op::split}, {"_localtime64_s", Op::split},
    {"mktime", Op::make}, {"_mktime32", Op::make}, {"_mktime64", Op::make},
    {"_mkgmtime", Op::make}, {"_mkgmtime32", Op::make}, {"_mkgmtime64", Op::make},
    {"difftime", Op::difference}, {"_difftime32", Op::difference}, {"_difftime64", Op::difference},
    {"strftime", Op::format}, {"wcsftime", Op::format},
    {"asctime", Op::ascii}, {"asctime_s", Op::ascii}, {"_wasctime", Op::ascii}, {"_wasctime_s", Op::ascii},
    {"ctime", Op::calendar}, {"ctime_s", Op::calendar}, {"_ctime32", Op::calendar}, {"_ctime64", Op::calendar},
    {"_ctime32_s", Op::calendar}, {"_ctime64_s", Op::calendar},
    {"_wctime", Op::calendar}, {"_wctime_s", Op::calendar}, {"_wctime32", Op::calendar}, {"_wctime64", Op::calendar},
    {"_wctime32_s", Op::calendar}, {"_wctime64_s", Op::calendar},
    {"_get_timezone", Op::zone}, {"_get_daylight", Op::zone}, {"_get_dstbias", Op::zone},
    {"_get_tzname", Op::zone_name}, {"_tzset", Op::reset}
};

constexpr Op lookup(Name name) {
    if (name.size() < 4 || name.size() > 14) return Op::unknown;
    switch (name[0]) {
    case 't': return name == "time" ? Op::now : Op::unknown;
    case 'g': return (name == "gmtime" || name == "gmtime_s") ? Op::split : Op::unknown;
    case 'l': return (name == "localtime" || name == "localtime_s") ? Op::split : Op::unknown;
    case 'm': return name == "mktime" ? Op::make : Op::unknown;
    case 'd': return name == "difftime" ? Op::difference : Op::unknown;
    case 's': return name == "strftime" ? Op::format : Op::unknown;
    case 'w': return name == "wcsftime" ? Op::format : Op::unknown;
    case 'a': return (name == "asctime" || name == "asctime_s") ? Op::ascii : Op::unknown;
    case 'c': return (name == "ctime" || name == "ctime_s") ? Op::calendar : Op::unknown;
    case '_':
        if (name == "_tzset") return Op::reset;
        if (name == "_time64" || name == "_time32") return Op::now;
        if (name == "_gmtime64" || name == "_gmtime32" || name == "_gmtime64_s" || name == "_gmtime32_s" ||
            name == "_localtime64" || name == "_localtime32" || name == "_localtime64_s" || name == "_localtime32_s")
            return Op::split;
        if (name == "_mktime64" || name == "_mktime32" || name == "_mkgmtime" ||
            name == "_mkgmtime64" || name == "_mkgmtime32")
            return Op::make;
        if (name == "_ftime" || name == "_ftime64" || name == "_ftime32" ||
            name == "_ftime64_s" || name == "_ftime32_s")
            return Op::fraction;
        for (auto service : services) if (service.name == name) return service.op;
        return Op::unknown;
    default: return Op::unknown;
    }
}
static_assert([] {
    for (auto s : services) if (lookup(s.name) != s.op) return false;
    return true;
}());

bool in_range(Seconds value, bool short_time) {
    return value >= 0 && value <= (short_time ? max32 : max64);
}

Seconds read_time(Memory& memory, Va address, bool short_time) {
    if (!address) throw Error{invalid};
    const Seconds value = short_time ? memory.read<std::int32_t>(address) : memory.read<Seconds>(address);
    if (!in_range(value, short_time)) throw Error{invalid};
    return value;
}

Tm split(Seconds value) {
    const auto instant = sys_seconds{seconds{value}};
    const auto date = floor<days>(instant);
    const year_month_day calendar{date};
    const hh_mm_ss clock{instant - date};
    const auto year_start = sys_days{calendar.year() / January / 1};
    return {int(clock.seconds().count()), int(clock.minutes().count()), int(clock.hours().count()),
            int(unsigned(calendar.day())), int(unsigned(calendar.month())) - 1, int(calendar.year()) - 1900,
            int(weekday{date}.c_encoding()), int((date - year_start).count()), 0};
}

Seconds normalize(const Tm& t) {
    // Normalize in 64 bits before narrowing to the calendar types. The
    // negative remainder correction is needed for January minus one month.
    auto month_index = t.mon % 12;
    Seconds y = Seconds(t.year) + 1900 + t.mon / 12;
    if (month_index < 0) { month_index += 12; --y; }
    if (y < -32767 || y > 32767) throw Error{invalid};
    const auto first = sys_days{year{int(y)} / month{unsigned(month_index + 1)} / 1};
    const Seconds days_since_epoch = first.time_since_epoch().count() + Seconds(t.mday) - 1;
    return ((days_since_epoch * 24 + t.hour) * 60 + t.min) * 60 + t.sec;
}

Seconds make(const Tm& t, bool short_time) {
    const auto value = normalize(t);
    if (!in_range(value, short_time)) throw Error{invalid};
    return value;
}

// The zone as _timezone, _daylight, _dstbias and _tzname describe it.
// `names` are kept optional/lazy so localtime/mktime/_ftime never heap-allocate them.
struct Zone {
    std::int32_t west{}, daylight{}, bias{}; // seconds
    std::array<std::string, 2> names{};
    bool american{}; // TZ gives no dates, so those of the United States hold
    ZoneRules rules{}; // the current ones of the system's zone, for every year

    // Whether a time, given as the zone's standard time, is within daylight
    // saving time.
    bool summer(Seconds standard) const {
        if (!daylight || (!american && !rules.changes())) return false;
        ZoneRules dates;
        dates.daylight_bias = bias / 60;
        dates.to_standard = rules.to_standard;
        dates.to_daylight = rules.to_daylight;
        if (american) {
            const auto y = split(standard).year + 1900;
            // Since 2007 from the second Sunday of March to the first of
            // November; before that, April's first to October's last.
            dates.to_daylight = {0, Word(y < 2007 ? 4 : 3), 0, Word(y < 2007 ? 1 : 2), 2};
            dates.to_standard = {0, Word(y < 2007 ? 10 : 11), 0, Word(y < 2007 ? 5 : 1), 2};
        }
        return zone_bias(dates, (standard + 11644473600) * 10000000, false).daylight;
    }
    Tm local(Seconds value) const {
        const auto standard = value - west;
        const bool dst = summer(standard);
        auto out = split(dst ? standard - bias : standard);
        out.isdst = dst;
        return out;
    }
    Seconds make(const Tm& t, bool short_time) const {
        auto value = normalize(t) + west;
        // A negative tm_isdst asks for the rules; a wall time that occurs
        // twice is then standard time.
        if (t.isdst > 0 || (t.isdst < 0 && summer(value - west))) value += bias;
        if (!in_range(value, short_time)) throw Error{invalid};
        return value;
    }
    void append_offset(bool dst, auto& out) const { // ISO 8601
        const auto minutes = -(west + (dst ? bias : 0)) / 60;
        const int abs_m = std::abs(minutes);
        const int hh = abs_m / 60, mm = abs_m % 60;
        const char text[5]{
            minutes < 0 ? '-' : '+',
            static_cast<char>('0' + hh / 10), static_cast<char>('0' + hh % 10),
            static_cast<char>('0' + mm / 10), static_cast<char>('0' + mm % 10)
        };
        out.append_ascii(text, 5);
    }
};

void validate(const Tm& t) {
    if (t.year < 0 || t.year > 8099 || t.mon < 0 || t.mon > 11 || t.mday < 1 || t.mday > 31 ||
        t.wday < 0 || t.wday > 6 || t.yday < 0 || t.yday > 365 || t.hour < 0 || t.hour > 23 ||
        t.min < 0 || t.min > 59 || t.sec < 0 || t.sec > 59 ||
        !(year{1900 + t.year} / month{unsigned(t.mon + 1)} / day{unsigned(t.mday)}).ok())
        throw Error{invalid};
}

std::pair<int, int> iso_week(const Tm& t) {
    // A week belongs to the year containing its Thursday. A Thursday's
    // zero-based day of year divided by seven is its zero-based ISO week.
    int y = t.year + 1900;
    int thursday = t.yday + 4 - (t.wday ? t.wday : 7);
    auto length = [](int value) { return year{value}.is_leap() ? 366 : 365; };
    if (thursday < 0) thursday += length(--y);
    else if (thursday >= length(y)) thursday -= length(y++);
    return {y, thursday / 7 + 1};
}

constexpr Name weekdays[]{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
constexpr Name months[]{"January", "February", "March", "April", "May", "June",
                        "July", "August", "September", "October", "November", "December"};

// Stack-backed output buffer avoiding heap allocations for strftime/asctime/ctime.
template<class Char, std::size_t StackCap = 256>
class TimeOut {
    std::array<Char, StackCap> local_;
    std::basic_string<Char> heap_;
    std::size_t size_{};
    bool spilled_{};

    void ensure(std::size_t extra) {
        if (spilled_) return;
        if (size_ + extra <= local_.size()) return;
        heap_.reserve(std::max<std::size_t>(local_.size() * 2, size_ + extra + 32));
        heap_.assign(local_.data(), size_);
        spilled_ = true;
    }

public:
    std::size_t size() const { return size_; }
    const Char* data() const { return spilled_ ? heap_.data() : local_.data(); }

    void push(Char c) {
        ensure(1);
        if (spilled_) heap_.push_back(c);
        else local_[size_] = c;
        ++size_;
    }
    void append_chars(const Char* s, std::size_t n) {
        if (!n) return;
        ensure(n);
        if (spilled_) heap_.append(s, n);
        else std::memcpy(local_.data() + size_, s, n * sizeof(Char));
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
    void append_ascii(std::string_view sv) { append_ascii(sv.data(), sv.size()); }
    void append_digits(int value, unsigned width, char pad = '0') {
        char buffer[16];
        const auto* end = std::to_chars(buffer, buffer + sizeof(buffer), value).ptr;
        const auto n = static_cast<unsigned>(end - buffer);
        if (n < width) {
            const unsigned pads = width - n;
            for (unsigned i = 0; i < pads; ++i) push(static_cast<Char>(pad));
        }
        append_ascii(buffer, n);
    }
};

template<class Out>
void append_field(Out& out, char code, bool alternate, const Tm& t, bool english) {
    const auto y = 1900 + t.year;
    const auto h = (t.hour + 11) % 12 + 1;
    const auto am = t.hour < 12 ? Name("AM") : Name("PM");
    auto number = [&](int value, unsigned width = 2) { out.append_digits(value, alternate ? 0 : width); };
    auto clock = [&](bool twelve, bool compact, bool no_hour_pad = false) {
        const auto width = compact ? 0u : 2u;
        out.append_digits(twelve ? h : t.hour, no_hour_pad ? 0 : width);
        out.push(':');
        out.append_digits(t.min, width);
        out.push(':');
        out.append_digits(t.sec, width);
        if (twelve) {
            out.push(' ');
            out.append_ascii(am);
        }
    };
    auto date = [&] {
        if (alternate) {
            out.append_ascii(weekdays[t.wday]);
            out.append_ascii(", ");
            out.append_ascii(months[t.mon]);
            out.push(' ');
            out.append_digits(t.mday, 0);
            out.append_ascii(", ");
            out.append_digits(y, 4);
            return;
        }
        const auto width = english ? 0u : 2u;
        out.append_digits(t.mon + 1, width);
        out.push('/');
        out.append_digits(t.mday, width);
        out.push('/');
        out.append_digits(english ? y : y % 100, english ? 4 : 2);
    };
    switch (code) {
    case '%': out.push('%'); return;
    case 'a': out.append_ascii(weekdays[t.wday].substr(0, 3)); return;
    case 'A': out.append_ascii(weekdays[t.wday]); return;
    case 'b': case 'h': out.append_ascii(months[t.mon].substr(0, 3)); return;
    case 'B': out.append_ascii(months[t.mon]); return;
    case 'c':
        if (alternate || english) {
            date();
            out.append_ascii(alternate ? ", " : " ");
            clock(english, false, english);
            return;
        }
        out.append_ascii(weekdays[t.wday].substr(0, 3));
        out.push(' ');
        out.append_ascii(months[t.mon].substr(0, 3));
        out.push(' ');
        out.append_digits(t.mday, 2, ' ');
        out.push(' ');
        clock(false, false);
        out.push(' ');
        out.append_digits(y, 4);
        return;
    case 'C': out.append_digits(y / 100, 2); return;
    case 'd': number(t.mday); return;
    case 'D': number(t.mon + 1); out.push('/'); number(t.mday); out.push('/'); number(y % 100); return;
    case 'e': out.append_digits(t.mday, alternate ? 0 : 2, ' '); return;
    case 'F': number(y, 4); out.push('-'); number(t.mon + 1); out.push('-'); number(t.mday); return;
    case 'g': out.append_digits(iso_week(t).first % 100, 2); return;
    case 'G': out.append_digits(iso_week(t).first, 4); return;
    case 'H': number(t.hour); return;
    case 'I': number(h); return;
    case 'j': number(t.yday + 1, 3); return;
    case 'm': number(t.mon + 1); return;
    case 'M': number(t.min); return;
    case 'n': out.push('\n'); return;
    case 'p': out.append_ascii(am); return;
    case 'r': clock(true, alternate); return;
    case 'R': number(t.hour); out.push(':'); number(t.min); return;
    case 'S': number(t.sec); return;
    case 't': out.push('\t'); return;
    case 'T': clock(false, alternate); return;
    case 'u': number(t.wday ? t.wday : 7, 1); return;
    case 'U': number((t.yday + 7 - t.wday) / 7); return;
    case 'V': number(iso_week(t).second); return;
    case 'w': number(t.wday, 1); return;
    case 'W': number((t.yday + 7 - (t.wday + 6) % 7) / 7); return;
    case 'x': date(); return;
    case 'X': clock(english, false, english); return;
    case 'y': number(y % 100); return;
    case 'Y': number(y, 4); return;
    default: throw Error{invalid};
    }
}

template<class Out>
void append_legacy_field(Out& out, char code, bool alternate, const Tm& t, bool english) {
    if (std::string_view("%aAbBcdHIjmMpSUwWxXyYzZ").find(code) == std::string_view::npos) throw Error{invalid};
    if (t.wday < 0 || t.wday > 6 || t.mon < 0 || t.mon > 11) throw Error{invalid};
    if (english || (code != 'c' && code != 'x')) {
        append_field(out, code, alternate, t, english);
        return;
    }
    if (alternate) {
        out.append_ascii(weekdays[t.wday]);
        out.append_ascii(", ");
        out.append_ascii(months[t.mon]);
        out.push(' ');
        out.append_digits(t.mday, 2);
        out.append_ascii(", ");
        out.append_digits(1900 + t.year, 4);
    } else {
        out.append_digits(t.mon + 1, 2);
        out.push('/');
        out.append_digits(t.mday, 2);
        out.push('/');
        out.append_digits((1900 + t.year) % 100, 2);
    }
    if (code == 'c') {
        out.push(' ');
        append_field(out, 'X', false, t, false);
    }
}

template<class Char, class Out>
void format_into(Out& out, std::basic_string_view<Char> source, const Tm& t, bool english,
                 const Zone& zone, bool legacy = false) {
    if (!legacy) validate(t);
    for (std::size_t i = 0; i < source.size();) {
        const auto next = source.find(static_cast<Char>('%'), i);
        if (next == source.npos) {
            out.append_chars(source.data() + i, source.size() - i);
            break;
        }
        if (next > i) out.append_chars(source.data() + i, next - i);
        i = next + 1;
        if (i == source.size()) throw Error{invalid};
        const bool alternate = source[i] == static_cast<Char>('#');
        if (alternate && ++i == source.size()) throw Error{invalid};
        if (static_cast<unsigned>(source[i]) > 127) throw Error{invalid};
        const auto code = static_cast<char>(source[i++]);
        if (code == 'z' && !legacy) zone.append_offset(t.isdst > 0, out);
        else if (code == 'Z' || code == 'z') out.append_ascii(zone.names[t.isdst > 0]);
        else if (legacy) append_legacy_field(out, code, alternate, t, english);
        else append_field(out, code, alternate, t, english);
    }
}

template<class Char>
std::basic_string_view<Char> read_pattern(Memory& m, Va src, std::array<Char, 256>& local,
                                          std::basic_string<Char>& heap) {
    constexpr Va limit = 32768;
    const auto n = GuestReader(m).length<Char>(src, limit);
    if (n == limit) throw std::runtime_error("unterminated guest string");
    if (n <= local.size()) {
        if (n) m.read(src, local.data(), n * sizeof(Char));
        return {local.data(), static_cast<std::size_t>(n)};
    }
    heap.resize(static_cast<std::size_t>(n));
    m.read(src, heap.data(), n * sizeof(Char));
    return heap;
}

template<class Char, class LoadZone>
Va format_to(Call& c, bool english, LoadZone&& load_zone) {
    const auto dst = c.arg(0), cap = c.arg(1), src = c.arg(2), time = c.arg(3);
    if (!dst || !src || !cap || (!time && !c.msvcrt)) throw Error{invalid};
    auto tm = time ? c.memory.read<Tm>(time) : Tm{};
    if (!time) tm.wday = -1; // only a pattern without conversions succeeds
    std::array<Char, 256> pat_local;
    std::basic_string<Char> pat_heap;
    const auto pattern = read_pattern<Char>(c.memory, src, pat_local, pat_heap);
    const bool needs_zone = pattern.find(static_cast<Char>('Z')) != pattern.npos ||
                            pattern.find(static_cast<Char>('z')) != pattern.npos;
    const Zone here = needs_zone ? load_zone(true) : Zone{};
    TimeOut<Char, 256> out;
    format_into<Char>(out, pattern, tm, english, here, c.legacy_crt);
    const auto len = out.size();
    if (len >= cap) {
        c.memory.write<Char>(dst, 0);
        return 0;
    }
    out.push(0);
    c.memory.write(dst, out.data(), (len + 1) * sizeof(Char));
    return len;
}

Va now(Call& c, Op op, bool short_time, const Zone& zone) {
    const auto instant = floor<milliseconds>(system_clock::now());
    const auto whole = floor<seconds>(instant);
    const auto value = whole.time_since_epoch().count();
    if (!in_range(value, short_time)) throw Error{invalid};
    const auto target = c.arg(0);
    if (op == Op::now) {
        if (target) {
            if (short_time) c.memory.write(target, static_cast<std::int32_t>(value));
            else c.memory.write(target, static_cast<Seconds>(value));
        }
        return value;
    }
    if (!target) throw Error{invalid};
    // The 32- and 64-bit _timeb layouts differ in timestamp and alignment.
    std::array<std::uint8_t, 16> fields{};
    const auto stamp = static_cast<Va>(value);
    const auto ms = static_cast<std::uint16_t>((instant - whole).count());
    const auto width = short_time ? 4u : 8u;
    std::memcpy(fields.data(), &stamp, width);
    std::memcpy(fields.data() + width, &ms, sizeof(ms));
    const auto minutes = std::int16_t(zone.west / 60);
    const auto dst = std::int16_t(zone.local(value).isdst);
    std::memcpy(fields.data() + width + 2, &minutes, 2);
    std::memcpy(fields.data() + width + 4, &dst, 2);
    c.memory.write(target, fields.data(), width + 8);
    return 0;
}

constexpr unsigned zone_offset(Name name) {
    if (name == "_timezone") return 0;
    if (name == "_daylight") return 4;
    if (name == "_dstbias") return 8;
    if (name == "_tzname") return 16;
    return UINT32_MAX;
}

} // namespace

struct Time::Impl {
    VirtualMemory& vm;
    const Locale& locale;
    std::mutex mutex;
    std::unordered_map<Va, Va> buffers;
    Variable variable;
    Va table{};
    bool american{};
    std::atomic<bool> set{false};
    ZoneRules rules;
    Impl(VirtualMemory& vm, const Locale& locale, Variable variable)
        : vm(vm), locale(locale), variable(std::move(variable)) {}

    Va allocate(std::size_t size) {
        const auto address = vm.allocate(size, true);
        if (!address) throw Error{12};
        return address;
    }

    Va thread_buffer(Va teb) {
        std::lock_guard lock(mutex);
        auto& address = buffers[teb];
        if (!address) address = allocate(128);
        return address;
    }

    // _timezone, _daylight, _dstbias and the two pointers of _tzname with
    // their texts: guest memory, which the program may write.
    static constexpr std::size_t name_size = 64;
    Va zone_table(Memory& memory) {
        std::lock_guard lock(mutex);
        if (!table) {
            table = allocate(32 + 2 * name_size);
            // What _tzset finds before its first call, as documented.
            publish(memory, {28800, 1, -3600, {"PST", "PDT"}, true, {}});
        }
        return table;
    }
    void publish(Memory& memory, const Zone& zone) {
        memory.write(table, std::array<std::int32_t, 4>{zone.west, zone.daylight, zone.bias, 0});
        memory.write(table + 16, std::array<Va, 2>{table + 32, table + 32 + name_size});
        for (std::size_t i = 0; i < 2; ++i) {
            const auto name = zone.names[i].substr(0, name_size - 1);
            memory.write(table + 32 + i * name_size, name.c_str(), name.size() + 1);
        }
    }
    void reset(Memory& memory) {
        zone_table(memory);
        const auto text = variable ? variable() : std::nullopt;
        std::lock_guard lock(mutex);
        Zone zone{0, 0, memory.read<std::int32_t>(table + 8), {}, false, {}};
        if (text && !text->empty()) {
            // tzn[+|-]hh[:mm[:ss]][dzn]: hours west of UTC
            const std::string value(text->begin(), text->end());
            zone.american = true;
            zone.names[0] = value.substr(0, 3);
            std::size_t at = zone.names[0].size();
            const bool east = at < value.size() && value[at] == '-';
            if (at < value.size() && (east || value[at] == '+')) ++at;
            const auto digit = [&] { return at < value.size() && value[at] >= '0' && value[at] <= '9'; };
            for (int unit = 3600; unit; unit /= 60) {
                int number = 0;
                for (; digit(); ++at) number = std::min(number * 10 + value[at] - '0', 9999);
                zone.west += number * unit;
                if (unit == 1 || at >= value.size() || value[at] != ':') break;
                ++at;
            }
            if (east) zone.west = -zone.west;
            if (at < value.size()) {
                zone.daylight = static_cast<unsigned char>(value[at]);
                zone.names[1] = value.substr(at, 3);
            }
        } else {
            const auto& local = TimeZone::local();
            zone.rules = local.current();
            zone.west = (zone.rules.bias + zone.rules.standard_bias) * 60;
            zone.daylight = zone.rules.changes();
            zone.bias = zone.daylight ? (zone.rules.daylight_bias - zone.rules.standard_bias) * 60 : 0;
            const auto ascii = [](std::u16string_view name) { return std::string(name.begin(), name.end()); };
            zone.names = {ascii(local.standard_name), ascii(local.daylight_name)};
        }
        american = zone.american;
        rules = zone.rules;
        publish(memory, zone);
        set.store(true, std::memory_order_release);
    }
    // The zone for local times; the first of them calls _tzset.
    Zone zone(Memory& memory, bool need_names = false) {
        if (!set.load(std::memory_order_acquire)) reset(memory);
        std::lock_guard lock(mutex);
        const auto fields = memory.read<std::array<std::int32_t, 4>>(table);
        if (!need_names) return {fields[0], fields[1], fields[2], {}, american, rules};
        const auto names = memory.read<std::array<Va, 2>>(table + 16);
        Call text(memory, {});
        return {fields[0], fields[1], fields[2], {text.narrow(names[0]), text.narrow(names[1])}, american, rules};
    }

    Va zone_name(Call& c) {
        const auto needed = c.arg(0), dst = c.arg(1), cap = c.arg(2);
        const auto index = static_cast<unsigned>(c.arg(3));
        if (!needed || (!dst != !cap) || index > 1) throw Error{invalid};
        const auto name = c.narrow(c.memory.read<Va>(zone_table(c.memory) + 16 + index * 8));
        c.memory.write<Va>(needed, name.size() + 1);
        if (dst) {
            if (cap <= name.size()) { c.memory.write<char>(dst, 0); throw Error{range}; }
            c.memory.write(dst, name.c_str(), name.size() + 1);
        }
        return 0;
    }

    Va date_string(Name name, Op op, Call& c, Va teb, bool secure, bool short_time) {
        const auto wide = name.starts_with("_w");
        const auto dst = secure ? c.arg(0) : thread_buffer(teb) + (wide ? 72 : 40);
        const auto cap = secure ? c.arg(1) : 26;
        const auto src = c.arg(secure ? 2 : 0);
        if (!dst || !cap) throw Error{invalid};
        try {
            if (cap < 26 || !src) throw Error{invalid};
            const auto time = op == Op::calendar ? zone(c.memory).local(read_time(c.memory, src, short_time))
                                                 : c.memory.read<Tm>(src);
            auto shown = time;
            if (c.legacy_crt) { shown.year = 100; shown.yday = 0; } // neither is part of this text
            TimeOut<char, 40> out;
            format_into<char>(out, c.legacy_crt ? "%a %b %d %T " : "%a %b %e %T %Y\n", shown, false, {});
            if (c.legacy_crt) {
                // The year takes four characters, whatever its value is.
                const auto y = 1900 + Seconds(time.year);
                if (time.year < 0 ||
                    !(year{int(y % 400) + 2000} / month{unsigned(time.mon + 1)} / day{unsigned(time.mday)}).ok())
                    throw Error{invalid};
                const char tail[5]{
                    static_cast<char>('0' + y / 1000), static_cast<char>('0' + y / 100 % 10),
                    static_cast<char>('0' + y / 10 % 10), static_cast<char>('0' + y % 10), '\n'
                };
                out.append_ascii(tail, 5);
            }
            const auto len = out.size();
            if (wide) {
                std::array<char16_t, 40> wbuf;
                for (std::size_t i = 0; i < len; ++i) wbuf[i] = static_cast<unsigned char>(out.data()[i]);
                wbuf[len] = 0;
                c.memory.write(dst, wbuf.data(), (len + 1) * 2);
            } else {
                out.push(0);
                c.memory.write(dst, out.data(), len + 1);
            }
        } catch (const Error&) {
            if (secure) {
                if (wide) c.memory.write<char16_t>(dst, 0);
                else c.memory.write<char>(dst, 0);
            }
            throw;
        }
        return secure ? 0 : dst;
    }

    Va run(Name name, Op op, Call& c, Va teb, bool secure) {
        const auto short_time = name.find("32") != name.npos;
        auto& memory = c.memory;
        switch (op) {
        case Op::now: return now(c, op, short_time, {});
        case Op::fraction: return now(c, op, short_time, zone(memory));
        case Op::make: {
            const auto dst = c.arg(0);
            if (!dst) throw Error{invalid};
            const auto fields = memory.read<Tm>(dst);
            const bool utc = name.starts_with("_mkgm");
            const auto here = utc ? Zone{} : zone(memory);
            const auto value = utc ? make(fields, short_time) : here.make(fields, short_time);
            memory.write(dst, utc ? split(value) : here.local(value));
            return value;
        }
        case Op::split: {
            const auto dst = secure ? c.arg(0) : thread_buffer(teb);
            if (!dst) throw Error{invalid};
            Seconds value;
            try { value = read_time(memory, c.arg(secure ? 1 : 0), short_time); }
            catch (const Error&) {
                if (secure) memory.write(dst, invalid_tm);
                throw;
            }
            memory.write(dst, name.find("gmtime") != name.npos ? split(value) : zone(memory).local(value));
            return secure ? 0 : dst;
        }
        case Op::difference: {
            auto argument = [&](Va value) -> Seconds {
                return short_time ? static_cast<std::int32_t>(value) : std::bit_cast<Seconds>(value);
            };
            const auto end = argument(c.arg(0)), start = argument(c.arg(1));
            if (!end || !start || !in_range(end, short_time) || !in_range(start, short_time)) {
                c.return_float(0.0);
                throw Error{invalid};
            }
            c.return_float(static_cast<double>(end - start));
            return 0;
        }
        case Op::ascii: case Op::calendar: return date_string(name, op, c, teb, secure, short_time);
        case Op::format: {
            const bool english = locale.english_time(teb);
            if (!set.load(std::memory_order_acquire)) reset(memory);
            auto load_zone = [&](bool need_names) { return zone(memory, need_names); };
            return name == "strftime" ? format_to<char>(c, english, load_zone)
                                      : format_to<char16_t>(c, english, load_zone);
        }
        case Op::reset: reset(memory); return 0;
        case Op::zone: {
            if (!c.arg(0)) throw Error{invalid};
            const auto src = zone_table(memory) + zone_offset(name.substr(4));
            memory.write(c.arg(0), memory.read<std::int32_t>(src));
            return 0;
        }
        case Op::zone_name: return zone_name(c);
        case Op::unknown: break;
        }
        throw std::logic_error("unrecognized CRT time dispatch");
    }
};

Time::Time(VirtualMemory& vm, const Locale& locale, Variable zone)
    : impl_(std::make_unique<Impl>(vm, locale, std::move(zone))) {}
Time::~Time() = default;
bool Time::supports(Name name) { return lookup(name) != Op::unknown; }
bool Time::is_data(Name name) { return zone_offset(name) != UINT32_MAX; }

Va Time::data(Memory& memory, Name name) {
    if (!is_data(name)) return 0;
    return impl_->zone_table(memory) + zone_offset(name);
}

std::optional<Va> Time::dispatch(Name name, Call& c, Streams& streams, Va teb) {
    const auto op = lookup(name);
    if (op == Op::unknown) return std::nullopt;
    const auto secure = name.ends_with("_s");
    unsigned error;
    try { return impl_->run(name, op, c, teb, secure); }
    catch (const Error& e) { error = e.number; }
    catch (const MemoryFault&) { error = bad_address; }
    c.memory.write(*streams.dispatch("_errno", c, teb), error);
    if (secure || op == Op::zone || op == Op::zone_name) return error;
    if (op == Op::now || op == Op::make) return ~Va{};
    return 0;
}

void Time::thread_exit(Va teb) {
    std::lock_guard lock(impl_->mutex);
    if (auto state = impl_->buffers.extract(teb); !state.empty()) impl_->vm.release(state.mapped());
}

} // namespace transmute::win64::crt
