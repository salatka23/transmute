#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/wait_source.hpp"

#include <memory>
#include <string_view>

namespace transmute::win64 {
class Call;
class Cancellation;

// A private, headless console. Input is supplied by guest INPUT_RECORDs,
// never by opening the host's terminal or installing host signal handlers.
class Console {
public:
    enum class Device { none, input, output };
    Console();
    ~Console();
    static bool supports(std::string_view name);
    static bool global(std::string_view name);
    static Device device(Call&, bool wide);
    void detach();
    WaitSource wait_source(std::function<void()> wake);
    Va settings(std::string_view name, Call&);
    Va invoke(std::string_view name, Call&, Device, unsigned access, Cancellation& stop);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
