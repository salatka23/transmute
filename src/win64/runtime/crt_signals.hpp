#pragma once

#include "win64/abi/call.hpp"

#include <array>
#include <map>
#include <mutex>
#include <optional>

namespace transmute::win64 {
class Streams;
class VirtualMemory;
namespace crt {

// Terminate the guest even if a callback or secondary thread raised the
// signal. This exception never escapes the guest process boundary.
struct Aborted {};

class Signals {
    using Actions=std::array<Va,23>;
    struct Local {
        Actions actions{};
        Va info{}, terminate{};
        bool terminating{};
    };
    VirtualMemory& vm_;
    std::mutex mutex_;
    Actions process_{};
    Va purecall_{};
    std::map<Va,Local> locals_;
    Va info(Va teb);
public:
    explicit Signals(VirtualMemory& vm) : vm_(vm) {}
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name,Call& c,GuestThread& t,Streams& streams);
    void thread_exit(Va teb);
};

} // namespace crt
} // namespace transmute::win64
