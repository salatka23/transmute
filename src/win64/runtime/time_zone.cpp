#include "win64/runtime/time_zone.hpp"

#include "win64/host/darwin/time_zone.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace transmute::win64 {
namespace {
using namespace std::chrono;
using Seconds = std::int64_t;
constexpr struct { std::string_view key, names; } table[]{
#include "win64/runtime/time_zones.inc"
};
// The years with rules of their own; earlier and later ones follow the nearest.
constexpr int first_year = 1900, last_year = 2100;
constexpr std::size_t year_span = static_cast<std::size_t>(last_year - first_year + 1);
constexpr std::int64_t second_ticks = 10000000, minute_ticks = 60*second_ticks, unix_epoch = 11644473600;

std::u16string wide(std::string_view text) { return {text.begin(),text.end()}; } // ASCII only
Seconds year_start(int value) { return Seconds(sys_days{year{value}/January/1}.time_since_epoch().count())*86400; }
int this_year() { return int(year_month_day{floor<days>(system_clock::now())}.year()); }

struct Change { // one clock change, in the wall time before it
    unsigned month, day, weekday, week, hour, minute, second;
    bool last; // no such weekday follows in the month
    explicit Change(Seconds wall) {
        const auto date = floor<days>(sys_seconds{seconds{wall}});
        const year_month_day found{date};
        const hh_mm_ss clock{sys_seconds{seconds{wall}}-date};
        month = unsigned(found.month()), day = unsigned(found.day()), weekday = std::chrono::weekday{date}.c_encoding();
        week = (day-1)/7+1;
        hour = unsigned(clock.hours().count()), minute = unsigned(clock.minutes().count());
        second = unsigned(clock.seconds().count());
        last = day+7 > unsigned((found.year()/found.month()/std::chrono::last).day());
    }
    bool same_rule(const Change& other) const {
        return month == other.month && weekday == other.weekday && hour == other.hour && minute == other.minute;
    }
};
struct Facts { // what one year brings, from the zone's history
    int base{}, saving{}; // seconds east of UTC
    std::optional<Change> start, end;
};

std::int64_t transition(const ZoneDate& rule, int in_year) {
    const auto month = std::chrono::month{rule[1]};
    if (!month.ok() || rule[4] > 23 || rule[5] > 59 || rule[6] > 59 || rule[7] > 999)
        throw std::invalid_argument("daylight rule");
    sys_days date;
    if (rule[0]) {
        const auto exact = year{rule[0]}/month/day{rule[3]};
        if (!exact.ok()) throw std::invalid_argument("daylight rule");
        date = exact;
    } else {
        if (rule[2] > 6 || rule[3] < 1 || rule[3] > 5) throw std::invalid_argument("daylight rule");
        const auto of = year{in_year}/month;
        const weekday day{rule[2]};
        date = rule[3] == 5 ? sys_days{of/day[last]} : sys_days{of/day[rule[3]]};
    }
    const Seconds at = Seconds(date.time_since_epoch().count())*86400+(rule[4]*60+rule[5])*60+rule[6];
    return (at+unix_epoch)*second_ticks+rule[7]*10000;
}

struct KeyHash {
    using is_transparent = void;
    std::size_t operator()(std::u16string_view s) const noexcept {
        std::uint64_t h = 0xcbf29ce484222325ULL;
        for (const char16_t ch : s) h = (h ^ static_cast<std::uint64_t>(ch)) * 0x100000001b3ULL;
        return static_cast<std::size_t>(h);
    }
};

} // namespace

std::int64_t file_time_now() {
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count()*10+unix_epoch*second_ticks;
}

std::int64_t local_time_now() {
    const auto now = file_time_now();
    return now-zone_bias(TimeZone::local().current(),now,false).minutes*minute_ticks;
}

