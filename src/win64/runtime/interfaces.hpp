#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/network.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// IP Helper interface and address queries. Private mode reports one
// software loopback interface with 127.0.0.1/8. Host mode reports the
// Darwin interfaces (getifaddrs), their link data and counters, DNS servers
// from the system resolver configuration and the default route.
class Interfaces {
public:
    Interfaces(VirtualMemory& vm, Network network);
    ~Interfaces();
    Interfaces(const Interfaces&) = delete;
    Interfaces& operator=(const Interfaces&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
