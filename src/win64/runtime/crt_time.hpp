#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {
class Call;
class Streams;
class VirtualMemory;

namespace crt {
class Locale;

// Local time is that of the TZ environment variable or the system's zone.
// Buffers for the non-secure interfaces are associated with a guest TEB.
class Time {
public:
    using Variable = std::function<std::optional<std::u16string>()>; // reads TZ
    Time(VirtualMemory& vm, const Locale& locale, Variable zone = {});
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
