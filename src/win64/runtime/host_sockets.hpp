#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/network.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class CompletionPorts;

// Guest Winsock handles backed by Darwin sockets (`--network host`). Every
// host descriptor is non-blocking. Blocking guest calls wait in poll(2)
// with a per-thread wake pipe, so closesocket, WSACleanup and process stop
// interrupt them. A watcher thread delivers WSAEventSelect notifications
// and completes overlapped requests (events, completion ports and APCs).
class HostSockets {
public:
    struct Hooks {
        // Signal a guest event without resetting it first.
        std::function<std::function<void()>(Va)> event;
        std::function<void(Va)> reset_event;
        std::function<std::function<void(unsigned,unsigned)>(Va,Va)> apc;
        CompletionPorts* ports{};
        // Guest-callable address of an mswsock extension service.
        std::function<Va(std::string_view)> service;
        // PostMessageW for WSAAsyncSelect notifications.
        std::function<void(Va,std::uint32_t,Va,Va)> post;
        AlertableWait alerts;
    };
    // The service behind a SIO_GET_EXTENSION_FUNCTION_POINTER GUID.
    static std::optional<std::string_view> extension(const void* guid);

    explicit HostSockets(Memory& memory);
    ~HostSockets();
    HostSockets(const HostSockets&) = delete;
    HostSockets& operator=(const HostSockets&) = delete;

    void bind(Hooks hooks);
    static bool supports(std::string_view name);
    // Kernel32 handle services that also accept a socket handle.
    static bool handle_service(std::string_view name);
    bool owns(Va handle);
    // The caller has checked WSAStartup and released the startup lock.
    std::optional<Va> dispatch(std::string_view name, Call& call);
    void request_stop();
    void reset(); // final WSACleanup closes every socket

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
