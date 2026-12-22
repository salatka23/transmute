#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/loopback_group.hpp"
#include "win64/runtime/network.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;

// WinINet and WinHTTP sessions. Host mode speaks HTTP/1.1 over
// Darwin sockets and HTTPS through Network.framework with the macOS trust
// store. Private mode has no route off the guest: only a server inside it can
// be reached, over plain HTTP. Other requests fail with
// ERROR_INTERNET_NAME_NOT_RESOLVED, or ERROR_INTERNET_CANNOT_CONNECT for
// numeric hosts. Every call here runs to its end: http_apps.cpp
// gives the calls of asynchronous sessions a thread, and passes the notices
// that requests collect on to the program's status callback.
class HttpSessions {
public:
    explicit HttpSessions(Network network);
    ~HttpSessions();
    HttpSessions(const HttpSessions&) = delete;
    HttpSessions& operator=(const HttpSessions&) = delete;

    // How private mode connects to a port of the guest's own network.
    void bind_loopback(std::function<HostFd(std::uint16_t)> dial);

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // Ends the calls in progress, for a process that stops.
    void request_stop();

    // What a status callback is told: a code of the library, and a text or
    // the bytes of a structure.
    struct Notice {
        std::uint32_t status{};
        std::string text;
        std::vector<std::uint8_t> data;
    };
    struct Watcher { Va callback{}; std::uint32_t mask{}; bool wide{}; };
    class Object; // a handle's object, which outlives the handle
    using Ref = std::shared_ptr<Object>;
    Ref object(Va handle);
    std::vector<Va> below(const Object& object); // open handles of its requests and connections
    static bool answered(const Object& object);  // a response has come
    static bool asynchronous(const Object& object);
    static bool is_request(const Object& object);
    static bool buffered(const Object& object); // a read needs no network
    static Va context(const Object& object);
    static Watcher watcher(const Object& object);
    static Watcher watch(Object& object, Watcher next); // the one before
    static std::vector<Notice> take_notices(Object& object);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
