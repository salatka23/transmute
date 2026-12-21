#include "alchemy/host/vm.hpp"

#include "alchemy/host/win32/win32.hpp"

#include <array>
#include <atomic>
#include <mutex>

namespace alchemy::host::vm {

PageInfo page_info() noexcept {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return {info.dwPageSize, info.dwAllocationGranularity};
}

Result<Region> query(std::uintptr_t address) {
    MEMORY_BASIC_INFORMATION information{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &information, sizeof(information))) return win32::last_error();
    Region region;
    region.base = reinterpret_cast<std::uintptr_t>(information.BaseAddress);
    region.size = information.RegionSize;
    region.committed = information.State == MEM_COMMIT;
    if (region.committed) {
        const auto protect = information.Protect & 0xff;
        Protection value = Protection::none;
        if (protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
            value = value | Protection::read;
        if (protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) value = value | Protection::write;
        if (protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) value = value | Protection::execute;
        region.protection = value;
    }
    return region;
}

Status lock(std::uintptr_t address, std::size_t size) {
    if (!VirtualLock(reinterpret_cast<void*>(address), size)) {
        const auto code = GetLastError();
        return code == ERROR_WORKING_SET_QUOTA || code == ERROR_NO_SYSTEM_RESOURCES ? Error::would_block : win32::error(code);
    }
    return {};
}

Status unlock(std::uintptr_t address, std::size_t size) {
    if (!VirtualUnlock(reinterpret_cast<void*>(address), size) && GetLastError() != ERROR_NOT_LOCKED) return win32::last_error();
    return {};
}

Status protect(std::uintptr_t address, std::size_t size, Protection protection) {
    const bool read = has(protection, Protection::read), write = has(protection, Protection::write);
    DWORD native = PAGE_NOACCESS;
    if (has(protection, Protection::execute)) native = write ? PAGE_EXECUTE_READWRITE : read ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    else if (write) native = PAGE_READWRITE;
    else if (read) native = PAGE_READONLY;
    DWORD previous = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(address), size, native, &previous)) return win32::last_error();
    return {};
}

namespace {

constexpr std::size_t max_fault_handlers = 8;
std::array<std::atomic<AccessFaultHandler>, max_fault_handlers> fault_handlers{};
std::mutex fault_handlers_mutex;
PVOID fault_vector{};

LONG CALLBACK access_fault_vector(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord || info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        info->ExceptionRecord->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto address = static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    const bool write = info->ExceptionRecord->ExceptionInformation[0] == 1;
    for (auto& slot : fault_handlers) {
        const auto handler = slot.load(std::memory_order_acquire);
        if (!handler) break;
        if (handler(address, write)) return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

Status add_access_fault_handler(AccessFaultHandler handler) {
    if (!handler) return Error::invalid_argument;
    std::lock_guard lock(fault_handlers_mutex);
    std::size_t open = max_fault_handlers;
    for (std::size_t i = 0; i < max_fault_handlers; ++i) {
        const auto current = fault_handlers[i].load(std::memory_order_relaxed);
        if (current == handler) return {};
        if (!current) {
            open = i;
            break;
        }
    }
    if (open == max_fault_handlers) return Error::no_space;
    if (!fault_vector) {
        fault_vector = AddVectoredExceptionHandler(1, access_fault_vector);
        if (!fault_vector) return win32::last_error();
    }
    fault_handlers[open].store(handler, std::memory_order_release);
    return {};
}

} // namespace alchemy::host::vm
