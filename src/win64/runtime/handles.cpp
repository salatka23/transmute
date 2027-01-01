// Handles across processes, from the Microsoft Learn pages of
// DuplicateHandle, CreateProcess, UpdateProcThreadAttribute, OpenThread and
// SuspendThread.
//
// Each table of handles can describe one of its handles to another process
// and make a new handle from such a description (handle_transfer.hpp). The
// state behind it is shared by its host descriptor, or lives in the arena
// (host/darwin/shared.hpp). A child gets the handles it inherits with their
// values; everything else goes to the station of the other process.
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/peer.hpp"

#include <algorithm>
#include <sys/stat.h>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using Entry = CoreOps::Entry;
using ChildPtr = std::shared_ptr<darwin::Child>;
using Kind = Transfer::Kind;
constexpr Dword close_source = 1, same_access = 2, all_access = 0x1fffff;

// What DuplicateHandle's access argument grants on a handle with `held`.
Dword granted(const Transfer& handle, Dword desired) {
    if (handle.kind == Kind::section) {
        Dword rights = 0;
        if (desired & 0x10000000) rights = handle.access;
        else {
            if (desired & 0x80000007) rights |= Read;
            if (desired & 0x40000002) rights |= Write;
            if (desired & 0x20000028) rights |= Execute;
        }
        if (rights & ~handle.access) throw FileError(5,"section access denied");
        return rights;
    }
    // The generic rights stand for whatever the object type makes of them.
    if (desired & 0x12000000) desired |= handle.access;
    if (handle.kind == Kind::file || handle.kind == Kind::named_pipe) {
        if (desired & 0x80000000) desired |= 0x120089;
        if (desired & 0x40000000) desired |= 0x120116;
        if (desired & 0x20000000) desired |= 0x1200a0;
        if (handle.kind == Kind::named_pipe) desired &= handle.access | 0xf0000000;
    } else if (desired & 0xe0000000) desired |= handle.access;
    desired &= 0x01ffffff;
    if (desired & ~handle.access) throw FileError(5,"handle access denied");
    return desired;
}

// The other process behind a handle that DuplicateHandle names; null for
// this one.
ChildPtr side(CoreOps::Context& x, ProcessApi& processes, Va handle) {
    if (handle == process_self) return nullptr;
    const auto process = processes.remote(handle);
    if (!process || process->thread) throw FileError(6,"not a process");
    if (!(process->access & 0x40)) throw FileError(5,"missing PROCESS_DUP_HANDLE");
    if (process->child && process->child->exit_code()) throw FileError(5,"process has ended");
    (void)x;
    return process->child;
}

} // namespace

Transfer Runtime::export_handle(Va token) {
    if (token == process_self) {
        Transfer out;
        out.kind = Kind::process;
        out.access = all_access;
        out.put(ProcessApi::current_id());
        return out;
    }
    // The token ranges are disjoint. Inheriting a file should not take the
    // thread and process table locks before reaching its own table.
    if (token >= 0x30000 && token < 0x40000) {
        if (auto out = threads_.export_handle(token & ~Va{3})) return std::move(*out);
    } else if (FileApi::owns_wait(token)) {
        if (auto out = file_api_.export_handle(token)) return std::move(*out);
    } else if (auto out = process_.export_handle(token)) return std::move(*out);
    throw FileError(6,"no such handle, or one that stays in its process");
}

Va Runtime::import_handle(Transfer& from, std::uint32_t access, std::uint32_t flags, Va exact) {
    switch (from.kind) {
    case Kind::sync: return threads_.import_handle(from,access,flags,exact);
    case Kind::thread:
        if (Transfer::Reader(from).next<Dword>() == ProcessApi::current_id())
            return threads_.import_handle(from,access,flags,exact);
        return process_.import_handle(from,access,flags,exact);
    case Kind::file:
    case Kind::section: return file_api_.import_handle(from,access,flags,exact);
    case Kind::stream: {
        struct stat info{};
        if (from.fds.size() && !fstat(from.fds[0],&info) && S_ISREG(info.st_mode))
            return file_api_.import_handle(from,access,flags,exact);
        return process_.import_handle(from,access,flags,exact);
    }
    default: return process_.import_handle(from,access,flags,exact);
    }
}

