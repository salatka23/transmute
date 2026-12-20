#include "win64/host/darwin/metrics.hpp"

#include <cstddef>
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
} // namespace transmute::win64::host
