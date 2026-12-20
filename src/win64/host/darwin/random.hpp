#pragma once
#include <cstdlib>
#include <span>

namespace transmute::win64::host {

inline void random_bytes(std::span<std::byte> bytes) {
    arc4random_buf(bytes.data(), bytes.size());
}

} // namespace transmute::win64::host
