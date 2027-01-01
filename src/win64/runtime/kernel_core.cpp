// kernel32 and ntdll services from the Microsoft Learn reference that are
// thin layers over services the runtime already has: the 16-bit file
// functions over CreateFile and ReadFile, NT virtual memory over the Win32
// VirtualAlloc family, remote threads in the calling process, power status,
// WOW64 file-system redirection and NT time queries.
#include "win64/runtime/runtime.hpp"
#include "win64/gui/message_acp.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <span>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;

enum class KernelOp : std::uint8_t {
    none,
    // kernel32/kernelbase
    lcreat, lopen, lclose, lread, lwrite, hread, hwrite, llseek, open_file,
    power_status, create_remote_thread, create_remote_thread_ex,
    wow64_disable, wow64_revert, wow64_enable,
    wow64_dir_a, wow64_dir_w, volume_name_a,
    idle_cycle_time, idle_cycle_time_ex,
    get_process_dep, set_process_dep, get_system_dep,
    // ntdll
    query_system_time, query_timer_res, set_timer_res,
    free_vm, protect_vm, query_vm,
    rtl_queue_work, rtl_wow64_enable, rtl_wow64_enable_ex,
    rtl_register_wait, rtl_deregister_wait, rtl_deregister_wait_ex,
    sid_length_required, sid_length, sid_valid, sid_equal, sid_equal_prefix,
    sid_sub_count, sid_sub_authority, sid_identifier_authority, sid_init,
    sid_copy, sid_alloc_init, sid_free, image_dir_entry
};

KernelOp lookup_kernel(Name name) {
    if (name.size() < 6) return KernelOp::none;
    switch (name[0]) {
    case '_':
        if (name == "_lcreat") return KernelOp::lcreat;
        if (name == "_lopen") return KernelOp::lopen;
        if (name == "_lclose") return KernelOp::lclose;
        if (name == "_lread") return KernelOp::lread;
        if (name == "_lwrite") return KernelOp::lwrite;
        if (name == "_hread") return KernelOp::hread;
        if (name == "_hwrite") return KernelOp::hwrite;
        if (name == "_llseek") return KernelOp::llseek;
        return KernelOp::none;
    case 'O': return name == "OpenFile" ? KernelOp::open_file : KernelOp::none;
    case 'G':
        if (name == "GetSystemPowerStatus") return KernelOp::power_status;
        if (name == "GetSystemWow64DirectoryA") return KernelOp::wow64_dir_a;
        if (name == "GetSystemWow64DirectoryW") return KernelOp::wow64_dir_w;
        if (name == "GetVolumeNameForVolumeMountPointA") return KernelOp::volume_name_a;
        if (name == "GetProcessDEPPolicy") return KernelOp::get_process_dep;
        if (name == "GetSystemDEPPolicy") return KernelOp::get_system_dep;
        return KernelOp::none;
    case 'C':
        if (name == "CreateRemoteThread") return KernelOp::create_remote_thread;
        if (name == "CreateRemoteThreadEx") return KernelOp::create_remote_thread_ex;
        return KernelOp::none;
    case 'W':
        if (name == "Wow64DisableWow64FsRedirection") return KernelOp::wow64_disable;
        if (name == "Wow64RevertWow64FsRedirection") return KernelOp::wow64_revert;
        if (name == "Wow64EnableWow64FsRedirection") return KernelOp::wow64_enable;
        return KernelOp::none;
    case 'Q':
        if (name == "QueryIdleProcessorCycleTime") return KernelOp::idle_cycle_time;
        if (name == "QueryIdleProcessorCycleTimeEx") return KernelOp::idle_cycle_time_ex;
        return KernelOp::none;
    case 'S':
        return name == "SetProcessDEPPolicy" ? KernelOp::set_process_dep : KernelOp::none;
    default: return KernelOp::none;
    }
}

