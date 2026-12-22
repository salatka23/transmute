#include "win64/host/darwin/metrics.hpp"

#include <cstddef>
#include <cstdlib>
#include <chrono>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

namespace transmute::win64::host {
Metrics metrics() {
    Metrics result{};
    std::size_t n = sizeof(result.total);
    if (sysctlbyname("hw.memsize",&result.total,&n,nullptr,0) != 0) return {};
    auto host = mach_host_self();
    vm_statistics64_data_t data{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&data),&count) == KERN_SUCCESS)
        result.available = (std::uint64_t{data.free_count}+data.inactive_count) * vm_page_size;
    mach_port_deallocate(mach_task_self(), host);
    rusage used{};
    if (getrusage(RUSAGE_SELF,&used) == 0) {
        auto ticks = [](timeval value) { return value.tv_sec * 10000000ull + value.tv_usec * 10; };
        result.kernel_100ns = ticks(used.ru_stime);
        result.user_100ns = ticks(used.ru_utime);
    }
    return result;
}

std::uint64_t commit_limit() {
    static const std::uint64_t limit = [] {
        if (const char* setting = std::getenv("TRANSMUTE_COMMIT_LIMIT"))
            if (const auto mib = std::strtoull(setting,nullptr,10); mib && mib < 1ull << 32) return std::uint64_t{mib} << 20;
        std::uint64_t memory = 0;
        std::size_t n = sizeof(memory);
        if (sysctlbyname("hw.memsize",&memory,&n,nullptr,0) != 0 || !memory) memory = std::uint64_t{8} << 30;
        return 2 * memory;
    }();
    return limit;
}

namespace {
std::uint64_t filetime_now() {
    using namespace std::chrono;
    return 116444736000000000ull+
           duration_cast<duration<std::int64_t,std::ratio<1,10000000>>>(system_clock::now().time_since_epoch()).count();
}

ThreadTimes usage(mach_port_t port) {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count=THREAD_BASIC_INFO_COUNT;
    if (thread_info(port,THREAD_BASIC_INFO,reinterpret_cast<thread_info_t>(&info),&count)!=KERN_SUCCESS)
        return {};
    auto ticks=[](time_value_t t) { return std::uint64_t(t.seconds)*10'000'000+t.microseconds*10; };
    return {.kernel=ticks(info.system_time),.user=ticks(info.user_time)};
}
} // namespace

ThreadClock::ThreadClock() { final_.created=filetime_now(); }
ThreadClock::~ThreadClock() {
    if (port_) mach_port_deallocate(mach_task_self(),port_);
}

void ThreadClock::start() {
    port_=mach_thread_self();
    base_=usage(port_);
}

ThreadTimes ThreadClock::sample() const {
    if (!port_) return final_;
    const auto now=usage(port_);
    auto result=final_;
    if (now.kernel>base_.kernel) result.kernel=now.kernel-base_.kernel;
    if (now.user>base_.user) result.user=now.user-base_.user;
    return result;
}

void ThreadClock::finish() {
    final_=sample();
    final_.exited=filetime_now();
    if (port_) mach_port_deallocate(mach_task_self(),port_);
    port_=0;
}
} // namespace transmute::win64::host
