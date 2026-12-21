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
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;

constexpr Name kernel_names[]{
    "_lcreat","_lopen","_lclose","_lread","_lwrite","_hread","_hwrite","_llseek","OpenFile",
    "GetSystemPowerStatus","CreateRemoteThread","CreateRemoteThreadEx",
    "Wow64DisableWow64FsRedirection","Wow64RevertWow64FsRedirection","Wow64EnableWow64FsRedirection",
    "GetSystemWow64DirectoryA","GetSystemWow64DirectoryW","GetVolumeNameForVolumeMountPointA",
    "QueryIdleProcessorCycleTime","QueryIdleProcessorCycleTimeEx",
    "GetProcessDEPPolicy","SetProcessDEPPolicy","GetSystemDEPPolicy",
};
constexpr Name nt_names[]{
    "NtQuerySystemTime","ZwQuerySystemTime","NtQueryTimerResolution","NtSetTimerResolution",
    "NtAllocateVirtualMemory","ZwAllocateVirtualMemory","NtFreeVirtualMemory","ZwFreeVirtualMemory",
    "NtProtectVirtualMemory","ZwProtectVirtualMemory","NtQueryVirtualMemory","ZwQueryVirtualMemory",
    "RtlQueueWorkItem","RtlWow64EnableFsRedirection","RtlWow64EnableFsRedirectionEx",
    "RtlRegisterWait","RtlDeregisterWait","RtlDeregisterWaitEx",
};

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

bool listed(Name name) {
    return std::ranges::find(kernel_names,name) != std::end(kernel_names) ||
           std::ranges::find(nt_names,name) != std::end(nt_names);
}

} // namespace

bool Runtime::kernel_core_export(std::string_view library, std::string_view name) {
    if (std::ranges::find(kernel_names,name) != std::end(kernel_names))
        return library == "kernel32.dll" || (library == "kernelbase.dll" && !name.starts_with('_') && name != "OpenFile");
    if (std::ranges::find(nt_names,name) != std::end(nt_names)) return library == "ntdll.dll";
    return false;
}