KernelOp lookup_nt(Name name) {
    if (name.size() < 10) return KernelOp::none;
    switch (name[0]) {
    case 'N':
    case 'Z':
        if ((name[0] == 'N' && name[1] == 't') || (name[0] == 'Z' && name[1] == 'w')) {
            const auto tail = name.substr(2);
            if (tail == "QuerySystemTime") return KernelOp::query_system_time;
            if (tail == "FreeVirtualMemory") return KernelOp::free_vm;
            if (tail == "ProtectVirtualMemory") return KernelOp::protect_vm;
            if (tail == "QueryVirtualMemory") return KernelOp::query_vm;
            if (name[0] == 'N') {
                if (tail == "QueryTimerResolution") return KernelOp::query_timer_res;
                if (tail == "SetTimerResolution") return KernelOp::set_timer_res;
            }
        }
        return KernelOp::none;
    case 'R':
        if (!name.starts_with("Rtl")) return KernelOp::none;
        if (name.ends_with("Sid")) {
            if (name == "RtlLengthRequiredSid") return KernelOp::sid_length_required;
            if (name == "RtlLengthSid") return KernelOp::sid_length;
            if (name == "RtlValidSid") return KernelOp::sid_valid;
            if (name == "RtlEqualSid") return KernelOp::sid_equal;
            if (name == "RtlEqualPrefixSid") return KernelOp::sid_equal_prefix;
            if (name == "RtlSubAuthorityCountSid") return KernelOp::sid_sub_count;
            if (name == "RtlSubAuthoritySid") return KernelOp::sid_sub_authority;
            if (name == "RtlIdentifierAuthoritySid") return KernelOp::sid_identifier_authority;
            if (name == "RtlInitializeSid") return KernelOp::sid_init;
            if (name == "RtlCopySid") return KernelOp::sid_copy;
            if (name == "RtlAllocateAndInitializeSid") return KernelOp::sid_alloc_init;
            if (name == "RtlFreeSid") return KernelOp::sid_free;
            return KernelOp::none;
        }
        if (name == "RtlQueueWorkItem") return KernelOp::rtl_queue_work;
        if (name == "RtlWow64EnableFsRedirection") return KernelOp::rtl_wow64_enable;
        if (name == "RtlWow64EnableFsRedirectionEx") return KernelOp::rtl_wow64_enable_ex;
        if (name == "RtlRegisterWait") return KernelOp::rtl_register_wait;
        if (name == "RtlDeregisterWait") return KernelOp::rtl_deregister_wait;
        if (name == "RtlDeregisterWaitEx") return KernelOp::rtl_deregister_wait_ex;
        if (name == "RtlImageDirectoryEntryToData") return KernelOp::image_dir_entry;
        return KernelOp::none;
    default: return KernelOp::none;
    }
}

KernelOp lookup_any(Name name) {
    if (const auto k = lookup_kernel(name); k != KernelOp::none) return k;
    return lookup_nt(name);
}

constexpr Dword status_success = 0, status_invalid_handle = 0xc0000008, status_invalid_parameter = 0xc000000d,
                status_no_memory = 0xc0000017, status_access_violation = 0xc0000005,
                status_invalid_info_class = 0xc0000003;

Dword status_from_error(Dword error) {
    switch (error) {
    case 0: return status_success;
    case 5: return 0xc0000022;            // STATUS_ACCESS_DENIED
    case 6: return status_invalid_handle;
    case 8: case 14: return status_no_memory;
    case 487: return 0xc0000018;          // STATUS_CONFLICTING_ADDRESSES
    case 998: return status_access_violation;
    default: return status_invalid_parameter;
    }
}

template<class T>
inline T read_le(const std::uint8_t* p, std::size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof(T));
    return v;
}

} // namespace

bool Runtime::kernel_core_export(std::string_view library, std::string_view name) {
    if (lookup_kernel(name) != KernelOp::none)
        return library == "kernel32.dll" || (library == "kernelbase.dll" && !name.starts_with('_') && name != "OpenFile");
    if (lookup_nt(name) != KernelOp::none) return library == "ntdll.dll";
    return false;
}

