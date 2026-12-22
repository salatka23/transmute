// Fibers (CreateFiber(Ex), ConvertThreadToFiber(Ex), SwitchToFiber,
// DeleteFiber, ConvertFiberToThread) as described on Microsoft Learn.
//
// A fiber is a saved guest register file plus its own stack. The guest
// object is a page whose first pointer is the fiber parameter, so the
// GetFiberData/GetCurrentFiber intrinsics (TEB+0x20) work unchanged.
// A switch saves the caller's register file as it was on entry to the
// SwitchToFiber service (RSP at the return address) and loads the target's;
// completing the service then returns into the target. A fiber resumes at the
// same host callback depth it was suspended from.
#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <map>
#include <mutex>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
constexpr Name fiber_names[]{"CreateFiber","CreateFiberEx","ConvertThreadToFiber","ConvertThreadToFiberEx",
                             "ConvertFiberToThread","SwitchToFiber","DeleteFiber"};
constexpr Va teb_fiber = 0x20, teb_base = 0x08, teb_limit = 0x10, teb_deallocation = 0x1478;

struct Fiber {
    Cpu cpu{};
    GuestThread::Stack stack{};
    Va base{}, limit{}, deallocation{};
    Va allocation{}, allocation_size{}; // object page plus stack, or the object page alone
    bool converted{};
};

struct FiberTable {
    std::mutex lock;
    std::map<Va, Fiber> fibers;
};
FiberTable& fiber_table() {
    static FiberTable table;
    return table;
}

} // namespace

bool Runtime::fiber_export(std::string_view library, std::string_view name) {
    return (library == "kernel32.dll" || library == "kernelbase.dll") &&
           std::ranges::find(fiber_names, name) != std::end(fiber_names);
}

bool Runtime::is_fiber(Va teb) {
    const auto current = memory_.read<Va>(teb + teb_fiber);
    auto& table = fiber_table();
    std::lock_guard guard(table.lock);
    return current && table.fibers.contains(current);
}

std::optional<Va> Runtime::fiber_api(std::string_view name, Call& c, GuestThread& t) {
    if (std::ranges::find(fiber_names, name) == std::end(fiber_names)) return std::nullopt;
    auto& table = fiber_table();
    const Va teb = t.cpu.gs_base;
    auto allocate = [&](Va bytes) -> Va {
        const std::array<Va, 4> args{0, bytes, 0x3000, 4}; // MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE
        Call request(memory_, args);
        return vm_.dispatch("VirtualAlloc", request).value_or(0);
    };
    auto release = [&](Va address) {
        const std::array<Va, 3> args{address, 0, 0x8000}; // MEM_RELEASE
        Call request(memory_, args);
        vm_.dispatch("VirtualFree", request);
    };
    std::unique_lock guard(table.lock);
    const Va current = memory_.read<Va>(teb + teb_fiber);
    const bool on_fiber = current && table.fibers.contains(current);

    if (name.starts_with("ConvertThreadToFiber")) {
        if (on_fiber) { c.error(1280); return 0; } // ERROR_ALREADY_FIBER
        const Va object = allocate(page_size);
        if (!object) { c.error(8); return 0; }
        memory_.write<Va>(object, c.arg(0));
        Fiber fiber;
        fiber.converted = true;
        fiber.allocation = object;
        fiber.allocation_size = page_size;
        table.fibers.emplace(object, fiber);
        memory_.write<Va>(teb + teb_fiber, object);
        return object;
    }
    if (name == "ConvertFiberToThread") {
        if (!on_fiber) { c.error(1281); return 0; } // ERROR_ALREADY_THREAD
        const auto fiber = table.fibers.at(current);
        table.fibers.erase(current);
        memory_.write<Va>(teb + teb_fiber, 0);
        guard.unlock();
        if (fiber.converted) release(fiber.allocation);
        return 1;
    }
    if (name.starts_with("CreateFiber")) {
        const bool extended = name == "CreateFiberEx";
        Va reserve = extended ? c.arg(1) : c.arg(0);
        const Va start = c.arg(extended ? 3 : 1), parameter = c.arg(extended ? 4 : 2);
        if (!start) { c.error(87); return 0; }
        if (!reserve) reserve = 1u << 20;
        reserve = std::clamp<Va>((reserve + 0xffff) & ~Va{0xffff}, 64u << 10, 256u << 20);
        auto& exit_stub = crt_data_["compat.fiber_exit"];
        guard.unlock();
        if (!exit_stub) exit_stub = register_service("kernel32.dll", "ExitThread");
        const Va allocation = allocate(reserve + page_size);
        guard.lock();
        if (!allocation) { c.error(8); return 0; }
        // Object page at the bottom, then the stack growing down from the top.
        const Va object = allocation, bottom = allocation + page_size, top = allocation + page_size + reserve;
        memory_.write<Va>(object, parameter);
        Fiber fiber;
        fiber.allocation = allocation;
        fiber.allocation_size = reserve + page_size;
        fiber.cpu.mxcsr = t.cpu.mxcsr;
        fiber.cpu.x87 = t.cpu.x87;
        fiber.cpu.rflags = 0x202;
        fiber.cpu.x87.control = 0x27f;
        // Completing SwitchToFiber pops the start address; the routine
        // then sees the exit stub as its return address and 32 home bytes.
        memory_.write<Va>(top - 48, start);
        memory_.write<Va>(top - 40, exit_stub);
        fiber.cpu.gpr[Rsp] = top - 48;
        fiber.cpu.gpr[Rcx] = parameter;
        fiber.stack = {bottom, top, bottom, 0, false};
        fiber.base = top;
        fiber.limit = bottom;
        fiber.deallocation = bottom;
        table.fibers.emplace(object, fiber);
        return object;
    }
    if (name == "DeleteFiber") {
        const Va target = c.arg(0);
        auto found = table.fibers.find(target);
        if (found == table.fibers.end()) { c.error(87); return 0; }
        if (target == current) {
            // The running fiber deleting itself ends its thread.
            guard.unlock();
            t.cpu.gpr[Rcx] = 0;
            return tls_api("ExitThread", c, t);
        }
        const auto fiber = found->second;
        table.fibers.erase(found);
        guard.unlock();
        release(fiber.allocation);
        return 0;
    }
    // SwitchToFiber
    const Va target = c.arg(0);
    auto destination = table.fibers.find(target);
    if (!on_fiber || destination == table.fibers.end()) { c.error(87); return 0; }
    if (target == current) return 0;
    auto& saved = table.fibers.at(current);
    saved.cpu = t.cpu;
    saved.stack = t.stack;
    saved.base = memory_.read<Va>(teb + teb_base);
    saved.limit = memory_.read<Va>(teb + teb_limit);
    saved.deallocation = memory_.read<Va>(teb + teb_deallocation);
    const auto& next = destination->second;
    const auto gs = t.cpu.gs_base, fs = t.cpu.fs_base;
    const auto processor = t.cpu.tsc_aux;
    t.cpu = next.cpu;
    t.cpu.gs_base = gs;
    t.cpu.fs_base = fs;
    t.cpu.tsc_aux = processor;
    t.stack = next.stack;
    memory_.write<Va>(teb + teb_base, next.base);
    memory_.write<Va>(teb + teb_limit, next.limit);
    memory_.write<Va>(teb + teb_deallocation, next.deallocation);
    memory_.write<Va>(teb + teb_fiber, target);
    return 0;
}

} // namespace transmute::win64