std::optional<Va> Runtime::kernel_core_api(std::string_view name, Call& c, GuestThread& t) {
    if (!listed(name)) return std::nullopt;
    auto& m = memory_;
    // Run another service with these arguments; its last error stays in c.
    auto forward = [&](auto& owner, Name op, std::vector<Va> values) -> Va {
        Call proxy(m,values);
        const auto result = owner.dispatch(op,proxy).value_or(0);
        c.error(proxy.error());
        return result;
    };
    auto current = [&](Va process) {
        if (process == ~Va{}) return true;
        const std::array<Va,1> args{process};
        Call proxy(m,args);
        return process_.dispatch("GetProcessId",proxy).value_or(0) == ProcessApi::current_id();
    };
    // A guest copy of a narrow path for the wide file services.
    struct Scratch {
        VirtualMemory& vm;
        Va address{};
        ~Scratch() { if (address) vm.release(address); }
    };
    auto wide_copy = [&](Scratch& scratch, const std::u16string& text) {
        scratch.address = vm_.allocate(2 * (text.size() + 1),true);
        if (!scratch.address) throw std::bad_alloc();
        m.write(scratch.address,text.c_str(),2 * (text.size() + 1));
        return scratch.address;
    };

    // 16-bit file functions. HFILE_ERROR is -1; the handle is the Win32 one.
    if (name == "_lcreat" || name == "_lopen") {
        const auto path = acp::decode(c.narrow(c.arg(0)));
        const auto mode = Dword(c.arg(1));
        Scratch scratch{vm_};
        const auto wide = wide_copy(scratch,path);
        Va handle;
        if (name == "_lcreat") {
            // Attribute bits: 1 read-only, 2 hidden, 4 system.
            handle = forward(file_api_,"CreateFileW",{wide,0xc0000000,3,0,2,(mode & 7) ? (mode & 7) : 0x80,0});
        } else {
            constexpr Dword access[]{0x80000000,0x40000000,0xc0000000,0x80000000};
            // OF_SHARE_*: compat 0 and deny none 0x40 share read and write.
            const auto share = (mode & 0x70) == 0x10 ? 0u : (mode & 0x70) == 0x20 ? 1u : (mode & 0x70) == 0x30 ? 2u : 3u;
            handle = forward(file_api_,"CreateFileW",{wide,access[mode & 3],share,0,3,0x80,0});
        }
        return handle; // INVALID_HANDLE_VALUE is HFILE_ERROR
    }
    if (name == "_lclose") {
        const std::array<Va,1> args{c.arg(0)};
        Call proxy(m,args);
        auto closed = file_api_.dispatch("CloseHandle",proxy);
        return closed.value_or(0) ? 0 : 0xffffffff;
    }
    if (name == "_lread" || name == "_hread" || name == "_lwrite" || name == "_hwrite") {
        const bool write = name == "_lwrite" || name == "_hwrite";
        const auto count = name.starts_with("_l") ? Va(Dword(c.arg(2))) : c.arg(2);
        const auto done = vm_.allocate(8,true);
        if (!done) { c.error(8); return 0xffffffff; }
        const auto ok = forward(file_api_,write ? "WriteFile" : "ReadFile",{c.arg(0),c.arg(1),count,done,0});
        // _lwrite with no bytes truncates the file at the current position.
        if (ok && write && !count) forward(file_api_,"SetEndOfFile",{c.arg(0)});
        const auto transferred = m.read<Dword>(done);
        vm_.release(done);
        return ok ? transferred : 0xffffffff;
    }
    if (name == "_llseek") {
        return forward(file_api_,"SetFilePointer",{c.arg(0),Va(std::int64_t(std::int32_t(c.arg(1)))),0,
                                                   Dword(c.arg(2))});
    }
    if (name == "OpenFile") {
        // (path, OFSTRUCT*, style). OFSTRUCT: cBytes, fFixedDisk, nErrCode,
        // two reserved words and a 128-byte szPathName.
        constexpr Dword of_parse = 0x100, of_delete = 0x200, of_create = 0x1000, of_exist = 0x4000;
        const Va info = c.arg(1);
        const Dword style = Dword(c.arg(2));
        const auto path = acp::decode(c.narrow(c.arg(0)));
        if (!info) { c.error(87); return 0xffffffff; }
        m.write<std::uint8_t>(info,136);
        m.write<std::uint8_t>(info + 1,1);
        m.write<std::uint16_t>(info + 2,0);
        std::u16string full;
        try { full = files_.absolute(path); } catch (const FileError&) { full = path; }
        auto narrow = acp::encode(full);
        if (narrow.size() > 127) narrow.resize(127);
        m.write(info + 8,narrow.c_str(),narrow.size() + 1);
        if (style & of_parse) return 0;
        auto failed = [&] {
            m.write<std::uint16_t>(info + 2,std::uint16_t(c.error()));
            return Va{0xffffffff};
        };
        Scratch scratch{vm_};
        const auto wide = wide_copy(scratch,full);
        if (style & of_delete) return forward(file_api_,"DeleteFileW",{wide}) ? 1 : failed();
        constexpr Dword access[]{0x80000000,0x40000000,0xc0000000,0x80000000};
        const auto share = (style & 0x70) == 0x10 ? 0u : (style & 0x70) == 0x20 ? 1u : (style & 0x70) == 0x30 ? 2u : 3u;
        const auto handle = forward(file_api_,"CreateFileW",{wide,access[style & 3],share,0,
                                                             (style & of_create) ? 2u : 3u,0x80,0});
        if (handle == ~Va{}) return failed();
        if (style & of_exist) {
            forward(file_api_,"CloseHandle",{handle});
            return 1;
        }
        return handle;
    }
    if (name == "GetSystemPowerStatus") {
        // SYSTEM_POWER_STATUS on AC power with no system battery.
        if (!c.arg(0)) { c.error(87); return 0; }
        const std::array<std::uint8_t,12> status{1,128,255,0, 0xff,0xff,0xff,0xff, 0xff,0xff,0xff,0xff};
        m.write(c.arg(0),status.data(),status.size());
        return 1;
    }
    if (name == "CreateRemoteThread" || name == "CreateRemoteThreadEx") {
        // (process, security, stack, start, parameter, flags, [attributes], id)
        if (!current(c.arg(0))) { c.error(5); return 0; }
        const bool ex = name.ends_with("Ex");
        if (ex && c.arg(6)) { c.error(87); return 0; } // no attribute list support
        return forward(threads_,"CreateThread",{c.arg(1),c.arg(2),c.arg(3),c.arg(4),c.arg(5),c.arg(ex ? 7 : 6)});
    }
    // A 64-bit process sees the native file system; redirection only
    // applies to WOW64 processes, so there is nothing to disable.
    if (name == "Wow64DisableWow64FsRedirection" || name == "Wow64RevertWow64FsRedirection") {
        if (name.starts_with("Wow64Disable") && c.arg(0)) m.write<Va>(c.arg(0),0);
        c.error(1); // ERROR_INVALID_FUNCTION
        return 0;
    }
    if (name == "Wow64EnableWow64FsRedirection") return 0;
    if (name == "RtlWow64EnableFsRedirection" || name == "RtlWow64EnableFsRedirectionEx")
        return 0xc0000002; // STATUS_NOT_IMPLEMENTED
    if (name == "GetSystemWow64DirectoryA" || name == "GetSystemWow64DirectoryW") {
        const std::u16string path = u"C:\\Windows\\SysWOW64";
        const auto capacity = Dword(c.arg(1));
        if (name.ends_with('W')) {
            if (capacity <= path.size() || !c.arg(0)) return path.size() + 1;
            m.write(c.arg(0),path.c_str(),2 * (path.size() + 1));
            return path.size();
        }
        const auto narrow = acp::encode(path);
        if (capacity <= narrow.size() || !c.arg(0)) return narrow.size() + 1;
        m.write(c.arg(0),narrow.c_str(),narrow.size() + 1);
        return narrow.size();
    }
    if (name == "GetVolumeNameForVolumeMountPointA") {
        Scratch point{vm_}, out{vm_};
        const auto wide = wide_copy(point,acp::decode(c.narrow(c.arg(0))));
        const auto capacity = Dword(c.arg(2));
        out.address = vm_.allocate(2 * std::max<Dword>(capacity,1),true);
        if (!out.address) { c.error(8); return 0; }
        std::vector<Va> args{wide,out.address,capacity};
        Call proxy(m,args);
        const auto ok = kernel_extra_api("GetVolumeNameForVolumeMountPointW",proxy,t).value_or(0);
        c.error(proxy.error());
        if (!ok) return 0;
        const auto narrow = acp::encode(c.wide(out.address));
        m.write(c.arg(1),narrow.c_str(),narrow.size() + 1);
        return 1;
    }

    if (name.starts_with("QueryIdleProcessorCycleTime")) {
        // ([group,] length*, cycles*): one 64-bit count per logical processor.
        const unsigned i = name.ends_with("Ex") ? 1 : 0;
        if (i && Dword(c.arg(0))) { c.error(87); return 0; }
        const auto length = c.arg(i), buffer = c.arg(i + 1);
        if (!length) { c.error(87); return 0; }
        constexpr Dword needed = 8 * 8;
        const auto capacity = m.read<Dword>(length);
        m.write<Dword>(length,needed);
        if (!buffer) return 1;
        if (capacity < needed) { c.error(24); return 0; } // ERROR_BAD_LENGTH
        // Idle cycles grow with elapsed time; nominal 1 GHz per processor.
        const auto cycles = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        for (unsigned p = 0; p < 8; ++p) m.write<std::int64_t>(buffer + 8 * p,cycles / 2);
        return 1;
    }
    // 64-bit processes always run with DEP enabled and permanent.
    if (name == "GetProcessDEPPolicy") {
        if (!current(c.arg(0))) { c.error(5); return 0; }
        if (!c.arg(1) || !c.arg(2)) { c.error(87); return 0; }
        m.write<Dword>(c.arg(1),1);  // PROCESS_DEP_ENABLE
        m.write<Dword>(c.arg(2),1);
        return 1;
    }
    if (name == "SetProcessDEPPolicy") { c.error(50); return 0; }
    if (name == "GetSystemDEPPolicy") return 2; // OptOut

    // ntdll
    if (name == "RtlRegisterWait") {
        // (handle*, object, callback, context, timeout, flags) are the
        // RegisterWaitForSingleObject arguments with an NTSTATUS result.
        if (!forward(threads_,"RegisterWaitForSingleObject",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),Dword(c.arg(4)),
                                                              Dword(c.arg(5))}))
            return status_from_error(c.error());
        return status_success;
    }
    if (name == "RtlDeregisterWait" || name == "RtlDeregisterWaitEx") {
        const bool ex = name.ends_with("Ex");
        const auto ok = ex ? forward(threads_,"UnregisterWaitEx",{c.arg(0),c.arg(1)})
                           : forward(threads_,"UnregisterWait",{c.arg(0)});
        if (!ok) return c.error() == 997 ? 0x103u : status_from_error(c.error()); // STATUS_PENDING
        return status_success;
    }
    if (name.ends_with("QuerySystemTime")) {
        if (!c.arg(0)) return status_access_violation;
        const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() * 10 + 116444736000000000ll;
        m.write<std::int64_t>(c.arg(0),now);
        return status_success;
    }
    if (name == "NtQueryTimerResolution") {
        // (coarsest, finest, current) in 100 ns units: 15.625 ms to 0.5 ms.
        if (!c.arg(0) || !c.arg(1) || !c.arg(2)) return status_access_violation;
        m.write<Dword>(c.arg(0),156250);
        m.write<Dword>(c.arg(1),5000);
        m.write<Dword>(c.arg(2),156250);
        return status_success;
    }
    if (name == "NtSetTimerResolution") {
        if (c.arg(2)) m.write<Dword>(c.arg(2),156250);
        return status_success;
    }
    const bool virtual_memory = name.ends_with("VirtualMemory");
    if (virtual_memory && !current(c.arg(0))) return status_invalid_handle;
    if (name.ends_with("AllocateVirtualMemory")) {
        // (process, base*, zero bits, size*, type, protect)
        if (!c.arg(1) || !c.arg(3)) return status_access_violation;
        if (c.arg(2) > 21 && c.arg(2) < 32) return 0xc00000f3; // STATUS_INVALID_PARAMETER_3
        const auto base = m.read<Va>(c.arg(1)), size = m.read<Va>(c.arg(3));
        if (!size) return 0xc00000f4; // STATUS_INVALID_PARAMETER_4
        const auto result = forward(vm_,"VirtualAlloc",{base,size,Dword(c.arg(4)),Dword(c.arg(5))});
        if (!result) return status_from_error(c.error());
        const auto end = ((base ? base : result) + size + 0xfff) & ~Va{0xfff};
        m.write<Va>(c.arg(1),result);
        m.write<Va>(c.arg(3),end - result);
        return status_success;
    }
    if (name.ends_with("FreeVirtualMemory")) {
        // (process, base*, size*, type)
        if (!c.arg(1) || !c.arg(2)) return status_access_violation;
        const auto base = m.read<Va>(c.arg(1)), size = m.read<Va>(c.arg(2));
        const auto type = Dword(c.arg(3));
        Va region = size;
        if (type == 0x8000) {
            // A release frees the whole region: report its size.
            std::array<std::uint8_t,48> info{};
            const auto scratch = vm_.allocate(48,true);
            if (scratch && forward(vm_,"VirtualQuery",{base,scratch,48})) {
                m.read(scratch,info.data(),info.size());
                std::memcpy(&region,info.data() + 24,8);
            }
            if (scratch) vm_.release(scratch);
        }
        if (!forward(vm_,"VirtualFree",{base,size,type})) return status_from_error(c.error());
        m.write<Va>(c.arg(1),base & ~Va{0xfff});
        m.write<Va>(c.arg(2),type == 0x8000 ? region : ((base + size + 0xfff) & ~Va{0xfff}) - (base & ~Va{0xfff}));
        return status_success;
    }
    if (name.ends_with("ProtectVirtualMemory")) {
        // (process, base*, size*, new protection, old protection*)
        if (!c.arg(1) || !c.arg(2) || !c.arg(4)) return status_access_violation;
        const auto base = m.read<Va>(c.arg(1)), size = m.read<Va>(c.arg(2));
        if (!forward(vm_,"VirtualProtect",{base,size,Dword(c.arg(3)),c.arg(4)})) return status_from_error(c.error());
        m.write<Va>(c.arg(1),base & ~Va{0xfff});
        m.write<Va>(c.arg(2),((base + size + 0xfff) & ~Va{0xfff}) - (base & ~Va{0xfff}));
        return status_success;
    }
    if (name.ends_with("QueryVirtualMemory")) {
        // (process, base, class, buffer, length, returned*). Only
        // MemoryBasicInformation (0) is available.
        if (c.arg(2) != 0) return status_invalid_info_class;
        if (c.arg(4) < 48) return 0xc0000004; // STATUS_INFO_LENGTH_MISMATCH
        const auto written = forward(vm_,"VirtualQuery",{c.arg(1),c.arg(3),c.arg(4)});
        if (!written) return status_from_error(c.error());
        if (c.arg(5)) m.write<Va>(c.arg(5),written);
        return status_success;
    }
    if (name == "RtlQueueWorkItem") {
        // (function, context, flags) is QueueUserWorkItem with an NTSTATUS.
        if (!forward(threads_,"QueueUserWorkItem",{c.arg(0),c.arg(1),Dword(c.arg(2))}))
            return status_from_error(c.error());
        return status_success;
    }
    return std::nullopt;
}

} // namespace transmute::win64
