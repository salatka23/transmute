#pragma once

#include "win64/host/darwin/process.hpp"

#include <functional>
#include <optional>
#include <string>
#include <thread>

namespace transmute::win64::darwin {

// Named pipes between the guest processes of one prefix. A process that
// serves pipes listens on a socket in the prefix's private state directory.
// A process that opens a name it does not serve itself asks every other
// one, and receives the connected end of the pipe as a descriptor.
class PipeDirectory {
public:
    static constexpr std::uint32_t open = 1, probe = 2;
    struct Request {
        std::u16string name;
        std::uint32_t kind{}, access{}, process{};
    };
    struct Offer {
        std::uint32_t error{2}; // Win32; 2 when no process has such a pipe
        std::uint32_t direction{}, instances{}, inbound{}, outbound{}, timeout{}, process{}, message{};
        Pipe::Ptr end;
    };
    using Answer = std::function<Offer(const Request&)>;

    PipeDirectory(Files& files, Answer answer);
    ~PipeDirectory();
    PipeDirectory(const PipeDirectory&) = delete;
    PipeDirectory& operator=(const PipeDirectory&) = delete;

    void serve(); // start to answer other processes; idempotent
    // The best offer of the other processes: a connected end, else the
    // error of a process that has the pipe, else error 2.
    Offer ask(const Request& request);
    void stop();

private:
    Files& files_;
    Answer answer_;
    std::mutex mutex_;
    int directory_{-1}, listener_{-1}, wake_[2]{-1,-1};
    std::string name_;
    std::thread thread_;

    int directory();
    void run();
    void reply(int connection);
};

} // namespace transmute::win64::darwin