std::vector<darwin::Inherited> Runtime::inheritance(const std::vector<Va>* only, bool any) {
    if (only && any) { // whether they are inheritable or not
        std::vector<darwin::Inherited> result;
        result.reserve(only->size());
        if (only->size() <= 16) {
            for (const auto handle : *only)
                if (std::ranges::find(result,handle,&darwin::Inherited::token) == result.end())
                    try { result.push_back({handle,export_handle(handle)}); }
                    catch (const FileError&) {} catch (const ThreadFailure&) {}
        } else {
            std::vector<Va> seen;
            seen.reserve(only->size());
            for (const auto handle : *only) {
                const auto pos = std::lower_bound(seen.begin(),seen.end(),handle);
                if (pos != seen.end() && *pos == handle) continue;
                seen.insert(pos,handle);
                try { result.push_back({handle,export_handle(handle)}); }
                catch (const FileError&) {} catch (const ThreadFailure&) {}
            }
        }
        return result;
    }
    auto handles = threads_.inheritable();
    const auto proc_handles = process_.inheritable();
    const auto file_handles = file_api_.inheritable();
    handles.reserve(handles.size() + proc_handles.size() + file_handles.size());
    handles.insert(handles.end(),proc_handles.begin(),proc_handles.end());
    handles.insert(handles.end(),file_handles.begin(),file_handles.end());
    if (only) {
        // The child's standard handles have values of their own.
        const auto standard = [](Va handle) { return handle >= 0x100 && handle <= 0x102; };
        if (handles.size() > 16) std::ranges::sort(handles);
        const auto contains_inheritable = [&](Va handle) {
            return handles.size() > 16 ? std::ranges::binary_search(handles,handle)
                                       : std::ranges::find(handles,handle) != handles.end();
        };
        std::vector<Va> selected;
        selected.reserve(only->size());
        for (const auto handle : *only) {
            if (contains_inheritable(handle)) selected.push_back(handle);
            else if (!standard(handle)) throw FileError(87,"listed handle is not inheritable");
        }
        if (selected.size() > 1) {
            std::ranges::sort(selected);
            selected.erase(std::unique(selected.begin(),selected.end()),selected.end());
        }
        handles = std::move(selected);
    }
    std::vector<darwin::Inherited> result;
    result.reserve(handles.size());
    for (const auto handle : handles) {
        // One that cannot leave this process is missing in the child, as is
        // one that another thread closes now.
        try { result.push_back({handle,export_handle(handle)}); }
        catch (const FileError&) {} catch (const ThreadFailure&) {}
    }
    return result;
}

void Runtime::close_local(Va token) {
    const std::array<Va,1> args{token};
    Call call(memory_,args);
    if (FileApi::owns_wait(token)) file_api_.dispatch("CloseHandle",call);
    else if ((token >= 0x30000 && token < 0x40000) || token == thread_self) threads_.dispatch("CloseHandle",call);
    else process_.dispatch("CloseHandle",call);
}

namespace {
// A named pipe has a name, sizes and attributes like a file. Crashpad finds
// the pipe behind an inherited handle this way.
Va pipe_information(Context& x) { // GetFileInformationByHandleEx(file, class, buffer, size)
    if (!NamedPipes::owns(x.arg(0))) { x.declined = true; return 0; }
    try {
        const auto kind = x.arg32(1), size = x.arg32(3);
        if (kind == 2) {
            const auto block = CoreOps::scratch(x,16);
            const auto status = Dword(CoreOps::invoke(x,T,"NtQueryInformationFile",{x.arg(0),block.address,x.arg(2),size,9}));
            return status ? x.fail(Dword(CoreOps::invoke(x,T,"RtlNtStatusToDosError",{status})),0) : 1;
        }
        if (kind == 0) { // basic: no times, and nothing special
            if (size < 40) return x.fail(24,0);
            x.m.write(x.arg(2),std::array<Va,5>{0,0,0,0,0x80});
            return 1;
        }
        if (kind == 1) { // standard: one link, deleted with its last handle
            if (size < 24) return x.fail(24,0);
            x.m.write(x.arg(2),std::array<Va,3>{0x1000,0,Va(1) | Va(1) << 32});
            return 1;
        }
        return x.fail(87,0);
    } catch (const MemoryFault&) { return x.fail(998,0); }
}
}

