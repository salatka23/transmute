#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/loopback_group.hpp"
#include "win64/runtime/network.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;

// One private Winsock namespace per runtime. TCP streams and UDP datagrams
// have independent port spaces. No endpoint or payload uses a host network.
// Once a guest starts a child process, the tree shares its TCP ports: a
// connection to a listener of another process runs over a Unix-domain socket
// (see LoopbackGroup). UDP stays inside one process.
class Loopback {
public:
    Loopback();
    ~Loopback();
    Loopback(const Loopback&) = delete;
    Loopback& operator=(const Loopback&) = delete;

    static bool supports(std::string_view name);
    bool owns(Va handle);
    // WSAEventSelect signals guest events without resetting them first.
    void bind_events(std::function<std::function<void()>(Va)> signal, std::function<void(Va)> reset,
                     std::function<void(Va,std::uint32_t,Va,Va)> post = {},
                     std::function<Va(std::string_view)> service = {}, AlertableWait alerts = {});
    // The caller has checked WSAStartup. Release the startup lock before
    // calls that can wait (accept, select, and all send/receive variants).
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // Joins the group of the parent process (an empty path is ignored).
    void join(const std::string& path);
    // The group a child process must join. Starts sharing this process's ports.
    std::string share();
    // Connects the runtime's own HTTP client to a port of this network. The
    // result is a nonblocking stream, or empty if nothing listens.
    HostFd dial(std::uint16_t port);
    void request_stop(); // terminal, wakes all waiters before worker join
    void reset();        // final WSACleanup, permits another WSAStartup

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
