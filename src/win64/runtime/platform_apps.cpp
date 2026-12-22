// Smaller Win32 services that large applications import directly, from the
// Microsoft Learn reference:
//  - Process snapshots (Pss*) hold the information of
//    PSS_QUERY_PROCESS_INFORMATION and nothing else.
//  - Backing up or loading a registry hive needs privileges a standard user
//    does not hold, and no remote registry can be reached.
//  - The software key provider (ncrypt) stores no keys.
//  - One keyboard layout without an input method editor.
#include "win64/runtime/service_util.hpp"

#include <array>
#include <map>
#include <memory>
#include <mutex>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Context = CoreOps::Context;
using Handler = CoreOps::Handler;
using Entry = CoreOps::Entry;
constexpr std::string_view K = "kernel32.dll", N = "ntdll.dll", A = "advapi32.dll";

struct Snapshots {
    std::mutex mutex;
    std::map<Va,Dword> live; // handle -> process ID
    Va next = 0x50530000;
};
Snapshots& snapshots(Context& x) { return CoreOps::state<Snapshots>(x,"process_snapshots"); }

Va capture_snapshot(Context& x) {
    // (process, flags, thread context flags, HPSS*)
    if (!x.arg(3)) return 87;
    const auto id = Dword(CoreOps::invoke(x,K,"GetProcessId",{x.arg(0)}));
    if (!id) return x.c.error();
    auto& state = snapshots(x);
    std::lock_guard lock(state.mutex);
    const auto handle = state.next += 0x10;
    state.live.emplace(handle,id);
    x.m.write<Va>(x.arg(3),handle);
    return 0;
}
Va query_snapshot(Context& x) {
    // (snapshot, information class, buffer, size)
    constexpr Dword process_information = 0, information_size = 704;
    Dword id;
    {
        auto& state = snapshots(x);
        std::lock_guard lock(state.mutex);
        const auto found = state.live.find(x.arg(0));
        if (found == state.live.end()) return 6;
        id = found->second;
    }
    if (x.arg32(1) != process_information) return x.arg32(1) > 7 ? 87 : 1168; // ERROR_NOT_FOUND: not captured
    if (x.arg32(3) != information_size) return 24; // ERROR_BAD_LENGTH
    const auto handle = CoreOps::invoke(x,K,"OpenProcess",{0x1000,0,id}); // PROCESS_QUERY_LIMITED_INFORMATION
    if (!handle) return x.c.error();
    const auto data = CoreOps::scratch(x,2048);
    const Va basic = data.address, times = basic+64, memory = basic+128, name = basic+256, length = basic+1000;
    const std::vector<std::uint8_t> zero(2048);
    x.m.write(basic,zero.data(),zero.size());
    CoreOps::invoke(x,N,"NtQueryInformationProcess",{handle,0,basic,48,0});
    CoreOps::invoke(x,K,"GetProcessTimes",{handle,times,times+8,times+16,times+24});
    CoreOps::invoke(x,"psapi.dll","GetProcessMemoryInfo",{handle,memory,80});
    x.m.write<Dword>(length,260);
    CoreOps::invoke(x,K,"QueryFullProcessImageNameW",{handle,0,name,length});
    const auto priority = Dword(CoreOps::invoke(x,K,"GetPriorityClass",{handle}));
    CoreOps::invoke(x,K,"CloseHandle",{handle});

    service::Block info(information_size);
    auto copy = [&](std::size_t to, Va from, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i) info.put(to+i,x.m.read<std::uint8_t>(from+i));
    };
    copy(0,basic,4);       // ExitStatus
    copy(8,basic+8,20);    // PebBaseAddress, AffinityMask, BasePriority
    info.put(28,id);
    copy(32,basic+40,4);   // ParentProcessId
    copy(40,times,32);
    info.put(72,priority);
    copy(96,memory+4,4);   // PageFaultCount
    copy(104,memory+8,64); // peak working set ... peak page file usage
    copy(168,memory+72,8); // PrivateUsage
    copy(180,name,520);
    info.write(x.m,x.arg(2));
    return 0;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::platform_apps() {
    static constexpr Handler zero = [](Context&) -> Va { return 0; };
    static constexpr Handler no_keys = [](Context&) -> Va { return 0x80090029; }; // NTE_NOT_SUPPORTED
    static constexpr Entry entries[]{
        {K,"PssCaptureSnapshot",capture_snapshot},
        {K,"PssQuerySnapshot",query_snapshot},
        {K,"PssFreeSnapshot",[](Context& x) -> Va {
            auto& state = snapshots(x);
            std::lock_guard lock(state.mutex);
            return state.live.erase(x.arg(1)) ? 0 : 6;
        }},
        {K,"SetProcessInformation",[](Context& x) -> Va {
            // Memory priority, power throttling and the other classes a
            // process may set for itself are hints without a visible effect.
            const auto kind = x.arg32(1);
            if (kind > 11 || !x.arg(2)) return x.fail(87);
            const Dword needed = kind == 0 ? 4 : kind == 4 ? 12 : 0;
            if (needed && x.arg32(3) != needed) return x.fail(24);
            return 1;
        }},
        {K,"UnmapViewOfFileEx",[](Context& x) -> Va {
            if (x.arg32(1) & ~3u) return x.fail(87);
            return invoke(x,K,"UnmapViewOfFile",{x.arg(0)});
        }},
        {K,"GenerateConsoleCtrlEvent",[](Context& x) -> Va {
            if (x.arg32(0) > 1) return x.fail(87);
            const auto group = x.arg32(1);
            if (group && group != x.c.process_id()) return x.fail(87);
            // The event reaches this process only. Windows runs the handlers
            // on a new thread; the first that returns TRUE ends the search.
            if (const auto handlers = x.r.platform_.console_handlers(x.arg32(0))) {
                const auto start = x.r.register_service(K,"#ConsoleControlEvent");
                const auto thread = invoke(x,K,"CreateThread",{0,0,start,x.arg32(0),0,0});
                if (!thread) return 0;
                invoke(x,K,"CloseHandle",{thread});
            }
            return 1;
        }},
        {K,"#ConsoleControlEvent",[](Context& x) -> Va {
            const Va event = x.arg32(0);
            for (const auto handler : x.r.platform_.console_handlers(x.arg32(0)).value_or(std::vector<Va>{}))
                if (Dword(x.c.callback(handler,std::array<Va,1>{event}))) return 0;
            invoke(x,K,"ExitProcess",{0xc000013a}); // STATUS_CONTROL_C_EXIT
            return 0;
        }},
        {N,"RtlGetLastNtStatus",[](Context& x) -> Va { return x.m.read<Dword>(x.t.cpu.gs_base+0x1250); }},

        {A,"LsaNtStatusToWinError",[](Context& x) { return invoke(x,N,"RtlNtStatusToDosError",{x.arg32(0)}); }},
        {A,"RegSaveKeyW",[](Context&) -> Va { return 1314; }}, // ERROR_PRIVILEGE_NOT_HELD
        {A,"RegSaveKeyA",[](Context&) -> Va { return 1314; }},
        {A,"RegSaveKeyExW",[](Context&) -> Va { return 1314; }},
        {A,"RegConnectRegistryW",[](Context& x) -> Va {
            if (x.arg(0) && x.m.read<char16_t>(x.arg(0))) return 53; // ERROR_BAD_NETPATH
            if (!x.arg(2)) return 87;
            x.m.write<Va>(x.arg(2),x.arg(1));
            return 0;
        }},
        {A,"RegConnectRegistryA",[](Context& x) -> Va {
            if (x.arg(0) && x.m.read<char>(x.arg(0))) return 53;
            if (!x.arg(2)) return 87;
            x.m.write<Va>(x.arg(2),x.arg(1));
            return 0;
        }},
        {"cfgmgr32.dll","CM_Open_DevNode_Key",[](Context&) -> Va { return 0x0d; }}, // CR_NO_SUCH_DEVINST

        {"imm32.dll","ImmGetConversionStatus",[](Context& x) -> Va {
            if (!x.arg(0)) return 0;
            for (unsigned i : {1u,2u}) if (x.arg(i)) x.m.write<Dword>(x.arg(i),0);
            return 1;
        }},
        {"imm32.dll","ImmGetCandidateListW",zero},
        {"imm32.dll","ImmGetCandidateListA",zero},
        {"imm32.dll","ImmGetIMEFileNameA",zero},
        {"imm32.dll","ImmGetIMEFileNameW",zero},

        {"shlwapi.dll","PathIsDirectoryEmptyW",[](Context& x) -> Va {
            if (!x.arg(0)) return 0;
            auto path = x.c.wide(x.arg(0));
            if (path.empty()) return 0;
            if (path.back() != u'\\') path += u'\\';
            path += u'*';
            const auto data = scratch(x,2048);
            const Va pattern = data.address+592;
            if (path.size() > 700) return 0;
            x.m.write(pattern,path.c_str(),(path.size()+1)*2);
            const auto find = invoke(x,K,"FindFirstFileW",{pattern,data.address});
            if (find == ~Va{}) return 0;
            bool empty = true;
            do {
                const auto name = x.c.wide(data.address+44,260);
                empty = name == u"." || name == u"..";
            } while (empty && Dword(invoke(x,K,"FindNextFileW",{find,data.address})));
            invoke(x,K,"FindClose",{find});
            return empty;
        }},
        {"shlwapi.dll","AssocQueryKeyA",[](Context&) -> Va { return 0x80070483; }}, // ERROR_NO_ASSOCIATION
        {"shlwapi.dll","AssocQueryKeyW",[](Context&) -> Va { return 0x80070483; }},

        {"ncrypt.dll","NCryptOpenStorageProvider",no_keys},
        {"ncrypt.dll","NCryptCreatePersistedKey",no_keys},
        {"ncrypt.dll","NCryptDeleteKey",no_keys},
        {"ncrypt.dll","NCryptExportKey",no_keys},
        {"ncrypt.dll","NCryptFinalizeKey",no_keys},
        {"ncrypt.dll","NCryptFreeObject",[](Context&) -> Va { return 0x80090026; }}, // NTE_INVALID_HANDLE
        {"ncrypt.dll","NCryptImportKey",no_keys},
        {"ncrypt.dll","NCryptSetProperty",no_keys},
        {"secur32.dll","SetContextAttributesA",[](Context&) -> Va { return 0x80090302; }}, // SEC_E_UNSUPPORTED_FUNCTION
        {"secur32.dll","SetContextAttributesW",[](Context&) -> Va { return 0x80090302; }},
    };
    return entries;
}

} // namespace transmute::win64
