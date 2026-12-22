#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace transmute::win64::host {

struct ZoneState {
    std::int64_t from;    // Unix time
    int offset, daylight; // seconds east of UTC, and the part of them that is daylight saving time
};

// The IANA name of the zone the Mac is set to.
std::string system_time_zone();
// The clock changes of an IANA zone between two Unix times, after the state
// in force at the first one; empty for an unknown name.
std::vector<ZoneState> time_zone_states(const std::string& name, std::int64_t from, std::int64_t to);

} // namespace transmute::win64::host
