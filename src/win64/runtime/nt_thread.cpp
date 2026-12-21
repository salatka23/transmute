// NtQueryInformationThread and NtSetInformationThread over the Win32 thread
// services in threads.cpp, with the THREADINFOCLASS layouts documented for
// x64 (THREAD_BASIC_INFORMATION, KERNEL_USER_TIMES, GROUP_AFFINITY).
#include "win64/runtime/runtime.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr Va status_success = 0, invalid_class = 0xc0000003, length_mismatch = 0xc0000004,
             access_violation = 0xc0000005, invalid_handle = 0xc0000008, invalid_parameter = 0xc000000d,
             still_active = 259;

constexpr std::string_view thread_names[]{
    "NtQueryInformationThread","ZwQueryInformationThread","NtSetInformationThread","ZwSetInformationThread",
    "GetThreadPriorityBoost","SetThreadPriorityBoost",
};

} // namespace

bool Runtime::nt_thread_export(std::string_view library, std::string_view name) {
    const bool kernel = library == "kernel32.dll" || library == "kernelbase.dll";
    if (name.ends_with("PriorityBoost")) return kernel;
    return library == "ntdll.dll" && std::ranges::find(thread_names,name) != std::end(thread_names);
}

std::optional<Va> Runtime::nt_thread_api(std::string_view name, Call& c, GuestThread& t) {
    if (std::ranges::find(thread_names,name) == std::end(thread_names)) return std::nullopt;
    auto& m = c.memory;
    // A Win32 thread service on a handle; nullopt when it fails.
    auto win32 = [&](std::string_view service, std::span<const Va> args) -> std::optional<Va> {
        Call proxy(m,args);
        const auto result = threads_.dispatch(service,proxy);
        if (!result || !*result) return std::nullopt;
        return result;
    };
    const auto handle = c.arg(0);
    if (name == "GetThreadPriorityBoost") {
        // Dynamic boosts are not modelled; report them enabled (FALSE = not disabled).
        if (!win32("GetThreadId",std::array{handle})) { c.error(6); return 0; }
        m.write<Dword>(c.arg(1),0);
        return 1;
    }
    if (name == "SetThreadPriorityBoost") {
        if (!win32("GetThreadId",std::array{handle})) { c.error(6); return 0; }
        return 1;
    }
    const bool query = name.find("Query") != name.npos;
    const auto kind = Dword(c.arg(1));
    const auto buffer = c.arg(2);
    const auto length = Dword(c.arg(3));
    const auto tid = win32("GetThreadId",std::array{handle});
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
                    if (!win32("SetThreadPriority",std::array{handle,increment})) return invalid_parameter;
                }
                return status_success;
            case 4: { // ThreadAffinityMask
                if (length != 8) return length_mismatch;
                const auto mask = m.read<Va>(buffer);
                if (!win32("SetThreadAffinityMask",std::array{handle,mask})) return invalid_parameter;
                return status_success;
            }
            case 17: // ThreadHideFromDebugger
                return length ? length_mismatch : status_success;
            case 30: { // ThreadGroupInformation
                if (length != 16) return length_mismatch;
                if (!buffer) return access_violation;
                m.read<Va>(buffer);
                if (!win32("SetThreadGroupAffinity",std::array{handle,buffer,Va{}})) return invalid_parameter;
                return status_success;
            }
            case 38: { // ThreadNameInformation: UNICODE_STRING
                if (length != 16) return length_mismatch;
                const auto bytes = m.read<std::uint16_t>(buffer);
                std::u16string text(bytes / 2, u'\0');
                if (bytes) m.read(m.read<Va>(buffer + 8), text.data(), bytes & ~1u);
                text.push_back(0);
                const auto scratch = vm_.allocate(text.size() * 2);
                m.write(scratch, text.data(), text.size() * 2);
                const auto ok = win32("SetThreadDescription",std::array{handle,scratch});
                vm_.release(scratch);
                return ok ? status_success : invalid_parameter;
            }
            default:
                return invalid_class;
            }
        }
        std::vector<std::byte> out;
        auto put = [&](std::size_t offset, auto value) {
            if (out.size() < offset + sizeof(value)) out.resize(offset + sizeof(value));
            std::memcpy(out.data() + offset, &value, sizeof(value));
        };
        const auto scratch = vm_.allocate(64,true);
        struct Release { VirtualMemory& vm; Va p; ~Release() { vm.release(p); } } release{vm_,scratch};
        auto exit_status = [&]() -> Dword {
            if (!win32("GetExitCodeThread",std::array{handle,scratch})) return Dword(still_active);
            return m.read<Dword>(scratch);
        };
        switch (kind) {
        case 0: { // ThreadBasicInformation
            out.resize(48);
            put(0,exit_status());
            Va teb{};
            {
                std::lock_guard lock(tls_mutex_);
                for (auto candidate : tebs_)
                    if (m.read<Dword>(candidate + 0x48) == Dword(*tid)) teb = candidate;
            }
            put(8,teb);
            put(16,Va{ProcessApi::current_id()});
            put(24,*tid);
            put(32,Va{0xff});
            const auto priority = std::int32_t(std::int16_t(win32("GetThreadPriority",std::array{handle}).value_or(0)));
            put(40,std::int32_t(8 + priority));
            put(44,std::int32_t(8 + priority));
            break;
        }
        case 1: { // ThreadTimes: creation, exit, kernel, user
            if (!win32("GetThreadTimes",std::array{handle,scratch,scratch+8,scratch+16,scratch+24}))
                return invalid_handle;
            out.resize(32);
            m.read(scratch,out.data(),32);
            break;
        }
        case 9: put(0,Va{}); break;                                  // ThreadQuerySetWin32StartAddress
        case 12: put(0,Dword(threads_.live_threads().size() <= 1)); break; // ThreadAmILastThread
        case 16: put(0,Dword{}); break;                              // ThreadIsIoPending
        case 17: out.resize(1); break;                               // ThreadHideFromDebugger
        case 20: put(0,Dword(exit_status() != still_active)); break;   // ThreadIsTerminated
        case 30: { // ThreadGroupInformation
            if (!win32("GetThreadGroupAffinity",std::array{handle,scratch})) return invalid_handle;
            out.resize(16);
            m.read(scratch,out.data(),16);
            break;
        }
        case 35: put(0,Dword{}); break;                              // ThreadSuspendCount
        default:
            return invalid_class;
        }
        if (length != out.size() && !(kind == 0 && length > out.size())) return length_mismatch;
        if (!buffer) return access_violation;
        m.write(buffer,out.data(),out.size());
        if (c.arg(4)) m.write<Dword>(c.arg(4),Dword(out.size()));
        return status_success;
    } catch (const MemoryFault&) {
        return access_violation;
    }
    (void)t;
}

} // namespace transmute::win64
