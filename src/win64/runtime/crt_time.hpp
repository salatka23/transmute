#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;
class Streams;
class VirtualMemory;

namespace crt {
class Locale;

// All clock conversions use the guest's UTC policy. Buffers for the
// non-secure interfaces are associated with a guest TEB.
class Time {
public:
    Time(VirtualMemory& vm, const Locale& locale);
    ~Time();
    static bool supports(std::string_view name);
    static bool is_data(std::string_view name);
    Va data(Memory& memory, std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Streams& streams, Va teb);
    void thread_exit(Va teb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace crt
} // namespace transmute::win64
