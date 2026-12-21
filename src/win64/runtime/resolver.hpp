#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/network.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

namespace net {

// The guest's network identity. gethostname reports this name in both modes.
constexpr std::string_view guest_host_name = "TRANSMUTE";

struct Resolved {
    Word family{};                    // af_inet or af_inet6
    std::array<std::uint8_t,16> address{};
    std::uint32_t scope{};
};

// Addresses of the guest host name. Private: loopback only. Host: the
// Darwin interface addresses that are up and not loopback, else loopback.
std::vector<Resolved> local_addresses(Network network, Word family);

} // namespace net

// Winsock name and address services. Results live in guest heap memory.
// Private mode answers only numeric hosts, "localhost" and the guest host
// name; Host mode uses the Darwin resolver.
class Resolver {
public:
    Resolver(VirtualMemory& vm, Network network);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    static bool supports(std::string_view name);
    // True when Windows requires WSAStartup before the call.
    static bool needs_startup(std::string_view name);
    // Calls that may wait on the host resolver.
    static bool slow(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
