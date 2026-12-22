#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/network.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;

// Synchronous WinINet and WinHTTP sessions. Host mode speaks HTTP/1.1 over
// Darwin sockets and HTTPS through Network.framework with the macOS trust
// store. Private mode has no route off the guest: requests fail with
// ERROR_INTERNET_NAME_NOT_RESOLVED, or ERROR_INTERNET_CANNOT_CONNECT for
// loopback and numeric hosts. A WinHTTP status callback hears of each step
// as it is taken, in the thread that made the call. Asynchronous sessions are
// not supported: opening one fails with ERROR_NOT_SUPPORTED.
class HttpSessions {
public:
    explicit HttpSessions(Network network);
    ~HttpSessions();
    HttpSessions(const HttpSessions&) = delete;
    HttpSessions& operator=(const HttpSessions&) = delete;

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
