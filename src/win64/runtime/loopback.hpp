#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// One private Winsock namespace per runtime. All endpoints, port numbers
// and queued bytes exist only in this object. There is no host transport.
class Loopback {
public:
    Loopback();
    ~Loopback();
    Loopback(const Loopback&) = delete;
    Loopback& operator=(const Loopback&) = delete;

    static bool supports(std::string_view name);
    // The caller has checked WSAStartup. Release the startup lock before
    // calls that can wait (accept, send, recv and select).
    std::optional<Va> dispatch(std::string_view name, Call& call);
    void request_stop(); // terminal, wakes all waiters before worker join
    void reset();        // final WSACleanup, permits another WSAStartup

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