ZoneBias zone_bias(const ZoneRules& rules, std::int64_t time, bool local) {
    ZoneBias result{rules.bias,false};
    if (rules.to_standard[1] || rules.to_daylight[1]) {
        if (!rules.changes()) throw std::invalid_argument("incomplete daylight rule");
        const int standard = rules.bias+rules.standard_bias, daylight = rules.bias+rules.daylight_bias;
        // Changes belong to the year of the zone's own calendar.
        const auto wall = std::max<std::int64_t>(0,local ? time : time-standard*minute_ticks);
        const auto in = int(year_month_day{floor<days>(sys_seconds{seconds{wall/second_ticks-unix_epoch}})}.year());
        auto start = transition(rules.to_daylight,in), end = transition(rules.to_standard,in);
        if (!local) {
            start += standard*minute_ticks;
            end += daylight*minute_ticks;
        }
        result.daylight = start < end ? time >= start && time < end : time >= start || time < end;
        result.minutes = result.daylight ? daylight : standard;
    }
    if (result.minutes < -1440 || result.minutes > 1440) throw std::invalid_argument("zone bias");
    return result;
}

struct TimeZone::Data {
    std::string iana;
    std::mutex mutex;
    int from = 1, to = 0; // the years whose states are loaded
    std::vector<host::ZoneState> states;
    // Lock-free publish-once year rule cache across [first_year, last_year].
    std::array<std::atomic<bool>, year_span> valid{};
    std::array<ZoneRules, year_span> rules{};

    void load(int first, int last) {
        if (first >= from && last <= to) return;
        // Most programs ask about the present only.
        const int now = this_year();
        const bool near = first >= now-25 && last <= now+15;
        from = near ? now-25 : first_year-1, to = near ? now+15 : last_year+1;
        states = host::time_zone_states(iana,year_start(from)-172800,year_start(to+1)+172800);
        if (states.empty()) states = {{INT64_MIN,0,0}};
    }
    Facts facts(int in) const {
        const auto lower = year_start(in), upper = year_start(in+1);
        std::size_t next = 1;
        while (next < states.size() && states[next].from+states[next-1].offset < lower) ++next;
        std::size_t stop = next;
        while (stop < states.size() && states[stop].from+states[stop-1].offset < upper) ++stop;
        const auto base = [](const host::ZoneState& state) { return state.offset-state.daylight; };
        Facts out{base(states[stop-1]),0,{},{}};
        for (auto i = next; i < stop; ++i) {
            const auto& before = states[i-1];
            const auto& after = states[i];
            if (base(before) != out.base || base(after) != out.base) continue; // the zone itself moved
            const Change change(after.from+before.offset);
            if (!before.daylight && after.daylight && !out.start) out.start = change, out.saving = after.daylight;
            if (before.daylight && !after.daylight) out.end = change, out.saving = before.daylight;
        }
        if (!out.start && !out.end) out.base = states[stop-1].offset; // the same time all year
        return out;
    }
};

TimeZone::TimeZone(std::u16string name, std::string iana) : key(std::move(name)), data_(std::make_unique<Data>()) {
    const bool utc = key == u"UTC";
    standard_name = daylight_name = utc ? u"Coordinated Universal Time" : key;
    if (const auto at = key.rfind(u"Standard Time"); at != key.npos) daylight_name.replace(at,8,u"Daylight");
    data_->iana = std::move(iana);
    const auto rules = current();
    char offset[16]{};
    if (rules.bias) std::snprintf(offset,sizeof offset,"%c%02d:%02d",rules.bias < 0 ? '+' : '-',std::abs(rules.bias)/60,std::abs(rules.bias)%60);
    auto place = data_->iana.substr(data_->iana.rfind('/')+1);
    std::ranges::replace(place,'_',' ');
    if (data_->iana.starts_with("Etc/")) place = "Coordinated Universal Time"+std::string(offset,utc ? 0 : 3);
    display = wide("(UTC"+std::string(offset)+") "+place);
}
TimeZone::~TimeZone() = default;

ZoneRules TimeZone::current() const { return year(this_year()); }

