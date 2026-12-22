// Processor topology, NUMA, memory-state and extended CONTEXT services that
// managed runtimes query during startup. The guest topology is the one
// GetLogicalProcessorInformation and GetSystemInfo already publish: one
// processor group, one NUMA node and package, eight logical processors.
#include "win64/runtime/cache_topology.hpp"
#include "win64/runtime/runtime.hpp"

#include <mach/mach.h>
extern "C" {
#include <mach/thread_state.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;
constexpr Dword invalid_parameter = 87, insufficient_buffer = 122, not_locked = 158;
constexpr Va processor_mask = 0xff;
constexpr unsigned processors = 8;

constexpr Name names[]{
    "GetProcessGroupAffinity","GetLogicalProcessorInformationEx","GetNumaHighestNodeNumber",
    "GetNumaProcessorNode","GetNumaProcessorNodeEx","GetNumaNodeProcessorMask","GetNumaNodeProcessorMaskEx",
    "VirtualAllocExNuma","VirtualLock","VirtualUnlock","FlushProcessWriteBuffers",
    "CreateMemoryResourceNotification","QueryMemoryResourceNotification",
    "QueryThreadCycleTime","QueryProcessCycleTime",
    "InitializeContext","InitializeContext2","CopyContext","LocateXStateFeature",
    "SetXStateFeaturesMask","GetXStateFeaturesMask","GetEnabledXStateFeatures",
    "RoInitialize","RoUninitialize",
    "SaferIdentifyLevel","SaferCreateLevel","SaferCloseLevel","SaferComputeTokenFromLevel",
    "SaferGetLevelInformation","CoWaitForMultipleHandles",
    "RtlQueryProcessPlaceholderCompatibilityMode","RtlSetProcessPlaceholderCompatibilityMode"
};

// Process-wide placeholder compatibility mode (PHCM_*). No cloud-file
// placeholders exist here, so the mode only round-trips.
std::atomic<int> placeholder_mode{1}; // PHCM_DISGUISE_PLACEHOLDER

// Software Restriction Policies. No policy is configured, so every code
// identity resolves to the Fully Trusted level in machine scope.
// https://learn.microsoft.com/windows/win32/api/winsafer/
struct SaferLevels {
    static constexpr Dword fully_trusted = 0x40000, machine_scope = 1;
    std::mutex mutex;
    std::map<Va,Dword> levels;
    Va next{0x5afe0010};
    Va open(Dword id) {
        std::lock_guard lock(mutex);
        const auto handle = next;
        next += 0x10;
        levels.emplace(handle,id);
        return handle;
    }
    std::optional<Dword> find(Va handle) {
        std::lock_guard lock(mutex);
        const auto it = levels.find(handle);
        if (it == levels.end()) return std::nullopt;
        return it->second;
    }
    bool close(Va handle) {
        std::lock_guard lock(mutex);
        return levels.erase(handle) != 0;
    }
};
SaferLevels& safer_levels() {
    static SaferLevels levels;
    return levels;
}

// SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX records, each with an 8-byte
// {Relationship, Size} header and a GROUP_AFFINITY {Mask, Group, Reserved}.
void put_affinity(std::vector<std::uint8_t>& out, std::size_t at, Va mask) {
    std::memcpy(out.data() + at, &mask, sizeof(mask));
}

std::vector<std::uint8_t> topology(Dword relation) {
    std::vector<std::uint8_t> out;
    auto record = [&](Dword kind, Dword size) {
        const auto at = out.size();
        out.resize(at + size);
        std::memcpy(out.data() + at, &kind, 4);
        std::memcpy(out.data() + at + 4, &size, 4);
        return at + 8;
    };
    auto wanted = [&](Dword kind) { return relation == 0xffff || relation == kind; };
    // PROCESSOR_RELATIONSHIP: Flags, EfficiencyClass, Reserved[20], GroupCount, GroupMask[]
    if (wanted(0)) for (unsigned i = 0; i < processors; ++i) {
        const auto body = record(0,48);
        out[body + 22] = 1;
        put_affinity(out,body + 24,Va{1} << i);
    }
    // NUMA_NODE_RELATIONSHIP: NodeNumber, Reserved[18], GroupCount, GroupMask
    if (wanted(1)) {
        const auto body = record(1,48);
        out[body + 22] = 1;
        put_affinity(out,body + 24,processor_mask);
    }
    // CACHE_RELATIONSHIP: Level, Associativity, LineSize, CacheSize, Type,
    // Reserved[18], GroupCount, GroupMask
    if (wanted(2)) for (const auto& cache : cache_levels)
        for (unsigned i = 0; i < (cache.shared ? 1 : processors); ++i) {
            const auto body = record(2,56);
            out[body] = cache.level;
            out[body + 1] = cache.associativity;
            std::memcpy(out.data() + body + 2,&cache.line,2);
            std::memcpy(out.data() + body + 4,&cache.size,4);
            std::memcpy(out.data() + body + 8,&cache.type,4);
            out[body + 30] = 1;
            put_affinity(out,body + 32,cache.shared ? processor_mask : Va{1} << i);
        }
    if (wanted(3)) {
        const auto body = record(3,48);
        out[body + 22] = 1;
        put_affinity(out,body + 24,processor_mask);
    }
    // GROUP_RELATIONSHIP: MaximumGroupCount, ActiveGroupCount, Reserved[20],
    // PROCESSOR_GROUP_INFO { MaximumProcessorCount, ActiveProcessorCount,
    // Reserved[38], ActiveProcessorMask }.
    if (wanted(4)) {
        const auto body = record(4,80);
        out[body] = 1;
        out[body + 2] = 1;
        out[body + 24] = processors;
        out[body + 25] = processors;
        put_affinity(out,body + 24 + 40,processor_mask);
    }
    return out;
}

// CONTEXT (0x4d0 bytes, 16-byte aligned), CONTEXT_EX (three chunks), then a
// 64-byte aligned XSAVE header and AVX area when CONTEXT_XSTATE is present.
constexpr Va context_ex_size = 24;
struct Layout {
    Va context, length;
};

Layout context_layout(Va buffer, unsigned flags) {
    const bool xstate = flags & context_flag::xstate;
    const auto context = (buffer + 15) & ~Va{15};
    const auto ex = context + context_size;
    auto end = ex + context_ex_size;
    if (xstate) end = ((end + 63) & ~Va{63}) + xstate_size;
    return {context, end - buffer};
}

// Upper bound used when the caller only asks for the size.
Va context_length(unsigned flags) {
    const bool xstate = flags & context_flag::xstate;
    return 15 + context_size + context_ex_size + (xstate ? 63 + xstate_size : 0);
}

void flush_write_buffers() {
    // Interrupting every other thread of this task serializes it, which
    // drains its store buffer before the call returns.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    thread_act_array_t threads{};
    mach_msg_type_number_t count{};
    if (task_threads(mach_task_self(),&threads,&count) != KERN_SUCCESS) return;
    const auto self = mach_thread_self();
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        if (threads[i] != self) {
            uintptr_t sp{};
            std::array<uintptr_t,128> registers{};
            std::size_t n = registers.size();
            thread_get_register_pointer_values(threads[i],&sp,&n,registers.data());
        }
        mach_port_deallocate(mach_task_self(),threads[i]);
    }
    mach_port_deallocate(mach_task_self(),self);
    vm_deallocate(mach_task_self(),reinterpret_cast<vm_address_t>(threads),count * sizeof(*threads));
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

} // namespace

