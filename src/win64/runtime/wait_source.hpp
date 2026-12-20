#pragma once

#include <functional>

namespace transmute::win64 {

// Resolving a non-thread handle pins its object and installs a notification
// on the shared wait monitor. The predicate is non-consuming and remains
// valid across handle closure. A failed resolution carries the Win32 error.
struct WaitSource {
    std::function<bool()> ready;
    unsigned error{};
};

} // namespace transmute::win64
