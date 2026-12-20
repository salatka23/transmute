#pragma once
#include <cstdint>

namespace transmute::win64::host {
struct Metrics {
    std::uint64_t total, available, kernel_100ns, user_100ns;
};
Metrics metrics();
} // namespace transmute::win64::host
