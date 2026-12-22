#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace transmute::win64 {

// A host descriptor owned by one object.
class HostFd {
public:
    HostFd() = default;
    explicit HostFd(int fd) : fd_(fd) {}
    HostFd(HostFd&& other) noexcept : fd_(std::exchange(other.fd_,-1)) {}
    HostFd& operator=(HostFd&& other) noexcept { std::swap(fd_,other.fd_); return *this; }
    ~HostFd();
    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
private:
    int fd_{-1};
};

// The TCP ports that one tree of guest processes shares on the private
// network. A listening port is a Unix-domain socket in a directory only this
// user can open, so nothing reaches a host network interface. The directory
// exists only while some process of the tree listens.
class LoopbackGroup {
public:
    // An empty path names a new group; children receive path().
    explicit LoopbackGroup(std::string path = {});
    const std::string& path() const { return path_; }

    // Listen on a port. The result is empty if another process has it.
    HostFd publish(std::uint16_t port);
    void withdraw(std::uint16_t port);
    // The port may be in use by another process (it has a socket file).
    bool taken(std::uint16_t port) const;
    // Another running process listens on the port.
    bool live(std::uint16_t port) const;
    // Connect to a port of another process, telling it our own port. Waits
    // for that process to accept or refuse; empty means refused.
    HostFd dial(std::uint16_t port, std::uint16_t source) const;

    static constexpr char accepted = 1; // reply to a caller's two-byte port
private:
    std::string file(std::uint16_t port) const;
    std::string path_;
};

} // namespace transmute::win64
