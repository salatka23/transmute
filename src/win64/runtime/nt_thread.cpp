// NtQueryInformationThread and NtSetInformationThread over the Win32 thread
// services in threads.cpp, with the THREADINFOCLASS layouts documented for
// x64 (THREAD_BASIC_INFORMATION, KERNEL_USER_TIMES, GROUP_AFFINITY).
#include "win64/runtime/runtime.hpp"

#include "win64/abi/call.hpp"

#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr Va status_success = 0, invalid_class = 0xc0000003, length_mismatch = 0xc0000004,
             access_violation = 0xc0000005, invalid_handle = 0xc0000008, invalid_parameter = 0xc000000d,
             still_active = 259, current_thread = ~Va{1};

enum class NtThreadOp : std::uint8_t { None, Query, Set, GetBoost, SetBoost };

NtThreadOp classify(std::string_view name) noexcept {
    switch (name.size()) {
    case 22:
        if (name == "NtSetInformationThread" || name == "ZwSetInformationThread") return NtThreadOp::Set;
        if (name == "GetThreadPriorityBoost") return NtThreadOp::GetBoost;
        if (name == "SetThreadPriorityBoost") return NtThreadOp::SetBoost;
        return NtThreadOp::None;
    case 24:
        if (name == "NtQueryInformationThread" || name == "ZwQueryInformationThread") return NtThreadOp::Query;
        return NtThreadOp::None;
    default:
        return NtThreadOp::None;
    }
}

} // namespace

bool Runtime::nt_thread_export(std::string_view library, std::string_view name) {
    const auto op = classify(name);
    if (op == NtThreadOp::None) return false;
    if (op == NtThreadOp::GetBoost || op == NtThreadOp::SetBoost)
        return library == "kernel32.dll" || library == "kernelbase.dll";
    return library == "ntdll.dll";
}