std::span<const CoreOps::Entry> CoreOps::handles() {
    // The thread of another process behind a handle; empty for other handles.
    static constexpr auto outside = [](Context& x, Dword access) -> std::optional<ProcessApi::Remote> {
        const auto thread = x.r.process_.remote(x.arg(0));
        if (!thread || !thread->thread || !thread->child) return std::nullopt;
        if (!(thread->access & access)) throw FileError(5,"missing thread access");
        return thread;
    };
    // A thread service that has a counterpart in the other process.
    static constexpr auto on_thread = [](Context& x, Dword access, Va failure, auto body) -> Va {
        try {
            const auto thread = outside(x,access);
            if (!thread) { x.declined = true; return 0; }
            return body(*thread);
        } catch (const FileError& e) { return x.fail(e.code,failure); }
        catch (const MemoryFault&) { return x.fail(998,failure); }
    };
    static constexpr auto suspend_all = [](Context& x, bool resume) -> Va {
        return native(x,[&]() -> Va {
            const auto process = x.arg(0) == process_self ? nullptr : [&] {
                const auto remote = x.r.process_.remote(x.arg(0));
                if (!remote || remote->thread) throw Status{nt::invalid_handle};
                if (!(remote->access & 0x800)) throw Status{nt::denied};
                return remote->child;
            }();
            const auto operation = resume ? ThreadApi::Remote::Resume : ThreadApi::Remote::Suspend;
            if (!process) x.r.threads_.remote(0,operation);
            else if (process->started()) peer::thread(*process,0,operation);
            else if (resume) process->resume_primary();
            else process->hold_primary();
            return 0;
        });
    };

    static constexpr Entry entries[]{
        {K,"GetFileInformationByHandleEx",pipe_information},
        // (source process, source, target process, target*, access, inherit, options)
        {K,"DuplicateHandle",[](Context& x) -> Va {
            const auto src_proc = x.arg(0), dst_proc = x.arg(2);
            const auto options = x.arg32(6);
            const auto token = x.arg(1);
            const bool local_src = src_proc == process_self;
            const bool local_dst = dst_proc == process_self || !dst_proc;
            const bool here = local_src && dst_proc == process_self;
            const bool real = token && token != process_self && token != thread_self;
            const bool special_here = here && (options & 4 || (real && (options & 3) == 3 && x.arg(3)));
            if (local_src && local_dst && !special_here) { x.declined = true; return 0; }
            try {
                if (special_here) {
                    if (options & ~7u) return x.fail(87);
                    const auto flags = scratch(x,sizeof(Dword));
                    if (real && !invoke(x,K,"GetHandleInformation",{token,flags.address})) return 0;
                    const auto held = real ? x.m.read<Dword>(flags.address) : 0;
                    const auto wanted = options & 4 ? held : x.arg32(5) ? 1u : 0u;
                    // The new handle takes the place of the one it closes.
                    // A protected one stays, and the caller gets another.
                    if (real && (options & 3) == 3 && !(held & 2)) {
                        try { x.m.write<Va>(x.arg(3),token); }
                        catch (const MemoryFault&) { // the source closes even so
                            invoke(x,K,"CloseHandle",{token});
                            throw;
                        }
                        invoke(x,K,"SetHandleInformation",{token,1,wanted});
                        return 1;
                    }
                    if (!invoke(x,K,"DuplicateHandle",{process_self,token,process_self,x.arg(3),x.arg(4),wanted & 1,
                                                       Va(options & (held & 2 ? 2 : 3))})) return 0;
                    if (wanted & 2) invoke(x,K,"SetHandleInformation",{x.m.read<Va>(x.arg(3)),2,2});
                    return 1;
                }
                const auto from = side(x,x.r.process_,src_proc);
                const auto to = dst_proc ? side(x,x.r.process_,dst_proc) : nullptr;
                if (!from && !to) {
                    if (local_src && local_dst) { x.declined = true; return 0; }
                    return invoke(x,K,"DuplicateHandle",{process_self,token,dst_proc ? process_self : 0,x.arg(3),x.arg(4),
                                                         x.arg(5),x.arg(6)});
                }
                if (options & ~3u) return x.fail(87);
                if (!dst_proc && !(options & close_source)) return x.fail(6);
                if (dst_proc) x.m.check_write(x.arg(3),sizeof(Va));
                Transfer handle;
                if (from) handle = peer::take(*from,token,options & close_source);
                else if (token == thread_self) {
                    handle.kind = Kind::thread;
                    handle.access = all_access;
                    handle.put(ProcessApi::current_id());
                    handle.put(Dword(x.r.threads_.thread_id()));
                } else handle = x.r.export_handle(token);
                if (dst_proc) {
                    const auto access = options & same_access ? handle.access : granted(handle,x.arg32(4));
                    const Dword flags = x.arg32(5) ? 1 : 0;
                    x.m.write<Va>(x.arg(3),to ? peer::give(*to,handle,access,flags) : x.r.import_handle(handle,access,flags));
                }
                if (!from && options & close_source) invoke(x,K,"CloseHandle",{token});
                return 1;
            } catch (const FileError& e) { return x.fail(e.code); }
            catch (const ThreadFailure& e) { return x.fail(e.error); }
            catch (const MemoryFault&) { return x.fail(998); }
        }},
        {K,"OpenThread",[](Context& x) -> Va { // (access, inherit, thread)
            const auto id = x.arg32(2);
            if (x.r.threads_.has_live_thread(id)) { x.declined = true; return 0; }
            ChildPtr owner = id > 1 ? x.r.process_.process_by_id(id-1) : nullptr; // its first thread
            if (!owner) for (const auto& other : x.r.process_.other_processes()) {
                auto process = x.r.process_.process_by_id(other.id);
                if (!process || !process->started()) continue;
                if (std::ranges::any_of(peer::threads(*process),[&](const auto& thread) { return thread.id == id; })) {
                    owner = std::move(process);
                    break;
                }
            }
            if (!owner || owner->id() == ProcessApi::current_id()) return x.fail(87);
            const auto requested = x.arg32(0);
            Dword access = requested & all_access;
            if (requested & 0x12000000) access = all_access;
            if (requested & 0x80000000) access |= 0x20048;
            if (requested & 0x40000000) access |= 0x203b2;
            if (requested & 0x20000000) access |= 0x120000;
            if (access & 0x40) access |= 0x800;
            if (access & 0x20) access |= 0x400;
            return x.r.process_.open_thread(owner,id,access,x.arg32(1) ? 1 : 0);
        }},
        {K,"SuspendThread",[](Context& x) { return on_thread(x,2,0xffffffff,[&](const ProcessApi::Remote& thread) -> Va {
            if (const auto count = thread.child->hold_primary()) return *count;
            return peer::thread(*thread.child,thread.tid,ThreadApi::Remote::Suspend);
        }); }},
        {K,"ResumeThread",[](Context& x) { return on_thread(x,2,0xffffffff,[&](const ProcessApi::Remote& thread) -> Va {
            if (!thread.child->started() || thread.child->exit_code(true)) { x.declined = true; return 0; }
            return peer::thread(*thread.child,thread.tid,ThreadApi::Remote::Resume);
        }); }},
        {K,"TerminateThread",[](Context& x) { return on_thread(x,1,0,[&](const ProcessApi::Remote& thread) -> Va {
            peer::thread(*thread.child,thread.tid,ThreadApi::Remote::Terminate,x.arg32(1));
            return 1;
        }); }},
        {K,"GetExitCodeThread",[](Context& x) { return on_thread(x,0x840,0,[&](const ProcessApi::Remote& thread) -> Va {
            if (thread.tid == thread.child->id()+1) { x.declined = true; return 0; }
            const auto ended = thread.child->exit_code();
            x.m.write<Dword>(x.arg(1),ended ? *ended : peer::thread(*thread.child,thread.tid,ThreadApi::Remote::Status));
            return 1;
        }); }},
        {T,"NtSuspendProcess",[](Context& x) { return suspend_all(x,false); }},
        {T,"NtResumeProcess",[](Context& x) { return suspend_all(x,true); }},
    };
    return entries;
}

} // namespace transmute::win64
