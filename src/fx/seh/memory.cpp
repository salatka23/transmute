// Guarded guest memory access for the unwinder and dispatcher.

#include "fx/seh/seh.hpp"
#include "fx/host/guard.hpp"

namespace transmute::fx::seh {

bool read_guest(std::uint64_t address, void* out, std::size_t size) noexcept {
    if (size == 0) return true;
    if (address == 0 || address + size < address) return false;
    return host::try_copy(out, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), size);
}

bool write_guest(std::uint64_t address, const void* data, std::size_t size) noexcept {
    if (size == 0) return true;
    if (address == 0 || address + size < address) return false;
    return host::try_copy(reinterpret_cast<void*>(static_cast<std::uintptr_t>(address)), data, size);
}

} // namespace transmute::fx::seh