ZoneRules TimeZone::year(int in) const {
    auto& data = *data_;
    in = std::clamp(in,first_year,last_year);
    const auto idx = static_cast<std::size_t>(in - first_year);
    if (data.valid[idx].load(std::memory_order_acquire)) return data.rules[idx];
    const std::lock_guard lock(data.mutex);
    if (data.valid[idx].load(std::memory_order_relaxed)) return data.rules[idx];
    constexpr int around = 6; // enough years for every weekday to come five times in a month
    data.load(std::max(in-around,first_year),std::min(in+around,last_year));
    const auto facts = data.facts(in);
    ZoneRules out;
    out.bias = -facts.base/60;
    out.daylight_bias = key == u"UTC" ? 0 : -60; // even without daylight saving time
    if (facts.start || facts.end) {
        out.daylight_bias = -facts.saving/60;
        const auto date = [&](const std::optional<Change> Facts::* which) {
            const auto& change = *(facts.*which);
            auto week = change.week;
            // Four or last: another year with the same rule tells.
            for (int other = in-around; change.last && other <= in+around; ++other) {
                if (other < data.from || other > data.to) continue;
                const auto seen = data.facts(other);
                if (const auto& match = seen.*which; match && match->week == 5 && match->same_rule(change)) week = 5;
            }
            return ZoneDate{0,std::uint16_t(change.month),std::uint16_t(change.weekday),std::uint16_t(week),
                            std::uint16_t(change.hour),std::uint16_t(change.minute),std::uint16_t(change.second),0};
        };
        // A year that begins or ends within daylight saving time changes at
        // its very start or end.
        const weekday first{sys_days{std::chrono::year{in}/January/1}}, last{sys_days{std::chrono::year{in}/December/31}};
        out.to_daylight = facts.start ? date(&Facts::start) : ZoneDate{0,1,std::uint16_t(first.c_encoding()),1};
        out.to_standard = facts.end ? date(&Facts::end) : ZoneDate{0,12,std::uint16_t(last.c_encoding()),5,23,59,59,999};
    }
    data.rules[idx] = out;
    data.valid[idx].store(true, std::memory_order_release);
    return out;
}

const std::vector<std::u16string>& TimeZone::keys() {
    static const auto result = [] {
        std::vector<std::u16string> out;
        out.reserve(std::size(table));
        for (const auto& row : table) out.push_back(wide(row.key));
        return out;
    }();
    return result;
}

const TimeZone* TimeZone::find(std::u16string_view key) {
    struct Cache {
        std::unordered_map<std::u16string_view, std::size_t, KeyHash, std::equal_to<>> index;
        std::array<std::atomic<const TimeZone*>, std::size(table)> zones{};
        std::mutex mutex;
        std::vector<std::unique_ptr<TimeZone>> owned;

        Cache() {
            const auto& all = TimeZone::keys();
            index.reserve(all.size() * 2);
            for (std::size_t i = 0; i < all.size(); ++i) index.emplace(all[i], i);
        }
    };
    static Cache cache;
    const auto it = cache.index.find(key);
    if (it == cache.index.end()) return nullptr;
    const auto idx = it->second;
    if (const auto* existing = cache.zones[idx].load(std::memory_order_acquire)) return existing;
    const auto& row = table[idx];
    auto built = std::make_unique<TimeZone>(std::u16string(key), std::string(row.names.substr(0, row.names.find(' '))));
    const std::lock_guard lock(cache.mutex);
    if (const auto* existing = cache.zones[idx].load(std::memory_order_relaxed)) return existing;
    const TimeZone* ptr = built.get();
    cache.owned.push_back(std::move(built));
    cache.zones[idx].store(ptr, std::memory_order_release);
    return ptr;
}

const TimeZone& TimeZone::local() {
    // Never destroyed: threads may ask for the time while the process ends.
    static const TimeZone& zone = *[]() -> const TimeZone* {
        const char* fixed = std::getenv("TRANSMUTE_TIME_ZONE");
        const std::string name = fixed && *fixed ? fixed : host::system_time_zone();
        std::string_view key;
        for (const auto& row : table)
            for (std::size_t at = 0; at < row.names.size();) {
                const auto end = std::min(row.names.find(' ',at),row.names.size());
                if (row.names.substr(at,end-at) == name) key = row.key;
                at = end+1;
            }
        if (!key.empty()) return new TimeZone(wide(key),name);
        if (host::time_zone_states(name,0,1).empty()) return new TimeZone(u"UTC","Etc/UTC");
        // A zone without a Windows key, such as one given as an offset: use
        // the key that keeps the same time this year.
        const TimeZone own(u"UTC",name);
        for (const auto& other : keys())
            if (const auto* zone = find(other); zone->current() == own.current()) return new TimeZone(other,name);
        return new TimeZone(wide(name),name);
    }();
    return zone;
}

} // namespace transmute::win64