std::optional<Va> Runtime::nt_thread_api(std::string_view name, Call& c, GuestThread& t) {
    const auto op = classify(name);
    if (op == NtThreadOp::None) return std::nullopt;
    auto& m = c.memory;
    // A Win32 thread service on a handle; nullopt when it fails.
    auto win32 = [&](std::string_view service, std::span<const Va> args) -> std::optional<Va> {
        Call proxy(m, args);
        const auto result = threads_.dispatch(service, proxy);
        if (!result || !*result) return std::nullopt;
        return result;
    };
    const auto handle = c.arg(0);
    if (op == NtThreadOp::GetBoost) {
        // Dynamic boosts are not modelled; report them enabled (FALSE = not disabled).
        if (handle != current_thread && !win32("GetThreadId", std::array{handle})) { c.error(6); return 0; }
        m.write<Dword>(c.arg(1), 0);
        return 1;
    }
    if (op == NtThreadOp::SetBoost) {
        if (handle != current_thread && !win32("GetThreadId", std::array{handle})) { c.error(6); return 0; }
        return 1;
    }
    const bool query = op == NtThreadOp::Query;
    const auto kind = Dword(c.arg(1));
    const auto buffer = c.arg(2);
    const auto length = Dword(c.arg(3));
    const bool self = handle == current_thread;
    const std::optional<Va> tid = self ? std::optional<Va>(m.read<Dword>(t.cpu.gs_base + 0x48))
                                       : win32("GetThreadId", std::array{handle});
    if (!tid) return invalid_handle;
    try {
        if (!query) {
            switch (kind) {
            case 2: case 3: // ThreadPriority, ThreadBasePriority
            case 9: case 10: // ThreadQuerySetWin32StartAddress, ThreadZeroTlsCell
                if (length != (kind == 9 ? 8u : 4u)) return length_mismatch;
                m.read<Dword>(buffer);
                if (kind == 3) {
                    const auto increment = Va(std::int64_t(m.read<std::int32_t>(buffer)));
                    if (!win32("SetThreadPriority", std::array{handle, increment})) return invalid_parameter;
                }
                return status_success;
            case 4: { // ThreadAffinityMask
                if (length != 8) return length_mismatch;
                const auto mask = m.read<Va>(buffer);
                if (!win32("SetThreadAffinityMask", std::array{handle, mask})) return invalid_parameter;
                return status_success;
            }
            case 17: // ThreadHideFromDebugger
                return length ? length_mismatch : status_success;
            case 30: { // ThreadGroupInformation
                if (length != 16) return length_mismatch;
                if (!buffer) return access_violation;
                m.read<Va>(buffer);
                if (!win32("SetThreadGroupAffinity", std::array{handle, buffer, Va{}})) return invalid_parameter;
                return status_success;
            }
            case 38: { // ThreadNameInformation: UNICODE_STRING
                if (length != 16) return length_mismatch;
                const auto bytes = m.read<std::uint16_t>(buffer);
                std::u16string text(bytes / 2, u'\0');
                if (bytes) m.read(m.read<Va>(buffer + 8), text.data(), bytes & ~1u);
                text.push_back(0);
                const auto scratch = vm_.allocate(text.size() * 2);
                struct Release { VirtualMemory& vm; Va p; ~Release() { if (p) vm.release(p); } } rel{vm_, scratch};
                m.write(scratch, text.data(), text.size() * 2);
                const auto ok = win32("SetThreadDescription", std::array{handle, scratch});
                return ok ? status_success : invalid_parameter;
            }
            default:
                return invalid_class;
            }
        }
        std::array<std::byte, 48> out{};
        std::size_t out_size = 0;
        auto put = [&](std::size_t offset, auto value) {
            if (out_size < offset + sizeof(value)) out_size = offset + sizeof(value);
            std::memcpy(out.data() + offset, &value, sizeof(value));
        };
        // Only allocate guest scratch memory for info classes that call a
        // Win32 service taking a guest output pointer (never for self basic
        // info or scalar queries).
        Va scratch = 0;
        struct Release { VirtualMemory& vm; Va& p; ~Release() { if (p) vm.release(p); } } release{vm_, scratch};
        auto need_scratch = [&]() -> Va {
            if (!scratch) scratch = vm_.allocate(64, true);
            return scratch;
        };
        auto exit_status = [&]() -> Dword {
            if (self) return Dword(still_active);
            const Va buf = need_scratch();
            if (!win32("GetExitCodeThread", std::array{handle, buf})) return Dword(still_active);
            return m.read<Dword>(buf);
        };
        switch (kind) {
        case 0: { // ThreadBasicInformation
            out_size = 48;
            put(0, exit_status());
            Va teb{};
            if (self) {
                teb = t.cpu.gs_base;
            } else {
                std::lock_guard lock(tls_mutex_);
                for (auto candidate : tebs_) {
                    if (m.read<Dword>(candidate + 0x48) == Dword(*tid)) {
                        teb = candidate;
                        break;
                    }
                }
            }
            put(8, teb);
            put(16, Va{ProcessApi::current_id()});
            put(24, *tid);
            put(32, Va{0xff});
            const auto priority = std::int32_t(std::int16_t(win32("GetThreadPriority", std::array{handle}).value_or(0)));
            put(40, std::int32_t(8 + priority));
            put(44, std::int32_t(8 + priority));
            break;
        }
        case 1: { // ThreadTimes: creation, exit, kernel, user
            const Va buf = need_scratch();
            if (!win32("GetThreadTimes", std::array{handle, buf, buf + 8, buf + 16, buf + 24}))
                return invalid_handle;
            out_size = 32;
            m.read(buf, out.data(), 32);
            break;
        }
        case 9: put(0, Va{}); break;                                  // ThreadQuerySetWin32StartAddress
        case 12: put(0, Dword(threads_.live_threads().size() <= 1)); break; // ThreadAmILastThread
        case 16: put(0, Dword{}); break;                              // ThreadIsIoPending
        case 17: out_size = 1; break;                                 // ThreadHideFromDebugger
        case 20: put(0, Dword(exit_status() != still_active)); break; // ThreadIsTerminated
        case 30: { // ThreadGroupInformation
            const Va buf = need_scratch();
            if (!win32("GetThreadGroupAffinity", std::array{handle, buf})) return invalid_handle;
            out_size = 16;
            m.read(buf, out.data(), 16);
            break;
        }
        case 35: put(0, Dword{}); break;                              // ThreadSuspendCount
        default:
            return invalid_class;
        }
        if (length != out_size && !(kind == 0 && length > out_size)) return length_mismatch;
        if (!buffer) return access_violation;
        m.write(buffer, out.data(), out_size);
        if (c.arg(4)) m.write<Dword>(c.arg(4), Dword(out_size));
        return status_success;
    } catch (const MemoryFault&) {
        return access_violation;
    }
}

} // namespace transmute::win64
