#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

// The cookies of a WinINet process or a WinHTTP session (RFC 6265), kept in
// memory only.
class CookieJar {
public:
    struct Place { std::string host, path; bool secure{}; };
    enum class Result { Accepted, Invalid, Refused };

    // A Set-Cookie value. Cookies marked HttpOnly are out of the reach of
    // programs that do not ask for them.
    Result set(const Place& from, std::string_view text, bool http);
    // The value of a Cookie header, or empty.
    std::string header(const Place& to, bool http, bool newest_first = false);

private:
    using Clock = std::chrono::system_clock;
    struct Cookie {
        std::string name, value, domain, path;
        bool bare{}; // without an equals sign
        bool exact{}, secure{}, http{};
        std::optional<Clock::time_point> expires;
    };
    std::mutex mutex_;
    std::vector<Cookie> cookies_;
};

} // namespace transmute::win64
