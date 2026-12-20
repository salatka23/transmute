#pragma once

#include "win64/memory.hpp"

#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

class InitOnce {
public:
    explicit InitOnce(VirtualMemory& vm) : vm_(vm) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread);
    void request_stop();

private:
    VirtualMemory& vm_;
    std::mutex mutex_;
    std::condition_variable changed_;
    // State and context reside in the guest. Only in-flight synchronous
    // attempts have an owner entry, keyed by their INIT_ONCE address.
    std::map<Va,Va> owners_;
    bool stopping_{};
};

} // namespace transmute::win64
