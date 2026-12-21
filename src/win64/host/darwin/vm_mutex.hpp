#pragma once

#include <os/lock.h>

namespace transmute::win64::host {

// The VM protects short mapping and operand transactions. No waiter
// sleeps on this lock's condition or transfers ownership between threads.
class VmMutex {
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
public:
    VmMutex() = default;
    VmMutex(const VmMutex&) = delete;
    VmMutex& operator=(const VmMutex&) = delete;
    void lock() noexcept { os_unfair_lock_lock(&lock_); }
    void unlock() noexcept { os_unfair_lock_unlock(&lock_); }
};

} // namespace transmute::win64::host
