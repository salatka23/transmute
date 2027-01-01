#pragma once

#include <os/lock.h>

namespace transmute::win64::host {

// The VM protects short mapping and operand transactions. No waiter
// sleeps on this lock's condition or transfers ownership between threads.
// Isolate the lock on its own 128-byte Apple Silicon cache line so lock-free
// readers of adjacent fields (e.g. code_revision, image_revision, flat) never
// suffer false sharing when another thread enters the VM lock.
class alignas(128) VmMutex {
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
public:
    VmMutex() = default;
    VmMutex(const VmMutex&) = delete;
    VmMutex& operator=(const VmMutex&) = delete;
    void lock() noexcept { os_unfair_lock_lock(&lock_); }
    bool try_lock() noexcept { return os_unfair_lock_trylock(&lock_); }
    void unlock() noexcept { os_unfair_lock_unlock(&lock_); }
};

} // namespace transmute::win64::host
