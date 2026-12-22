#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/host_sockets.hpp"
#include "win64/runtime/network.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class VirtualMemory;
class HttpSessions;

// Process-local system services with explicit module and thread identity.
// In the default private network mode no guest handle is a native machine
// resource or a Darwin descriptor. `--network host` maps sockets to Darwin.
class SystemServices {
public:
    SystemServices(Files& files, VirtualMemory& vm, Memory& memory, Network network = Network::Private);
    ~SystemServices();
    void request_stop();
    Network network() const;
    HttpSessions& http();
    // Host mode: event, APC, completion port and service-thunk hooks.
    void bind_network(HostSockets::Hooks hooks);
    // Processes of one guest process tree share private TCP ports.
    void join_network(const std::string& group);
    std::string share_network();
    // Kernel32 handle services (CloseHandle, CreateIoCompletionPort, ...)
    // addressed to a guest socket.
    bool owns_socket(Va handle);
    std::optional<Va> socket_handle(std::string_view name, Call& call);
    SystemServices(const SystemServices&) = delete;
    SystemServices& operator=(const SystemServices&) = delete;

    static std::string_view ordinal(std::string_view library, unsigned ordinal);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view library, std::string_view name, Call& call, Va teb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
