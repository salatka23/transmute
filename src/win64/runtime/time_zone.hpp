#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

// A clock change as TIME_ZONE_INFORMATION writes it: a SYSTEMTIME in the wall
// time before the change. Without a year, the day counts the weekday within
// the month, and 5 means the last one. Month 0 means no change.
using ZoneDate = std::array<std::uint16_t,8>;

// The rules of one year. Biases are minutes to add to local time for UTC.
struct ZoneRules {
    int bias{}, standard_bias{}, daylight_bias{};
    ZoneDate to_standard{}, to_daylight{};
    bool changes() const { return to_standard[1] && to_daylight[1]; }
    bool operator==(const ZoneRules&) const = default;
};

// The minutes from a time of the zone to UTC. `time` counts 100 ns since 1601
// and is a wall time of the zone or UTC. Throws std::invalid_argument for
// rules that make no sense.
struct ZoneBias { int minutes; bool daylight; };
ZoneBias zone_bias(const ZoneRules& rules, std::int64_t time, bool local);

class TimeZone {
public:
    // The zone of the Mac, or the one TRANSMUTE_TIME_ZONE names.
    static const TimeZone& local();
    // By the name of its registry key; null when there is none.
    static const TimeZone* find(std::u16string_view key);
    static const std::vector<std::u16string>& keys();

    std::u16string key, standard_name, daylight_name, display;
    ZoneRules year(int year) const;
    ZoneRules current() const;

    TimeZone(std::u16string key, std::string iana);
    ~TimeZone();
private:
    struct Data;
    std::unique_ptr<Data> data_;
};

// The time now in 100 ns since 1601: UTC, and the wall time of the local zone.
std::int64_t file_time_now();
std::int64_t local_time_now();

} // namespace transmute::win64
