#include "win64/runtime/crt_time.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/crt_locale.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace transmute::win64::crt {
namespace {
using namespace std::chrono;
using Name = std::string_view;
using Seconds = std::int64_t;
struct Error { unsigned number; };
constexpr unsigned invalid = 22, range = 34, bad_address = 14;
constexpr Seconds max32 = 2147471999;  // 2038-01-18 23:59:59 UTC, documented CRT cutoff.
constexpr Seconds max64 = 32535215999; // 3000-12-31 23:59:59 UTC.

struct Tm {
    std::int32_t sec, min, hour, mday, mon, year, wday, yday, isdst;
};
static_assert(sizeof(Tm)==36);
constexpr Tm invalid_tm{-1,-1,-1,-1,-1,-1,-1,-1,-1};

enum class Op { now, fraction, split, make, difference, format, ascii, calendar, zone, reset, zone_name, unknown };
struct Service { Name name; Op op; };
constexpr Service services[]{
    {"time",Op::now},{"_time32",Op::now},{"_time64",Op::now},
    {"_ftime",Op::fraction},{"_ftime32",Op::fraction},{"_ftime64",Op::fraction},
    {"_ftime32_s",Op::fraction},{"_ftime64_s",Op::fraction},
    {"gmtime",Op::split},{"gmtime_s",Op::split},{"_gmtime32",Op::split},{"_gmtime64",Op::split},
    {"_gmtime32_s",Op::split},{"_gmtime64_s",Op::split},
    {"localtime",Op::split},{"localtime_s",Op::split},{"_localtime32",Op::split},{"_localtime64",Op::split},
    {"_localtime32_s",Op::split},{"_localtime64_s",Op::split},
    {"mktime",Op::make},{"_mktime32",Op::make},{"_mktime64",Op::make},
    {"_mkgmtime",Op::make},{"_mkgmtime32",Op::make},{"_mkgmtime64",Op::make},
    {"difftime",Op::difference},{"_difftime32",Op::difference},{"_difftime64",Op::difference},
    {"strftime",Op::format},{"wcsftime",Op::format},
    {"asctime",Op::ascii},{"asctime_s",Op::ascii},{"_wasctime",Op::ascii},{"_wasctime_s",Op::ascii},
    {"ctime",Op::calendar},{"ctime_s",Op::calendar},{"_ctime32",Op::calendar},{"_ctime64",Op::calendar},
    {"_ctime32_s",Op::calendar},{"_ctime64_s",Op::calendar},
    {"_wctime",Op::calendar},{"_wctime_s",Op::calendar},{"_wctime32",Op::calendar},{"_wctime64",Op::calendar},
    {"_wctime32_s",Op::calendar},{"_wctime64_s",Op::calendar},
    {"_get_timezone",Op::zone},{"_get_daylight",Op::zone},{"_get_dstbias",Op::zone},
    {"_get_tzname",Op::zone_name},{"_tzset",Op::reset}
};

Op lookup(Name name) {
    if (name.find("time")==name.npos && !name.starts_with("_get_") && name!="_tzset") return Op::unknown;
    for (auto service : services) if (service.name == name) return service.op;
    return Op::unknown;
}

bool in_range(Seconds value, bool short_time) {
    return value >= 0 && value <= (short_time ? max32 : max64);
}

Seconds read_time(Memory& memory, Va address, bool short_time) {
    if (!address) throw Error{invalid};
    const Seconds value = short_time ? memory.read<std::int32_t>(address) : memory.read<Seconds>(address);
    if (!in_range(value,short_time)) throw Error{invalid};
    return value;
}

Tm split(Seconds value) {
    const auto instant = sys_seconds{seconds{value}};
    const auto date = floor<days>(instant);
    const year_month_day calendar{date};
    const hh_mm_ss clock{instant-date};
    const auto year_start = sys_days{calendar.year()/January/1};
    return {int(clock.seconds().count()),int(clock.minutes().count()),int(clock.hours().count()),
            int(unsigned(calendar.day())),int(unsigned(calendar.month()))-1,int(calendar.year())-1900,
            int(weekday{date}.c_encoding()),int((date-year_start).count()),0};
}

Seconds make(const Tm& t, bool short_time) {
    // Normalize in 64 bits before narrowing to the calendar types. The
    // negative remainder correction is needed for January minus one month.
    auto month_index = t.mon%12;
    Seconds y = Seconds(t.year)+1900+t.mon/12;
    if (month_index < 0) { month_index += 12; --y; }
    if (y < -32767 || y > 32767) throw Error{invalid};
    const auto first = sys_days{year{int(y)}/month{unsigned(month_index+1)}/1};
    const Seconds days_since_epoch = first.time_since_epoch().count()+Seconds(t.mday)-1;
    const auto value = ((days_since_epoch*24+t.hour)*60+t.min)*60+t.sec;
    if (!in_range(value,short_time)) throw Error{invalid};
    return value;
}

void validate(const Tm& t) {
    if (t.year < 0 || t.year > 8099 || t.mon < 0 || t.mon > 11 || t.mday < 1 || t.mday > 31 ||
        t.wday < 0 || t.wday > 6 || t.yday < 0 || t.yday > 365 || t.hour < 0 || t.hour > 23 ||
        t.min < 0 || t.min > 59 || t.sec < 0 || t.sec > 59 ||
        !(year{1900+t.year}/month{unsigned(t.mon+1)}/day{unsigned(t.mday)}).ok())
        throw Error{invalid};
}

std::pair<int,int> iso_week(const Tm& t) {
    // A week belongs to the year containing its Thursday. A Thursday's
    // zero-based day of year divided by seven is its zero-based ISO week.
    int y = t.year+1900;
    int thursday = t.yday+4-(t.wday ? t.wday : 7);
    auto length = [](int value) { return year{value}.is_leap() ? 366 : 365; };
    if (thursday < 0) thursday += length(--y);
    else if (thursday >= length(y)) thursday -= length(y++);
    return {y,thursday/7+1};
}

constexpr Name weekdays[]{"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
constexpr Name months[]{"January","February","March","April","May","June",
                       "July","August","September","October","November","December"};

std::string digits(int value, unsigned width, char pad='0') {
    char buffer[16];
    const auto end = std::to_chars(buffer,buffer+sizeof(buffer),value).ptr;
    const auto n = static_cast<unsigned>(end-buffer);
    return std::string(n < width ? width-n : 0,pad)+std::string(buffer,end);
}

// Before the Universal CRT, the C locale had fixed date and time formats, and
// there were no conversions beyond those of C90.
std::string legacy_field(char code, bool alternate, const Tm& t, bool english);

std::string field(char code, bool alternate, const Tm& t, bool english) {
    const auto y = 1900+t.year;
    const auto h = (t.hour+11)%12+1;
    const auto am = t.hour < 12 ? "AM" : "PM";
    auto number = [alternate](int value, unsigned width=2) { return digits(value,alternate ? 0 : width); };
    auto clock = [&](bool twelve, bool compact, bool no_hour_pad = false) {
        const auto width = compact ? 0u : 2u;
        auto out = digits(twelve ? h : t.hour,no_hour_pad ? 0 : width)+":"+
                   digits(t.min,width)+":"+digits(t.sec,width);
        if (twelve) { out += ' '; out += am; }
        return out;
    };
    auto date = [&] {
        if (alternate) return std::string(weekdays[t.wday])+", "+std::string(months[t.mon])+
                              " "+digits(t.mday,0)+", "+digits(y,4);
        const auto width = english ? 0u : 2u;
        return digits(t.mon+1,width)+"/"+digits(t.mday,width)+"/"+
               (english ? digits(y,4) : digits(y%100,2));
    };
    switch (code) {
    case '%': return "%";
    case 'a': return std::string(weekdays[t.wday].substr(0,3));
    case 'A': return std::string(weekdays[t.wday]);
    case 'b': case 'h': return std::string(months[t.mon].substr(0,3));
    case 'B': return std::string(months[t.mon]);
    case 'c':
        if (alternate || english) return date()+(alternate ? ", " : " ")+clock(english,false,english);
        return std::string(weekdays[t.wday].substr(0,3))+" "+std::string(months[t.mon].substr(0,3))+
               " "+digits(t.mday,2,' ')+" "+clock(false,false)+" "+digits(y,4);
    case 'C': return digits(y/100,2);
    case 'd': return number(t.mday);
    case 'D': return number(t.mon+1)+"/"+number(t.mday)+"/"+number(y%100);
    case 'e': return digits(t.mday,alternate ? 0 : 2,' ');
    case 'F': return number(y,4)+"-"+number(t.mon+1)+"-"+number(t.mday);
    case 'g': return digits(iso_week(t).first%100,2);
    case 'G': return digits(iso_week(t).first,4);
    case 'H': return number(t.hour);
    case 'I': return number(h);
    case 'j': return number(t.yday+1,3);
    case 'm': return number(t.mon+1);
    case 'M': return number(t.min);
    case 'n': return "\n";
    case 'p': return am;
    case 'r': return clock(true,alternate);
    case 'R': return number(t.hour)+":"+number(t.min);
    case 'S': return number(t.sec);
    case 't': return "\t";
    case 'T': return clock(false,alternate);
    case 'u': return number(t.wday ? t.wday : 7,1);
    case 'U': return number((t.yday+7-t.wday)/7);
    case 'V': return number(iso_week(t).second);
    case 'w': return number(t.wday,1);
    case 'W': return number((t.yday+7-(t.wday+6)%7)/7);
    case 'x': return date();
    case 'X': return clock(english,false,english);
    case 'y': return number(y%100);
    case 'Y': return number(y,4);
    case 'z': return "+0000";
    case 'Z': return "UTC";
    default: throw Error{invalid};
    }
}

std::string legacy_field(char code, bool alternate, const Tm& t, bool english) {
    if (std::string_view("%aAbBcdHIjmMpSUwWxXyYzZ").find(code) == std::string_view::npos) throw Error{invalid};
    if (t.wday < 0 || t.wday > 6 || t.mon < 0 || t.mon > 11) throw Error{invalid};
    if (english || std::string_view("cx").find(code) == std::string_view::npos) return field(code,alternate,t,english);
    const auto clock = field('X',false,t,false);
    const auto date = alternate ? std::string(weekdays[t.wday])+", "+std::string(months[t.mon])+" "+
                                  digits(t.mday,2)+", "+digits(1900+t.year,4) :
                                  digits(t.mon+1,2)+"/"+digits(t.mday,2)+"/"+digits((1900+t.year)%100,2);
    return code == 'x' ? date : date+" "+clock;
}

template<class Char>
std::basic_string<Char> format(std::basic_string_view<Char> source, const Tm& t, bool english, bool legacy = false) {
    if (!legacy) validate(t);
    std::basic_string<Char> result;
    for (std::size_t i=0; i<source.size(); ++i) {
        if (source[i] != '%') { result += source[i]; continue; }
        if (++i == source.size()) throw Error{invalid};
        const bool alternate = source[i] == '#';
        if (alternate && ++i == source.size()) throw Error{invalid};
        if (static_cast<unsigned>(source[i]) > 127) throw Error{invalid};
        const auto value = (legacy ? legacy_field : field)(static_cast<char>(source[i]),alternate,t,english);
        result.append(value.begin(),value.end());
    }
    return result;
}

template<class Char>
Va format_to(Call& c, bool english) {
    const auto dst = c.arg(0), cap = c.arg(1), src = c.arg(2), time = c.arg(3);
    if (!dst || !src || !cap || (!time && !c.legacy_crt)) throw Error{invalid};
    auto tm = time ? c.memory.read<Tm>(time) : Tm{};
    if (!time) tm.wday = -1; // only a pattern without conversions succeeds
    std::basic_string<Char> pattern;
    if constexpr (sizeof(Char)==1) pattern = c.narrow(src);
    else pattern = c.wide(src);
    const auto result = format<Char>(pattern,tm,english,c.legacy_crt);
    if (result.size() >= cap) {
        c.memory.write<Char>(dst,0);
        return 0;
    }
    c.memory.write(dst,result.c_str(),(result.size()+1)*sizeof(Char));
    return result.size();
}

Va now(Call& c, Op op, bool short_time) {
    const auto instant = floor<milliseconds>(system_clock::now());
    const auto whole = floor<seconds>(instant);
    const auto value = whole.time_since_epoch().count();
    if (!in_range(value,short_time)) throw Error{invalid};
    const auto dst = c.arg(0);
    if (op == Op::now) {
        if (dst) {
            if (short_time) c.memory.write(dst,static_cast<std::int32_t>(value));
            else c.memory.write(dst,static_cast<Seconds>(value));
        }
        return value;
    }
    if (!dst) throw Error{invalid};
    // The 32- and 64-bit _timeb layouts differ in timestamp and alignment.
    // Time zone offset and DST indicator are both zero in the UTC profile.
    std::array<std::uint8_t,16> fields{};
    const auto stamp = static_cast<Va>(value);
    const auto ms = static_cast<std::uint16_t>((instant-whole).count());
    const auto width = short_time ? 4u : 8u;
    std::memcpy(fields.data(),&stamp,width);
    std::memcpy(fields.data()+width,&ms,sizeof(ms));
    c.memory.write(dst,fields.data(),width+8);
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
    std::map<Va,Va> buffers;
    Va zone{};
    Impl(VirtualMemory& vm, const Locale& locale) : vm(vm), locale(locale) {}

    Va allocate(std::size_t size) {
        const auto address = vm.allocate(size,true);
        if (!address) throw Error{12};
        return address;
    }

    Va thread_buffer(Va teb) {
        std::lock_guard lock(mutex);
        auto& address = buffers[teb];
        if (!address) address = allocate(128);
        return address;
    }

    Va zone_table(Memory& memory, bool reset = false) {
        std::lock_guard lock(mutex);
        if (!zone) zone = allocate(40);
        else if (!reset) return zone;
        // These are guest pointers into one guest allocation. Resetting is
        // meaningful even when the program has modified the writable globals.
        std::array<Va,5> fields{0,0,zone+32,zone+36,0};
        std::memcpy(&fields[4],"UTC\0UTC",8);
        memory.write(zone,fields);
        return zone;
    }

    Va zone_name(Call& c) {
        const auto needed = c.arg(0), dst = c.arg(1), cap = c.arg(2);
        if (!needed || (!dst != !cap) || static_cast<unsigned>(c.arg(3)) > 1) throw Error{invalid};
        c.memory.write<Va>(needed,4);
        if (dst) {
            if (cap < 4) { c.memory.write<char>(dst,0); throw Error{range}; }
            c.memory.write(dst,"UTC",4);
        }
        return 0;
    }

    Va date_string(Name name, Op op, Call& c, Va teb, bool secure, bool short_time) {
        const auto wide = name.starts_with("_w");
        const auto dst = secure ? c.arg(0) : thread_buffer(teb)+(wide ? 72 : 40);
        const auto cap = secure ? c.arg(1) : 26;
        const auto src = c.arg(secure ? 2 : 0);
        if (!dst || !cap) throw Error{invalid};
        try {
            if (cap < 26 || !src) throw Error{invalid};
            const auto time = op == Op::calendar ? split(read_time(c.memory,src,short_time)) : c.memory.read<Tm>(src);
            auto shown = time;
            if (c.legacy_crt) shown.year = 100, shown.yday = 0; // neither is part of this text
            auto text = format<char>(c.legacy_crt ? "%a %b %d %T " : "%a %b %e %T %Y\n",shown,false);
            if (c.legacy_crt) {
                // The year takes four characters, whatever its value is.
                const auto y = 1900+Seconds(time.year);
                if (time.year < 0 || !(year{int(y%400)+2000}/month{unsigned(time.mon+1)}/day{unsigned(time.mday)}).ok())
                    throw Error{invalid};
                text += {char('0'+y/1000),char('0'+y/100%10),char('0'+y/10%10),char('0'+y%10),'\n'};
            }
            if (wide) {
                const std::u16string result(text.begin(),text.end());
                c.memory.write(dst,result.c_str(),(result.size()+1)*2);
            } else c.memory.write(dst,text.c_str(),text.size()+1);
        } catch (const Error&) {
            if (secure) {
                if (wide) c.memory.write<char16_t>(dst,0);
                else c.memory.write<char>(dst,0);
            }
            throw;
        }
        return secure ? 0 : dst;
    }

    Va run(Name name, Op op, Call& c, Va teb, bool secure) {
        const auto short_time = name.find("32") != name.npos;
        auto& memory = c.memory;
        switch (op) {
        case Op::now: case Op::fraction: return now(c,op,short_time);
        case Op::make: {
            const auto dst = c.arg(0);
            if (!dst) throw Error{invalid};
            const auto value = make(memory.read<Tm>(dst),short_time);
            memory.write(dst,split(value));
            return value;
        }
        case Op::split: {
            const auto dst = secure ? c.arg(0) : thread_buffer(teb);
            if (!dst) throw Error{invalid};
            Seconds value;
            try { value = read_time(memory,c.arg(secure ? 1 : 0),short_time); }
            catch (const Error&) {
                if (secure) memory.write(dst,invalid_tm);
                throw;
            }
            memory.write(dst,split(value));
            return secure ? 0 : dst;
        }
        case Op::difference: {
            auto argument = [&](Va value) -> Seconds {
                return short_time ? static_cast<std::int32_t>(value) : std::bit_cast<Seconds>(value);
            };
            const auto end = argument(c.arg(0)), start = argument(c.arg(1));
            if (!end || !start || !in_range(end,short_time) || !in_range(start,short_time)) {
                c.return_float(0.0);
                throw Error{invalid};
            }
            c.return_float(static_cast<double>(end-start));
            return 0;
        }
        case Op::ascii: case Op::calendar: return date_string(name,op,c,teb,secure,short_time);
        case Op::format: {
            const bool english = locale.english_time(teb);
            return name == "strftime" ? format_to<char>(c,english) : format_to<char16_t>(c,english);
        }
        case Op::reset: zone_table(memory,true); return 0;
        case Op::zone: {
            if (!c.arg(0)) throw Error{invalid};
            const auto src = zone_table(memory)+zone_offset(name.substr(4));
            memory.write(c.arg(0),memory.read<std::int32_t>(src));
            return 0;
        }
        case Op::zone_name: return zone_name(c);
        case Op::unknown: break;
        }
        throw std::logic_error("unrecognized CRT time dispatch");
    }
};

Time::Time(VirtualMemory& vm, const Locale& locale) : impl_(std::make_unique<Impl>(vm,locale)) {}
Time::~Time() = default;
bool Time::supports(Name name) { return lookup(name) != Op::unknown; }
bool Time::is_data(Name name) { return zone_offset(name) != UINT32_MAX; }

Va Time::data(Memory& memory, Name name) {
    if (!is_data(name)) return 0;
    return impl_->zone_table(memory)+zone_offset(name);
}

std::optional<Va> Time::dispatch(Name name, Call& c, Streams& streams, Va teb) {
    const auto op = lookup(name);
    if (op == Op::unknown) return std::nullopt;
    const auto secure = name.ends_with("_s");
    unsigned error;
    try { return impl_->run(name,op,c,teb,secure); }
    catch (const Error& e) { error = e.number; }
    catch (const MemoryFault&) { error = bad_address; }
    c.memory.write(*streams.dispatch("_errno",c,teb),error);
    if (secure || op == Op::zone || op == Op::zone_name) return error;
    if (op == Op::now || op == Op::make) return ~Va{};
    return 0;
}

void Time::thread_exit(Va teb) {
    std::lock_guard lock(impl_->mutex);
    if (auto state = impl_->buffers.extract(teb); !state.empty()) impl_->vm.release(state.mapped());
}

} // namespace transmute::win64::crt
