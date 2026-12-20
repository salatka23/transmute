#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

struct MultimediaStats {
    Va frames{};   // Completed stereo frames across all streams, including before resets.
    Va checksum{}; // FNV-1a of signed 16-bit little-endian L/R pairs, zero until first frame.
};

// Per-runtime offline WinMM output. Writes drain on the calling thread unless
// paused. No host audio device, capture endpoint or system timer is acquired.
class Multimedia {
public:
    Multimedia();
    ~Multimedia();
    Multimedia(const Multimedia&) = delete;
    Multimedia& operator=(const Multimedia&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    MultimediaStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
