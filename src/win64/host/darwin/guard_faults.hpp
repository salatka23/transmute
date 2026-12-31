#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace transmute::win64::host {

struct GuardFaultSite {
    std::uint32_t fault_pc_off;
    std::uint32_t slow_stub_off;
};

// Byte offsets relative to the slab. Publish before making code reachable.
// The registry copies the sites. Later publications to the same slab (same
// base and capacity) may append strictly increasing fault PCs. On failure
// do not execute the unpublished code. Retire callers before reset/reuse.
bool add_slab(std::uintptr_t base, std::size_t size, std::span<const GuardFaultSite> sorted_sites);
void remove_slab(std::uintptr_t base) noexcept;

// Signal-safe. Zero means this PC is not a registered memory instruction.
std::uintptr_t lookup_fault_redirect(std::uintptr_t pc) noexcept;
bool install_signal_handlers() noexcept;

} // namespace transmute::win64::host
