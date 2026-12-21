#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace transmute::win64::tls {

// Outcome of a TLS client operation, independent of WinINet/WinHTTP codes.
enum class Failure {
    None, Resolve, Refused, Unreachable, Timeout, Reset, Aborted,
    UnknownAuthority, Expired, NameMismatch, Handshake
};

// Certificate checks the caller chose to skip.
constexpr unsigned ignore_authority = 1, ignore_date = 2, ignore_name = 4;

// A TLS client stream over Network.framework. Server trust is evaluated
// with the macOS trust store and SSL policy for `host`.
class Stream {
public:
    static std::shared_ptr<Stream> connect(const std::string& host, std::uint16_t port, unsigned ignore,
                                           unsigned timeout_ms, Failure& failure);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    Failure send(const char* data, std::size_t size, unsigned timeout_ms);
    // Bytes received, 0 at end of stream, or -1 with `failure` set.
    long receive(char* data, std::size_t size, unsigned timeout_ms, Failure& failure);
    // Cancel the connection; blocked and later calls fail with Aborted.
    void abort();

    struct State;
private:
    Stream() = default;
    std::shared_ptr<State> state_;
};

} // namespace transmute::win64::tls