std::optional<Va> Runtime::kernel_core_api(std::string_view name, Call& c, GuestThread& t) {
    const auto op = lookup_any(name);
    if (op == KernelOp::none) return std::nullopt;
    auto& m = memory_;
    // Run another service with these arguments; its last error stays in c.
    auto forward = [&](auto& owner, Name target, std::initializer_list<Va> values) -> Va {
        Call proxy(m, std::span<const Va>(values.begin(), values.size()));
        const auto result = owner.dispatch(target, proxy).value_or(0);
        c.error(proxy.error());
        return result;
    };
    auto current = [&](Va process) {
        if (process == ~Va{}) return true;
        const std::array<Va, 1> args{process};
        Call proxy(m, args);
        return process_.dispatch("GetProcessId", proxy).value_or(0) == ProcessApi::current_id();
    };
    // A guest copy of a narrow path for the wide file services.
    struct Scratch {
        VirtualMemory& vm;
        Va address{};
        ~Scratch() { if (address) vm.release(address); }
    };
    auto wide_copy = [&](Scratch& scratch, const std::u16string& text) {
        scratch.address = vm_.allocate(2 * (text.size() + 1), true);
        if (!scratch.address) throw std::bad_alloc();
        m.write(scratch.address, text.c_str(), 2 * (text.size() + 1));
        return scratch.address;
    };

    switch (op) {
    // 16-bit file functions. HFILE_ERROR is -1; the handle is the Win32 one.
    case KernelOp::lcreat:
    case KernelOp::lopen: {
        const auto path = acp::decode(c.narrow(c.arg(0)));
        const auto mode = Dword(c.arg(1));
        Scratch scratch{vm_};
        const auto wide = wide_copy(scratch, path);
        if (op == KernelOp::lcreat) {
            // Attribute bits: 1 read-only, 2 hidden, 4 system.
            return forward(file_api_, "CreateFileW", {wide, 0xc0000000, 3, 0, 2, (mode & 7) ? (mode & 7) : 0x80, 0});
        }
        constexpr Dword access[]{0x80000000, 0x40000000, 0xc0000000, 0x80000000};
        // OF_SHARE_*: compat 0 and deny none 0x40 share read and write.
        const auto share = (mode & 0x70) == 0x10 ? 0u : (mode & 0x70) == 0x20 ? 1u : (mode & 0x70) == 0x30 ? 2u : 3u;
        return forward(file_api_, "CreateFileW", {wide, access[mode & 3], share, 0, 3, 0x80, 0});
    }
    case KernelOp::lclose: {
        const std::array<Va, 1> args{c.arg(0)};
        Call proxy(m, args);
        const auto closed = file_api_.dispatch("CloseHandle", proxy);
        return closed.value_or(0) ? 0 : 0xffffffff;
    }
    case KernelOp::lread:
    case KernelOp::hread:
    case KernelOp::lwrite:
    case KernelOp::hwrite: {
        const bool write = op == KernelOp::lwrite || op == KernelOp::hwrite;
        const auto count = (op == KernelOp::lread || op == KernelOp::lwrite) ? Va(Dword(c.arg(2))) : c.arg(2);
        const auto done = vm_.allocate(8, true);
        if (!done) { c.error(8); return 0xffffffff; }
        const auto ok = forward(file_api_, write ? "WriteFile" : "ReadFile", {c.arg(0), c.arg(1), count, done, 0});
        // _lwrite with no bytes truncates the file at the current position.
        if (ok && write && !count) forward(file_api_, "SetEndOfFile", {c.arg(0)});
        const auto transferred = m.read<Dword>(done);
        vm_.release(done);
        return ok ? transferred : 0xffffffff;
    }
    case KernelOp::llseek:
        return forward(file_api_, "SetFilePointer", {c.arg(0), Va(std::int64_t(std::int32_t(c.arg(1)))), 0, Dword(c.arg(2))});
    case KernelOp::open_file: {
        // (path, OFSTRUCT*, style). OFSTRUCT: cBytes, fFixedDisk, nErrCode,
        // two reserved words and a 128-byte szPathName.
        constexpr Dword of_parse = 0x100, of_delete = 0x200, of_create = 0x1000, of_exist = 0x4000;
        const Va info = c.arg(1);
        const Dword style = Dword(c.arg(2));
        const auto path = acp::decode(c.narrow(c.arg(0)));
        if (!info) { c.error(87); return 0xffffffff; }
        const std::array<std::uint8_t, 4> hdr{136, 1, 0, 0};
        m.write(info, hdr.data(), hdr.size());
        std::u16string full;
        try { full = files_.absolute(path); } catch (const FileError&) { full = path; }
        auto narrow = acp::encode(full);
        if (narrow.size() > 127) narrow.resize(127);
        m.write(info + 8, narrow.c_str(), narrow.size() + 1);
        if (style & of_parse) return 0;
        auto failed = [&] {
            m.write<std::uint16_t>(info + 2, std::uint16_t(c.error()));
            return Va{0xffffffff};
        };
        Scratch scratch{vm_};
        const auto wide = wide_copy(scratch, full);
        if (style & of_delete) return forward(file_api_, "DeleteFileW", {wide}) ? 1 : failed();
        constexpr Dword access[]{0x80000000, 0x40000000, 0xc0000000, 0x80000000};
        const auto share = (style & 0x70) == 0x10 ? 0u : (style & 0x70) == 0x20 ? 1u : (style & 0x70) == 0x30 ? 2u : 3u;
        const auto handle = forward(file_api_, "CreateFileW", {wide, access[style & 3], share, 0,
                                                               (style & of_create) ? 2u : 3u, 0x80, 0});
        if (handle == ~Va{}) return failed();
        if (style & of_exist) {
            forward(file_api_, "CloseHandle", {handle});
            return 1;
        }
        return handle;
    }
    case KernelOp::power_status: {
        // SYSTEM_POWER_STATUS on AC power with no system battery.
        if (!c.arg(0)) { c.error(87); return 0; }
        const std::array<std::uint8_t, 12> status{1, 128, 255, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        m.write(c.arg(0), status.data(), status.size());
        return 1;
    }
    case KernelOp::create_remote_thread:
    case KernelOp::create_remote_thread_ex: {
        // (process, security, stack, start, parameter, flags, [attributes], id)
        if (!current(c.arg(0))) { c.error(5); return 0; }
        const bool ex = op == KernelOp::create_remote_thread_ex;
        if (ex && c.arg(6)) { c.error(87); return 0; } // no attribute list support
        return forward(threads_, "CreateThread", {c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5), c.arg(ex ? 7 : 6)});
    }
    // A 64-bit process sees the native file system; redirection only
    // applies to WOW64 processes, so there is nothing to disable.
    case KernelOp::wow64_disable:
    case KernelOp::wow64_revert:
        if (op == KernelOp::wow64_disable && c.arg(0)) m.write<Va>(c.arg(0), 0);
        c.error(1); // ERROR_INVALID_FUNCTION
        return 0;
    case KernelOp::wow64_enable:
        return 0;
    case KernelOp::rtl_wow64_enable:
    case KernelOp::rtl_wow64_enable_ex:
        return 0xc0000002; // STATUS_NOT_IMPLEMENTED
    case KernelOp::wow64_dir_a: {
        static constexpr char narrow[] = "C:\\Windows\\SysWOW64";
        constexpr Va len = sizeof(narrow) - 1;
        const auto capacity = Dword(c.arg(1));
        if (capacity <= len || !c.arg(0)) return len + 1;
        m.write(c.arg(0), narrow, len + 1);
        return len;
    }
    case KernelOp::wow64_dir_w: {
        static constexpr char16_t path[] = u"C:\\Windows\\SysWOW64";
        constexpr Va len = (sizeof(path) / sizeof(char16_t)) - 1;
        const auto capacity = Dword(c.arg(1));
        if (capacity <= len || !c.arg(0)) return len + 1;
        m.write(c.arg(0), path, 2 * (len + 1));
        return len;
    }
    case KernelOp::volume_name_a: {
        Scratch point{vm_}, out{vm_};
        const auto wide = wide_copy(point, acp::decode(c.narrow(c.arg(0))));
        const auto capacity = Dword(c.arg(2));
        out.address = vm_.allocate(2 * std::max<Dword>(capacity, 1), true);
        if (!out.address) { c.error(8); return 0; }
        const std::array<Va, 3> args{wide, out.address, capacity};
        Call proxy(m, args);
        const auto ok = kernel_extra_api("GetVolumeNameForVolumeMountPointW", proxy, t).value_or(0);
        c.error(proxy.error());
        if (!ok) return 0;
        const auto narrow = acp::encode(c.wide(out.address));
        m.write(c.arg(1), narrow.c_str(), narrow.size() + 1);
        return 1;
    }
    case KernelOp::idle_cycle_time:
    case KernelOp::idle_cycle_time_ex: {
        // ([group,] length*, cycles*): one 64-bit count per logical processor.
        const unsigned i = op == KernelOp::idle_cycle_time_ex ? 1 : 0;
        if (i && Dword(c.arg(0))) { c.error(87); return 0; }
        const auto length = c.arg(i), buffer = c.arg(i + 1);
        if (!length) { c.error(87); return 0; }
        constexpr Dword needed = 8 * 8;
        const auto capacity = m.read<Dword>(length);
        if (!buffer && capacity) return 1;
        m.write<Dword>(length, needed);
        if (!buffer) return 1;
        if (capacity < needed) { c.error(24); return 0; } // ERROR_BAD_LENGTH
        // Idle cycles grow with elapsed time; nominal 1 GHz per processor.
        const auto half = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count() / 2;
        std::array<std::int64_t, 8> out;
        out.fill(half);
        m.write(buffer, out.data(), needed);
        return 1;
    }
    // 64-bit processes always run with DEP enabled and permanent.
    case KernelOp::get_process_dep:
        if (!current(c.arg(0))) { c.error(5); return 0; }
        if (!c.arg(1) || !c.arg(2)) { c.error(87); return 0; }
        m.write<Dword>(c.arg(1), 1);  // PROCESS_DEP_ENABLE
        m.write<Dword>(c.arg(2), 1);
        return 1;
    case KernelOp::set_process_dep: c.error(50); return 0;
    case KernelOp::get_system_dep: return 2; // OptOut

    // ntdll
    case KernelOp::rtl_register_wait:
        // (handle*, object, callback, context, timeout, flags) are the
        // RegisterWaitForSingleObject arguments with an NTSTATUS result.
        if (!forward(threads_, "RegisterWaitForSingleObject", {c.arg(0), c.arg(1), c.arg(2), c.arg(3),
                                                               Dword(c.arg(4)), Dword(c.arg(5))}))
            return status_from_error(c.error());
        return status_success;
    case KernelOp::rtl_deregister_wait:
    case KernelOp::rtl_deregister_wait_ex: {
        const auto ok = op == KernelOp::rtl_deregister_wait_ex
            ? forward(threads_, "UnregisterWaitEx", {c.arg(0), c.arg(1)})
            : forward(threads_, "UnregisterWait", {c.arg(0)});
        if (!ok) return c.error() == 997 ? 0x103u : status_from_error(c.error()); // STATUS_PENDING
        return status_success;
    }
    case KernelOp::query_system_time: {
        if (!c.arg(0)) return status_access_violation;
        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() * 10 + 116444736000000000ll;
        m.write<std::int64_t>(c.arg(0), now);
        return status_success;
    }
    case KernelOp::query_timer_res:
        // (coarsest, finest, current) in 100 ns units: 15.625 ms to 0.5 ms.
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return status_access_violation;
        m.write<Dword>(c.arg(0), 156250);
        m.write<Dword>(c.arg(1), 5000);
        m.write<Dword>(c.arg(2), 156250);
        return status_success;
    case KernelOp::set_timer_res:
        if (c.arg(2)) m.write<Dword>(c.arg(2), 156250);
        return status_success;
    case KernelOp::free_vm:
    case KernelOp::protect_vm:
    case KernelOp::query_vm: {
        // A child runs the service for its parent (child_control.cpp).
        const bool foreign = !current(c.arg(0));
        if (foreign && !process_.remote(c.arg(0))) return status_invalid_handle;
        auto remote = [&](Name service, std::initializer_list<Va> args) -> Va {
            const auto last = c.error();
            c.error(0);
            const auto value = t.call(resolve(t, load(t, "kernel32.dll", true), service, 0, true),
                                      std::span(args.begin(), args.size()));
            const auto status = value ? status_success : status_from_error(c.error());
            c.error(last);
            return status;
        };
        if (op == KernelOp::free_vm) {
            // (process, base*, size*, type)
            if (!c.arg(1) || !c.arg(2)) return status_access_violation;
            auto base = m.read<Va>(c.arg(1)), size = m.read<Va>(c.arg(2));
            if (foreign) return remote("VirtualFreeEx", {c.arg(0), base, size, Dword(c.arg(3))});
            if (const auto status = vm_.free_pages(base, size, Dword(c.arg(3)))) return status;
            m.write<Va>(c.arg(1), base);
            m.write<Va>(c.arg(2), size);
            return status_success;
        }
        if (op == KernelOp::protect_vm) {
            // (process, base*, size*, new protection, old protection*)
            if (!c.arg(1) || !c.arg(2) || !c.arg(4)) return status_access_violation;
            const auto base = m.read<Va>(c.arg(1)), size = m.read<Va>(c.arg(2));
            if (foreign) {
                if (const auto status = remote("VirtualProtectEx", {c.arg(0), base, size, Dword(c.arg(3)), c.arg(4)}))
                    return status;
            } else if (!forward(vm_, "VirtualProtect", {base, size, Dword(c.arg(3)), c.arg(4)})) {
                if (c.error() == 87 && size) return 0xc0000045; // STATUS_INVALID_PAGE_PROTECTION
                if (c.error() != 487) return status_from_error(c.error());
                m.write<Dword>(c.arg(4), 1); // PAGE_NOACCESS
                return memory_.region(base & ~Va{0xfff}).allocation_base ? 0xc000002d : 0xc0000018; // STATUS_NOT_COMMITTED
            }
            m.write<Va>(c.arg(1), base & ~Va{0xfff});
            m.write<Va>(c.arg(2), ((base + size + 0xfff) & ~Va{0xfff}) - (base & ~Va{0xfff}));
            return status_success;
        }
        // query_vm: (process, base, class, buffer, length, returned*):
        // MemoryBasicInformation (0) and MemoryRegionInformation (3).
        if (c.arg(2) == 3 && !foreign) {
            if (c.arg(4) < 40) return 0xc0000004;
            const auto scratch = vm_.allocate(48, true);
            if (!scratch) return 0xc0000017;
            std::array<Va, 5> info{};
            for (Va at = c.arg(1) & ~Va{0xfff};;) {
                if (!forward(vm_, "VirtualQuery", {at, scratch, 48})) break;
                const auto region = m.read<std::array<Va, 6>>(scratch);
                if (!region[1] || (info[0] && region[1] != info[0])) break;
                if (!info[0]) {
                    info[0] = region[1];
                    info[1] = Dword(region[2]) | Va(Dword(region[5]) == 0x20000) << 32;
                    if (at != region[1]) { at = region[1]; continue; }
                }
                info[2] += region[3];
                if (Dword(region[4]) == 0x1000) info[3] += region[3];
                at = region[0] + region[3];
            }
            vm_.release(scratch);
            if (!info[0]) return 0xc0000141; // STATUS_INVALID_ADDRESS
            const auto bytes = std::min<Va>(c.arg(4), info.size() * 8);
            m.write(c.arg(3), info.data(), bytes);
            if (c.arg(5)) m.write<Va>(c.arg(5), bytes);
            return status_success;
        }
        if (c.arg(2) != 0) return status_invalid_info_class;
        if (foreign) {
            const auto status = remote("VirtualQueryEx", {c.arg(0), c.arg(1), c.arg(3), c.arg(4)});
            if (!status && c.arg(5)) m.write<Va>(c.arg(5), 48);
            return status;
        }
        if (c.arg(4) < 48) return 0xc0000004; // STATUS_INFO_LENGTH_MISMATCH
        const auto written = forward(vm_, "VirtualQuery", {c.arg(1), c.arg(3), c.arg(4)});
        if (!written) return status_from_error(c.error());
        if (c.arg(5)) m.write<Va>(c.arg(5), written);
        return status_success;
    }

    // A SID is revision 1, a sub-authority count, a six-byte big-endian
    // identifier authority and that many 32-bit sub-authorities (max 68 bytes).
    case KernelOp::sid_length_required: return 8 + 4 * Va{Dword(c.arg(0))};
    case KernelOp::sid_length: return 8 + 4 * Va{m.read<std::uint8_t>(c.arg(0) + 1)};
    case KernelOp::sid_valid: {
        const auto sid = c.arg(0);
        if (!sid) return 0;
        const auto hdr = m.read<std::array<std::uint8_t, 2>>(sid);
        return hdr[0] == 1 && hdr[1] <= 15;
    }
    case KernelOp::sid_sub_count: return c.arg(0) + 1;
    case KernelOp::sid_sub_authority: return c.arg(0) + 8 + 4 * Va{Dword(c.arg(1))};
    case KernelOp::sid_identifier_authority: return c.arg(0) + 2;
    case KernelOp::sid_free:
        if (c.arg(0)) vm_.release(c.arg(0));
        return 0;
    case KernelOp::sid_equal:
    case KernelOp::sid_equal_prefix: {
        const auto a = c.arg(0), b = c.arg(1);
        if (!a || !b) return 0;
        const auto ha = m.read<std::array<std::uint8_t, 2>>(a);
        const auto hb = m.read<std::array<std::uint8_t, 2>>(b);
        if (ha[0] != 1 || ha[1] > 15 || hb[0] != 1 || hb[1] > 15 || ha[1] != hb[1]) return 0;
        const Va len = 8 + 4 * Va{ha[1]};
        // The prefix comparison ignores the last sub-authority.
        const Va bytes = op == KernelOp::sid_equal ? len : (ha[1] ? len - 4 : 8);
        std::array<std::uint8_t, 68> x, y;
        m.read(a, x.data(), bytes);
        m.read(b, y.data(), bytes);
        return std::memcmp(x.data(), y.data(), bytes) == 0;
    }
    case KernelOp::sid_init: {
        // (sid, authority*, count)
        const auto count = std::uint8_t(c.arg(2));
        if (count > 15) return status_invalid_parameter;
        std::array<std::uint8_t, 8> hdr;
        hdr[0] = 1;
        hdr[1] = count;
        m.read(c.arg(1), hdr.data() + 2, 6);
        m.write(c.arg(0), hdr.data(), 8);
        return status_success;
    }
    case KernelOp::sid_copy: {
        // (destination length, destination, source)
        const Va bytes = 8 + 4 * Va{m.read<std::uint8_t>(c.arg(2) + 1)};
        if (Dword(c.arg(0)) < bytes) return 0xc0000023; // STATUS_BUFFER_TOO_SMALL
        std::array<std::uint8_t, 128> local;
        if (bytes <= local.size()) {
            m.read(c.arg(2), local.data(), bytes);
            m.write(c.arg(1), local.data(), bytes);
        } else {
            std::vector<std::uint8_t> copy(bytes);
            m.read(c.arg(2), copy.data(), bytes);
            m.write(c.arg(1), copy.data(), bytes);
        }
        return status_success;
    }
    case KernelOp::sid_alloc_init: {
        // (authority*, count, eight sub-authorities, sid*)
        const auto count = std::uint8_t(c.arg(1));
        if (count > 8) return 0xc0000078; // STATUS_INVALID_SID
        if (!c.arg(0) || !c.arg(10)) return status_access_violation;
        const std::size_t size = 8 + 4 * std::size_t{count};
        const auto sid = vm_.allocate(size, true);
        if (!sid) return status_no_memory;
        std::array<std::uint8_t, 40> buf{};
        buf[0] = 1;
        buf[1] = count;
        m.read(c.arg(0), buf.data() + 2, 6);
        for (unsigned i = 0; i < count; ++i) {
            const Dword sub = Dword(c.arg(2 + i));
            std::memcpy(buf.data() + 8 + 4 * i, &sub, 4);
        }
        m.write(sid, buf.data(), size);
        m.write<Va>(c.arg(10), sid);
        return status_success;
    }
    case KernelOp::image_dir_entry: {
        // (base, mapped as image, directory index, size*). A file mapping
        // (or a base with the low bit set) translates the RVA through the
        // section table.
        auto base = c.arg(0);
        bool image = std::uint8_t(c.arg(1)) != 0;
        if (base & 1) { base &= ~Va{1}; image = false; }
        const auto index = std::uint16_t(c.arg(2));
        if (!base || m.read<std::uint16_t>(base) != 0x5a4d) return 0;
        const auto nt = base + m.read<Dword>(base + 0x3c);
        std::array<std::uint8_t, 26> nt_hdr;
        m.read(nt, nt_hdr.data(), nt_hdr.size());
        if (read_le<Dword>(nt_hdr.data(), 0) != 0x4550) return 0;
        const auto optional = nt + 24;
        const auto magic = read_le<std::uint16_t>(nt_hdr.data(), 24);
        const Va count_at = magic == 0x20b ? 108 : magic == 0x10b ? 92 : 0;
        if (!count_at) return 0;
        if (index >= m.read<Dword>(optional + count_at)) return 0;
        const auto dir = m.read<std::array<Dword, 2>>(optional + count_at + 4 + 8 * Va{index});
        const auto rva = dir[0], size = dir[1];
        if (!rva) return 0;
        if (c.arg(3)) m.write<Dword>(c.arg(3), size);
        if (image) return base + rva;
        const auto sections = optional + read_le<std::uint16_t>(nt_hdr.data(), 20);
        const auto number = read_le<std::uint16_t>(nt_hdr.data(), 6);
        std::array<std::uint8_t, 40> sec;
        for (unsigned i = 0; i < number; ++i) {
            m.read(sections + 40 * Va{i}, sec.data(), sec.size());
            const auto virt_size = read_le<Dword>(sec.data(), 8);
            const auto address = read_le<Dword>(sec.data(), 12);
            const auto raw_size = read_le<Dword>(sec.data(), 16);
            const auto raw = read_le<Dword>(sec.data(), 20);
            if (rva >= address && rva < address + std::max(raw_size, virt_size))
                return base + (rva - address) + raw;
        }
        return 0;
    }
    case KernelOp::rtl_queue_work:
        // (function, context, flags) is QueueUserWorkItem with an NTSTATUS.
        if (!forward(threads_, "QueueUserWorkItem", {c.arg(0), c.arg(1), Dword(c.arg(2))}))
            return status_from_error(c.error());
        return status_success;
    case KernelOp::none:
        break;
    }
    return std::nullopt;
}

} // namespace transmute::win64
