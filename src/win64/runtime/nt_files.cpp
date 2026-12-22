// Native file, memory and loader services that have an exact Win32
// counterpart: each one checks its native arguments, calls the Win32 service
// and reports the outcome as a status and an IO_STATUS_BLOCK.
#include "win64/runtime/nt_util.hpp"

namespace transmute::win64 {
namespace {
using namespace nt_service;

constexpr Dword no_eas = 0xc0000052, eas_unsupported = 0xc000004f, bad_request = 0xc0000010, not_locked_range = 0xc000007e,
    lock_conflict = 0xc0000054, lock_refused = 0xc0000055, not_supported = 0xc00000bb,
    no_entry = 0xc0000225;

// Complete an I/O request: the status block, then the event.
Va complete(Context& x, Va block, Va event, Dword status, Va information = 0) {
    x.m.write(block,std::array<Va,2>{status,information});
    if (event && status != 0x103) win32(x,"SetEvent",{event});
    return status;
}
// Run a Win32 call for a request; its error becomes the request's status.
template <class Body> Va request(Context& x, Va block, Va event, Body body) {
    if (!block) throw Status{nt::access_violation};
    x.m.write<Va>(block,x.m.read<Va>(block)); // both fields must be writable
    x.m.write<Va>(block+8,x.m.read<Va>(block+8));
    if (event) win32(x,"ResetEvent",{event});
    return complete(x,block,event,0,body());
}
Dword last_status(Context& x) {
    switch (const auto error = x.c.error()) {
    case 1: return bad_request;      // STATUS_INVALID_DEVICE_REQUEST
    case 33: return lock_conflict;
    case 158: return not_locked_range;
    case 234: return buffer_overflow;
    case 122: return too_small;
    case 995: return 0xc0000120;     // STATUS_CANCELLED
    case 997: return 0x103;          // STATUS_PENDING
    case 1168: return no_entry;
    default: return status_of(error);
    }
}
void check(Context& x, Va succeeded) { if (!Dword(succeeded)) throw Status{last_status(x)}; }

Va flush_file(Context& x) { // (file[, flags, parameters, size], status block)
    return native(x,[&]() -> Va {
        const auto block = x.arg(x.name.ends_with("Ex") ? 4 : 1);
        return request(x,block,0,[&] {
            check(x,CoreOps::invoke(x,K,"FlushFileBuffers",{x.arg(0)}));
            return Va{};
        });
    });
}
struct Range { Va offset, length; };
Range range(Context& x, unsigned at) { return {x.m.read<Va>(x.arg(at)),x.m.read<Va>(x.arg(at+1))}; }
Va lock_file(Context& x) {
    // (file, event, apc, apc context, status block, offset*, length*, key*, at once, exclusive)
    return native(x,[&]() -> Va {
        if (x.arg(2) || x.arg(3)) return not_implemented;
        const auto [offset,length] = range(x,5);
        const bool at_once = x.arg(8) & 0xff, exclusive = x.arg(9) & 0xff;
        return request(x,x.arg(4),x.arg(1),[&] {
            const auto space = CoreOps::scratch(x,32); // OVERLAPPED
            x.m.write(space.address+16,offset);
            if (!Dword(CoreOps::invoke(x,K,"LockFileEx",{x.arg(0),Va(exclusive)*2+Va(at_once),0,Dword(length),
                                                          length>>32,space.address})))
                throw Status{x.c.error() == 33 ? lock_refused : last_status(x)};
            return Va{};
        });
    });
}
Va unlock_file(Context& x) { // (file, status block, offset*, length*, key*)
    return native(x,[&]() -> Va {
        const auto [offset,length] = range(x,2);
        try {
            return request(x,x.arg(1),0,[&] {
                const auto space = CoreOps::scratch(x,32);
                x.m.write(space.address+16,offset);
                check(x,CoreOps::invoke(x,K,"UnlockFileEx",{x.arg(0),0,Dword(length),length>>32,space.address}));
                return Va{};
            });
        } catch (const Status& status) {
            if (status.value == not_locked_range) x.m.write<std::array<Va,2>>(x.arg(1),{status.value,0});
            throw;
        }
    });
}

// Open by OBJECT_ATTRIBUTES for the time of one call.
struct Opened {
    Context& x;
    Va handle;
    Opened(Context& x, Va attributes, Dword access, Dword options) : x(x) {
        const auto space = CoreOps::scratch(x,32);
        const auto status = Dword(CoreOps::invoke(x,T,"NtOpenFile",
            {space.address,access|0x100000,attributes,space.address+16,7,options|0x20})); // synchronous
        if (status & 0x80000000) throw Status{status};
        handle = x.m.read<Va>(space.address);
    }
    ~Opened() { CoreOps::invoke(x,T,"NtClose",{handle}); }
    Va query(Va out, Va size, Dword kind) {
        const auto space = CoreOps::scratch(x,16);
        return Dword(CoreOps::invoke(x,T,"NtQueryInformationFile",{handle,space.address,out,size,kind}));
    }
};
Va file_attributes(Context& x) { // (attributes, FILE_BASIC_INFORMATION* or FILE_NETWORK_OPEN_INFORMATION*)
    return native(x,[&]() -> Va {
        const bool full = x.name.find("Full") != x.name.npos;
        return Opened(x,x.arg(0),0x80,0x200000).query(x.arg(1),full ? 56 : 40,full ? 34 : 4);
    });
}
Va file_by_name(Context& x) { // (attributes, status block, buffer, size, class)
    return native(x,[&]() -> Va {
        Opened file(x,x.arg(0),0x80,0x200000);
        return Dword(CoreOps::invoke(x,T,"NtQueryInformationFile",
            {file.handle,x.arg(1),x.arg(2),x.arg(3),x.arg32(4)}));
    });
}
Va delete_file(Context& x) { // (attributes)
    return native(x,[&]() -> Va {
        Opened file(x,x.arg(0),0x10000,0x201000); // delete on close
        return 0;
    });
}

// The file systems of a prefix have neither extended attributes nor quotas,
// and their volume labels belong to the host.
Va refuse_with(Context& x, Dword status) {
    return native(x,[&]() -> Va {
        if (Dword(CoreOps::invoke(x,K,"GetFileType",{x.arg(0)})) == 0) return nt::invalid_handle;
        return complete(x,x.arg(1),0,status);
    });
}
Va query_ea(Context& x) { return refuse_with(x,no_eas); }
Va set_ea(Context& x) { return refuse_with(x,eas_unsupported); }
Va quota(Context& x) { return refuse_with(x,bad_request); }
Va set_volume(Context& x) { return refuse_with(x,x.arg32(4) == 2 ? nt::denied : nt::invalid_parameter); }

Va control_file(Context& x) {
    // (file, event, apc, apc context, status block, code, input, size, output, size)
    return native(x,[&]() -> Va {
        const auto file = x.arg(0), event = x.arg(1), block = x.arg(4);
        const auto code = x.arg32(5);
        if (x.arg(2)) return not_implemented;
        return request(x,block,event,[&]() -> Va {
            const auto space = CoreOps::scratch(x,32);
            switch (code) {
            case 0x110008: // FSCTL_PIPE_LISTEN
                if (!Dword(CoreOps::invoke(x,K,"ConnectNamedPipe",{file,0}))) {
                    const auto error = x.c.error();
                    if (error == 535) throw Status{0xc00000b2}; // STATUS_PIPE_CONNECTED
                    if (error == 232) throw Status{0xc00000b1}; // STATUS_PIPE_CLOSING
                    throw Status{last_status(x)};
                }
                return 0;
            case 0x110004: // FSCTL_PIPE_DISCONNECT
                check(x,CoreOps::invoke(x,K,"DisconnectNamedPipe",{file}));
                return 0;
            case 0x11400c: { // FSCTL_PIPE_PEEK: state, available, messages, message length, data
                const auto size = x.arg32(9);
                if (size < 16) throw Status{too_small};
                check(x,CoreOps::invoke(x,K,"PeekNamedPipe",{file,x.arg(8)+16,Va(size-16),space.address,
                                                              space.address+4,space.address+8}));
                const auto got = x.m.read<Dword>(space.address), waiting = x.m.read<Dword>(space.address+4);
                x.m.write(x.arg(8),std::array<Dword,4>{3,waiting,Dword(waiting != 0),
                                                       got+x.m.read<Dword>(space.address+8)});
                return 16+got;
            }
            default:
                check(x,CoreOps::invoke(x,K,"DeviceIoControl",{file,code,x.arg(6),x.arg(7),x.arg(8),x.arg(9),
                                                                space.address,0}));
                return x.m.read<Dword>(space.address);
            }
        });
    });
}
Va cancel_io(Context& x) { // (file[, request's status block], status block)
    return native(x,[&]() -> Va {
        const bool one = x.name.ends_with("Ex"), synchronous = x.name.find("Synchronous") != x.name.npos;
        const auto block = x.arg(one || synchronous ? 2 : 1);
        try {
            return request(x,block,0,[&] {
                if (synchronous) check(x,CoreOps::invoke(x,K,"CancelSynchronousIo",{x.arg(0)}));
                else if (one) check(x,CoreOps::invoke(x,K,"CancelIoEx",{x.arg(0),x.arg(1)}));
                else check(x,CoreOps::invoke(x,K,"CancelIo",{x.arg(0)}));
                return Va{};
            });
        } catch (const Status& status) {
            if (status.value == no_entry) x.m.write<std::array<Va,2>>(block,{status.value,0});
            throw;
        }
    });
}
// Ends a wait of a thread for a pipe; files never make one wait long.
Va cancel_synchronous(Context& x) {
    const auto thread = Dword(CoreOps::invoke(x,K,"GetThreadId",{x.arg(0)}));
    if (!thread) return 0;
    return CoreOps::cancel_request(x,thread) ? 1 : x.fail(1168); // ERROR_NOT_FOUND
}

Va lock_memory(Context& x) { // (process, base**, size**, type): whole pages
    return native(x,[&]() -> Va {
        if (x.arg(0) != process_self) return not_implemented;
        if (const auto type = x.arg32(3); !type || type & ~3u) return nt::invalid_parameter;
        const auto base = x.m.read<Va>(x.arg(1)), size = x.m.read<Va>(x.arg(2));
        if (!size) return nt::invalid_parameter;
        const bool lock = x.name == "NtLockVirtualMemory";
        if (!Dword(CoreOps::invoke(x,K,lock ? "VirtualLock" : "VirtualUnlock",{base,size})))
            return x.c.error() == 158 ? 0xc000002a : x.c.error() == 998 ? nt::access_violation : last_status(x);
        const auto first = base & ~Va{0xfff};
        x.m.write(x.arg(1),first);
        x.m.write(x.arg(2),((base+size+0xfff) & ~Va{0xfff})-first);
        return 0;
    });
}
Va flush_memory(Context& x) { // (process, base**, size**, status block)
    return native(x,[&]() -> Va {
        if (x.arg(0) != process_self) return not_implemented;
        const auto base = x.m.read<Va>(x.arg(1)), size = x.m.read<Va>(x.arg(2));
        if (!Dword(CoreOps::invoke(x,K,"FlushViewOfFile",{base,size}))) return 0xc0000019; // STATUS_NOT_MAPPED_VIEW
        const auto first = base & ~Va{0xfff};
        x.m.write(x.arg(1),first);
        x.m.write(x.arg(2),((base+size+0xfff) & ~Va{0xfff})-first);
        return complete(x,x.arg(3),0,0);
    });
}

// ---- Transactions: no resource manager runs, but the current-transaction
// slot of the thread works as documented for programs that only pass it on. ----
constexpr Va current_transaction = 0x17b8; // TEB.CurrentTransactionHandle
Va get_transaction(Context& x) { return x.m.read<Va>(x.t.cpu.gs_base+current_transaction); }
Va set_transaction(Context& x) { x.m.write(x.t.cpu.gs_base+current_transaction,x.arg(0)); return 1; }
Va create_transaction(Context& x) {
    return native(x,[&]() -> Va { x.m.write<Va>(x.arg(0),0); return not_supported; });
}
Va no_transaction(Context&) { return nt::invalid_handle; }

// ---- Loader ----
Va add_module_reference(Context& x) { // (flags, module)
    return native(x,[&]() -> Va {
        const auto flags = x.arg32(0);
        if (flags & ~1u) return nt::invalid_parameter;
        const auto space = CoreOps::scratch(x,8);
        // FROM_ADDRESS, and PIN for the first flag
        if (!Dword(CoreOps::invoke(x,K,"GetModuleHandleExW",{4u|(flags & 1),x.arg(1),space.address})))
            return nt::invalid_parameter;
        return 0;
    });
}
Va module_by_name(Context& x) { // LdrGetDllHandleEx(flags, path, characteristics, name, module**)
    return native(x,[&]() -> Va {
        const auto flags = x.arg32(0);
        if (flags & ~3u || flags == 3) return nt::invalid_parameter;
        const auto status = Dword(CoreOps::invoke(x,T,"LdrGetDllHandle",{x.arg(1),x.arg(2),x.arg(3),x.arg(4)}));
        if (status || (flags & 1) || !x.arg(4)) return status; // UNCHANGED_REFCOUNT
        const auto space = CoreOps::scratch(x,8);
        CoreOps::invoke(x,K,"GetModuleHandleExW",{4u|((flags>>1) & 1),x.m.read<Va>(x.arg(4)),space.address});
        return 0;
    });
}
Va quiet_threads(Context& x) { // (module)
    return native(x,[&]() -> Va {
        return Dword(CoreOps::invoke(x,K,"DisableThreadLibraryCalls",{x.arg(0)})) ? 0 : 0xc0000135; // DLL not found
    });
}
Va loaded_modules(Context& x) { // (reserved, callback(entry, context, stop*), context)
    return native(x,[&]() -> Va {
        if (x.arg(0) || !x.arg(1)) return nt::invalid_parameter;
        const auto peb = x.m.read<Va>(x.t.cpu.gs_base+0x60), loader = x.m.read<Va>(peb+0x18);
        const auto head = loader+0x10; // InLoadOrderModuleList
        const auto stop = CoreOps::scratch(x,8);
        std::vector<Va> entries;
        for (auto at = x.m.read<Va>(head); at != head && entries.size() < 4096; at = x.m.read<Va>(at)) entries.push_back(at);
        for (const auto entry : entries) {
            const std::array<Va,3> arguments{entry,x.arg(2),stop.address};
            x.c.callback(x.arg(1),arguments);
            if (x.m.read<std::uint8_t>(stop.address)) break;
        }
        return 0;
    });
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::nt_files() {
    static constexpr Entry entries[]{
        {T,"NtFlushBuffersFile",flush_file}, {T,"NtFlushBuffersFileEx",flush_file},
        {T,"NtLockFile",lock_file}, {T,"NtUnlockFile",unlock_file},
        {T,"NtQueryAttributesFile",file_attributes}, {T,"NtQueryFullAttributesFile",file_attributes},
        {T,"NtQueryInformationByName",file_by_name}, {T,"NtDeleteFile",delete_file},
        {T,"NtQueryEaFile",query_ea}, {T,"NtSetEaFile",set_ea},
        {T,"NtQueryQuotaInformationFile",quota}, {T,"NtSetQuotaInformationFile",quota},
        {T,"NtSetVolumeInformationFile",set_volume}, {T,"NtFsControlFile",[](Context& x) -> Va {
            if (x.arg32(5) != 0x110008 || !NamedPipes::owns(x.arg(0))) return control_file(x);
            return native(x,[&]() -> Va { // FSCTL_PIPE_LISTEN
                const auto event = x.arg(1), block = x.arg(4);
                NamedPipes::Io io{NamedPipes::Io::listen,x.arg(0),0,0,block};
                x.m.check_write(block,16);
                if (event && !(io.signal = x.r.threads_.io_event(event))) return nt::invalid_handle;
                if (x.arg(2)) io.routine = x.r.threads_.native_apc(x.arg(2),x.arg(3),block);
                else io.port = x.arg(3) != 0;
                return *x.r.process_.pipe_io(x.c,io);
            });
        }},
        {K,"CancelSynchronousIo",cancel_synchronous},
        {T,"NtCancelIoFile",cancel_io}, {T,"NtCancelIoFileEx",cancel_io}, {T,"NtCancelSynchronousIoFile",cancel_io},
        {T,"NtLockVirtualMemory",lock_memory}, {T,"NtUnlockVirtualMemory",lock_memory},
        {T,"NtFlushVirtualMemory",flush_memory},
        {T,"RtlGetCurrentTransaction",get_transaction}, {T,"RtlSetCurrentTransaction",set_transaction},
        {T,"NtCreateTransaction",create_transaction}, {T,"NtCommitTransaction",no_transaction},
        {T,"NtRollbackTransaction",no_transaction},
        {T,"LdrAddRefDll",add_module_reference}, {T,"LdrGetDllHandleEx",module_by_name},
        {T,"LdrDisableThreadCalloutsForDll",quiet_threads}, {T,"LdrEnumerateLoadedModules",loaded_modules},
    };
    return entries;
}

} // namespace transmute::win64
