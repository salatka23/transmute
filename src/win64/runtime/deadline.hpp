#pragma once

#include "win64/memory.hpp"

#include <chrono>

namespace transmute::win64::time {

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using Ticks = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;

inline Va file_time() {
    const auto now=std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<Ticks>(now).count()+116444736000000000ull;
}

// Negative LARGE_INTEGERs are relative intervals, positive values are
// absolute UTC FILETIMEs. Convert without signed negation of INT64_MIN.
inline Deadline deadline(Va value) {
    const auto now=Clock::now();
    const auto utc=value>>63 ? 0 : file_time();
    const Va ticks=value>>63 ? -value : value>utc ? value-utc : 0;
    const auto room=std::chrono::duration_cast<Ticks>(Deadline::max()-now);
    if (ticks>=static_cast<Va>(room.count())) return Deadline::max();
    return now+std::chrono::duration_cast<Clock::duration>(Ticks(ticks));
}

} // namespace transmute::win64::time
