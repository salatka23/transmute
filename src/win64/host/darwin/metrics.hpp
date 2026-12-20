#pragma once
#include <cstdint>

namespace transmute::win64::host {
struct Metrics {
    std::uint64_t total, available, kernel_100ns, user_100ns;
};
Metrics metrics();

struct ThreadTimes {
    std::uint64_t created{}, exited{}, kernel{}, user{};
};

// Capture a single Darwin worker while it runs this guest thread. The same
// pool worker may subsequently execute another thread on another guest stack.
class ThreadClock {
public:
    ThreadClock();
    ~ThreadClock();
    ThreadClock(const ThreadClock&)=delete;
    ThreadClock& operator=(const ThreadClock&)=delete;
    void start();
    ThreadTimes sample() const;
    void finish();
private:
    std::uint32_t port_{};
    ThreadTimes base_{}, final_{};
};

} // namespace transmute::win64::host