bool Runtime::compat_system_export(std::string_view library, std::string_view name) {
    if (std::ranges::find(names,name) == std::end(names)) return false;
    if (name.starts_with("Safer")) return library == "advapi32.dll";
    // Served by Runtime::dispatch through the Win32 wait.
    if (name == "CoWaitForMultipleHandles") return library == "ole32.dll" || library == "combase.dll";
    if (name.starts_with("Rtl")) return library == "ntdll.dll";
    // api-ms-win-core-winrt-l1-1-0 resolves to kernel32 here; combase is
    // the Windows home of the Windows Runtime apartment functions.
    if (name.starts_with("Ro")) return library == "kernel32.dll" || library == "combase.dll";
    return library == "kernel32.dll" || library == "kernelbase.dll";
}

std::optional<Va> Runtime::compat_system_api(std::string_view name, Call& c, GuestThread& t) {
    if (std::ranges::find(names,name) == std::end(names)) return std::nullopt;
    auto forward = [&](auto& target, Name op, std::initializer_list<Va> values) -> Va {
        std::vector<Va> args(values);
        Call proxy(memory_,args);
        const auto result = target.dispatch(op,proxy).value_or(0);
        if (!result && proxy.error()) c.error(proxy.error());
        return result;
    };
    try {
    if (name == "GetProcessGroupAffinity") {
        const auto count = c.arg(1);
        if (!count) { c.error(invalid_parameter); return 0; }
        const auto capacity = memory_.read<std::uint16_t>(count);
        memory_.write<std::uint16_t>(count,1);
        if (capacity < 1 || !c.arg(2)) { c.error(insufficient_buffer); return 0; }
        memory_.write<std::uint16_t>(c.arg(2),0);
        return 1;
    }
    if (name == "GetLogicalProcessorInformationEx") {
        const auto relation = static_cast<Dword>(c.arg(0));
        if (relation > 7 && relation != 0xffff) { c.error(invalid_parameter); return 0; }
        const auto data = topology(relation);
        if (!c.arg(2)) { c.error(invalid_parameter); return 0; }
        const auto capacity = memory_.read<Dword>(c.arg(2));
        memory_.write<Dword>(c.arg(2),static_cast<Dword>(data.size()));
        if (capacity < data.size() || !c.arg(1)) { c.error(insufficient_buffer); return 0; }
        if (!data.empty()) memory_.write(c.arg(1),data.data(),data.size());
        return 1;
    }
    if (name == "GetNumaHighestNodeNumber") {
        if (!c.arg(0)) { c.error(invalid_parameter); return 0; }
        memory_.write<Dword>(c.arg(0),0);
        return 1;
    }
    if (name == "GetNumaProcessorNode" || name == "GetNumaProcessorNodeEx") {
        const bool ex = name.ends_with("Ex");
        unsigned group = 0, number;
        if (ex) {
            if (!c.arg(0)) { c.error(invalid_parameter); return 0; }
            group = memory_.read<std::uint16_t>(c.arg(0));
            number = memory_.read<std::uint8_t>(c.arg(0) + 2);
        } else {
            number = static_cast<std::uint8_t>(c.arg(0));
        }
        const auto node = c.arg(1);
        if (!node) { c.error(invalid_parameter); return 0; }
        if (group || number >= processors) {
            if (ex) memory_.write<std::uint16_t>(node,0xffff);
            else memory_.write<std::uint8_t>(node,0xff);
            c.error(invalid_parameter);
            return 0;
        }
        if (ex) memory_.write<std::uint16_t>(node,0);
        else memory_.write<std::uint8_t>(node,0);
        return 1;
    }
    if (name == "GetNumaNodeProcessorMask" || name == "GetNumaNodeProcessorMaskEx") {
        const bool ex = name.ends_with("Ex");
        const auto node = ex ? static_cast<std::uint16_t>(c.arg(0)) : static_cast<std::uint8_t>(c.arg(0));
        if (!c.arg(1)) { c.error(invalid_parameter); return 0; }
        if (node) { c.error(invalid_parameter); return 0; }
        if (ex) memory_.write(c.arg(1),std::array<Va,2>{processor_mask,0});
        else memory_.write<Va>(c.arg(1),processor_mask);
        return 1;
    }
    if (name == "VirtualAllocExNuma") {
        // The single node 0 holds all memory. NUMA_NO_PREFERRED_NODE is ~0.
        const auto node = static_cast<Dword>(c.arg(5));
        if (node != 0 && node != ~Dword{}) { c.error(invalid_parameter); return 0; }
        return forward(vm_,"VirtualAllocEx",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),c.arg(4)});
    }
    if (name == "VirtualLock" || name == "VirtualUnlock") {
        // Pages are never locked into the working set. Locking a committed
        // range succeeds; unlocking always reports that nothing was locked.
        std::array<std::uint8_t,48> info{};
        const auto info_address = vm_.allocate(sizeof(info));
        if (!info_address) { c.error(8); return 0; }
        const auto bytes = forward(vm_,"VirtualQuery",{c.arg(0),info_address,sizeof(info)});
        if (bytes) memory_.read(info_address,info.data(),info.size());
        vm_.release(info_address);
        Dword state;
        std::memcpy(&state,info.data() + 32,sizeof(state));
        Va region_base, region_size;
        std::memcpy(&region_base,info.data(),8);
        std::memcpy(&region_size,info.data() + 24,8);
        const auto end = c.arg(0) + c.arg(1);
        if (!bytes || !c.arg(1) || state != 0x1000 || end > region_base + region_size) {
            c.error(487); // ERROR_INVALID_ADDRESS
            return 0;
        }
        if (name == "VirtualUnlock") { c.error(not_locked); return 0; }
        return 1;
    }
    if (name == "FlushProcessWriteBuffers") {
        flush_write_buffers();
        return 0;
    }
    if (name == "CreateMemoryResourceNotification") {
        // LowMemoryResourceNotification (0) is never signaled because the
        // guest is never told memory is low; HighMemory (1) always is.
        const auto type = static_cast<Dword>(c.arg(0));
        if (type > 1) { c.error(invalid_parameter); return 0; }
        return forward(threads_,"CreateEventW",{0,1,type,0});
    }
    if (name == "QueryMemoryResourceNotification") {
        if (!c.arg(1)) { c.error(invalid_parameter); return 0; }
        const auto result = forward(threads_,"WaitForSingleObject",{c.arg(0),0});
        if (static_cast<Dword>(result) == ~Dword{}) return 0;
        memory_.write<Dword>(c.arg(1),static_cast<Dword>(result) == 0 ? 1 : 0);
        return 1;
    }
    if (name == "QueryThreadCycleTime" || name == "QueryProcessCycleTime") {
        // Cycles are counted at the 1 GHz rate the guest TSC uses.
        if (!c.arg(1)) { c.error(invalid_parameter); return 0; }
        const auto scratch = vm_.allocate(32,true);
        if (!scratch) { c.error(8); return 0; }
        const bool thread = name == "QueryThreadCycleTime";
        const auto ok = thread
            ? forward(threads_,"GetThreadTimes",{c.arg(0),scratch,scratch+8,scratch+16,scratch+24})
            : forward(platform_,"GetProcessTimes",{c.arg(0),scratch,scratch+8,scratch+16,scratch+24});
        const auto kernel = memory_.read<std::uint64_t>(scratch+16), user = memory_.read<std::uint64_t>(scratch+24);
        vm_.release(scratch);
        if (!ok) return 0;
        memory_.write<std::uint64_t>(c.arg(1),(kernel + user) * 100);
        return 1;
    }
    if (name == "RtlQueryProcessPlaceholderCompatibilityMode") return static_cast<Va>(placeholder_mode.load());
    if (name == "RtlSetProcessPlaceholderCompatibilityMode") {
        // Returns the previous mode, or PHCM_ERROR_INVALID_PARAMETER (-1).
        const auto mode = static_cast<std::int8_t>(c.arg(0));
        if (mode < 0 || mode > 2) return static_cast<Va>(std::int64_t{-1});
        return static_cast<Va>(placeholder_mode.exchange(mode));
    }
    if (name.starts_with("Safer")) {
        constexpr Dword invalid_handle = 6, not_supported = 50;
        auto& safer = safer_levels();
        if (name == "SaferIdentifyLevel") {
            // (count, SAFER_CODE_PROPERTIES*, SAFER_LEVEL_HANDLE*, reserved)
            if (!c.arg(2) || (c.arg(0) && !c.arg(1))) { c.error(invalid_parameter); return 0; }
            memory_.write<Va>(c.arg(2),safer.open(SaferLevels::fully_trusted));
            return 1;
        }
        if (name == "SaferCreateLevel") {
            // (scope, level, flags, SAFER_LEVEL_HANDLE*, reserved)
            const auto scope = Dword(c.arg(0)), level = Dword(c.arg(1));
            constexpr Dword known[]{0,0x1000,0x10000,0x20000,0x40000};
            if ((scope != 1 && scope != 2) || std::ranges::find(known,level) == std::end(known) || !c.arg(3)) {
                c.error(invalid_parameter);
                return 0;
            }
            memory_.write<Va>(c.arg(3),safer.open(level));
            return 1;
        }
        if (name == "SaferCloseLevel") {
            if (!safer.close(c.arg(0))) { c.error(invalid_handle); return 0; }
            return 1;
        }
        const auto level = safer.find(c.arg(0));
        if (!level) { c.error(invalid_handle); return 0; }
        if (name == "SaferGetLevelInformation") {
            // (handle, class, buffer, size, returned): SaferObjectLevelId=1,
            // SaferObjectScopeId=2 are DWORDs.
            const auto kind = Dword(c.arg(1));
            if (kind != 1 && kind != 2) { c.error(not_supported); return 0; }
            if (c.arg(4)) memory_.write<Dword>(c.arg(4),4);
            if (!c.arg(2) || Dword(c.arg(3)) < 4) { c.error(insufficient_buffer); return 0; }
            memory_.write<Dword>(c.arg(2),kind == 1 ? *level : SaferLevels::machine_scope);
            return 1;
        }
        // SaferComputeTokenFromLevel(handle, in token, out token*, flags,
        // reserved). SAFER_TOKEN_NULL_IF_EQUAL (1) reports an unrestricted
        // level with a null token. Restricted tokens are not modelled.
        if (!c.arg(2)) { c.error(invalid_parameter); return 0; }
        if (*level == SaferLevels::fully_trusted && (c.arg(3) & 1)) {
            memory_.write<Va>(c.arg(2),0);
            return 1;
        }
        c.error(not_supported);
        return 0;
    }
    if (name == "RoInitialize" || name == "RoUninitialize") {
        // A Windows Runtime apartment is a COM apartment: RO_INIT_MULTITHREADED
        // (1) joins the MTA and RO_INIT_SINGLETHREADED (0) creates an STA.
        const bool enter = name == "RoInitialize";
        const auto type = static_cast<Dword>(c.arg(0));
        if (enter && type > 1) return 0x80070057; // E_INVALIDARG
        const std::array<Va,2> args{0,type == 1 ? 0u : 2u};
        Call proxy(memory_,args);
        const auto result = com_.dispatch(enter ? "CoInitializeEx" : "CoUninitialize",proxy,t.cpu.gs_base).value_or(0);
        return enter ? result : 0;
    }
    if (name == "GetEnabledXStateFeatures") return xstate_enabled;
    if (name == "InitializeContext" || name == "InitializeContext2") {
        const bool two = name == "InitializeContext2";
        const auto buffer = c.arg(0);
        const auto flags = static_cast<Dword>(c.arg(1));
        const auto out = c.arg(2), length = c.arg(3);
        if (two && (c.arg(4) & ~xstate_enabled)) { c.error(invalid_parameter); return 0; }
        if (!length || !(flags & context_flag::amd64) ||
            (flags & ~(context_flag::amd64 | context_flag::groups | context_flag::xstate | context_flag::ignored))) {
            c.error(invalid_parameter);
            return 0;
        }
        const auto capacity = memory_.read<Dword>(length);
        if (!buffer) {
            memory_.write<Dword>(length,static_cast<Dword>(context_length(flags)));
            c.error(insufficient_buffer);
            return 0;
        }
        const auto layout = context_layout(buffer,flags);
        if (capacity < layout.length) {
            memory_.write<Dword>(length,static_cast<Dword>(context_length(flags)));
            c.error(insufficient_buffer);
            return 0;
        }
        const auto context = layout.context, ex = context + context_size;
        const auto total = static_cast<Dword>(buffer + layout.length - context);
        std::vector<std::uint8_t> zero(total);
        memory_.write(context,zero.data(),zero.size());
        memory_.write<Dword>(context + 0x30,flags);
        const auto back = -static_cast<std::int32_t>(context_size);
        memory_.write<std::int32_t>(ex,back);
        memory_.write<Dword>(ex + 4,total);
        memory_.write<std::int32_t>(ex + 8,back);
        memory_.write<Dword>(ex + 12,static_cast<Dword>(context_size));
        if (flags & context_flag::xstate) {
            const auto area = (ex + context_ex_size + 63) & ~Va{63};
            memory_.write<std::int32_t>(ex + 16,static_cast<std::int32_t>(area - ex));
            memory_.write<Dword>(ex + 20,static_cast<Dword>(xstate_size));
        } else {
            memory_.write<std::int32_t>(ex + 16,static_cast<std::int32_t>(context_ex_size));
            memory_.write<Dword>(ex + 20,0);
        }
        if (out) memory_.write<Va>(out,context);
        return 1;
    }
    if (name == "LocateXStateFeature") {
        const auto context = c.arg(0);
        const auto feature = static_cast<Dword>(c.arg(1));
        if (!context || !(memory_.read<Dword>(context + 0x30) & context_flag::xstate)) return 0;
        Va address = 0, size = 0;
        if (feature == 0) { address = context + 0x100; size = 512; }        // legacy FXSAVE area
        else if (feature == 1) { address = context + 0x1a0; size = 256; }   // XMM0-15
        else if (feature == 2) {
            const auto area = xstate_area(memory_,context);
            if (area) { address = area + xstate_avx_offset; size = 256; }
        }
        if (address && c.arg(2)) memory_.write<Dword>(c.arg(2),static_cast<Dword>(size));
        return address;
    }
    if (name == "SetXStateFeaturesMask" || name == "GetXStateFeaturesMask") {
        const auto area = c.arg(0) ? xstate_area(memory_,c.arg(0)) : 0;
        if (!area) { c.error(invalid_parameter); return 0; }
        if (name.starts_with("Get")) {
            if (!c.arg(1)) { c.error(invalid_parameter); return 0; }
            // Legacy features are always present in the CONTEXT record.
            memory_.write<std::uint64_t>(c.arg(1),(memory_.read<std::uint64_t>(area) & 4) | 3);
            return 1;
        }
        if (c.arg(1) & ~xstate_enabled) { c.error(invalid_parameter); return 0; }
        memory_.write<std::uint64_t>(area,c.arg(1) & 4);
        return 1;
    }
    if (name == "CopyContext") {
        const auto destination = c.arg(0), source = c.arg(2);
        const auto flags = static_cast<Dword>(c.arg(1));
        if (!destination || !source || !(flags & context_flag::amd64)) { c.error(invalid_parameter); return 0; }
        const auto source_flags = memory_.read<Dword>(source + 0x30);
        const auto destination_flags = memory_.read<Dword>(destination + 0x30);
        const auto groups = flags & source_flags & destination_flags & (context_flag::groups | context_flag::xstate);
        Cpu cpu;
        read_context(memory_,source,cpu);
        std::array<std::uint8_t,context_size> image;
        memory_.read(destination,image.data(),image.size());
        capture_context(cpu,groups,image);
        memory_.write(destination,image.data(),image.size());
        if (groups & context_flag::xstate) {
            const auto from = xstate_area(memory_,source), to = xstate_area(memory_,destination);
            if (!from || !to) { c.error(invalid_parameter); return 0; }
            const auto mask = memory_.read<std::uint64_t>(from) & 4;
            std::array<std::uint8_t,256> avx{};
            if (mask) memory_.read(from + xstate_avx_offset,avx.data(),avx.size());
            memory_.write(to + xstate_avx_offset,avx.data(),avx.size());
            memory_.write<std::uint64_t>(to,mask);
        }
        return 1;
    }
    } catch (const MemoryFault&) {
        c.error(998);
        return 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
