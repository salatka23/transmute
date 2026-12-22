#include "win64/runtime/runtime.hpp"
#include "win64/abi/jump.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace transmute::win64 {

std::optional<SehModule> Runtime::module_for(Va pc, GuestThread* thread) {
    // System-library stubs are leaf functions without unwind data.
    if (pc >= service_base && pc < return_pc) return SehModule{};
    {
        std::shared_lock lock(addresses_mutex_);
        const auto after = images_.upper_bound(pc);
        if (after != images_.begin())
            if (const auto& image = std::prev(after)->second; pc - image.base < image.size) return image;
    }
    if (auto synthetic = cxx_image_module(pc)) return synthetic;
    if (auto table = function_tables_.lookup(pc)) return table;
    // A callback registration answers with one RUNTIME_FUNCTION whose RVAs
    // are relative to the registered base. No lock is held across the call.
    const auto callback = function_tables_.callback_for(pc);
    if (!callback || !thread) return std::nullopt;
    const auto entry = thread->call(callback->function,std::array<Va,2>{pc,callback->context});
    if (!entry || (entry & 3)) return std::nullopt;
    const auto size = static_cast<std::uint32_t>(std::min<Va>((Va{1} << 47) - callback->base,UINT32_MAX));
    return SehModule{callback->base,size,{0,12},entry};
}

// For TRANSMUTE_LOG_EXCEPTIONS: every raised exception with its place, and the
// words on the stack that point into images, most of which are return
// addresses of the callers.
void Runtime::log_exception(GuestThread& t, const SehException& record) {
    const auto place = [&](Va address) -> std::string {
        std::shared_lock lock(addresses_mutex_);
        const auto after = images_.upper_bound(address);
        if (after == images_.begin()) return {};
        const auto& image = std::prev(after)->second;
        if (address - image.base >= image.size) return {};
        char text[64];
        std::snprintf(text,sizeof text,"%llx+%llx",static_cast<unsigned long long>(image.base),
                      static_cast<unsigned long long>(address - image.base));
        return text;
    };
    std::string line;
    for (unsigned i = 0, found = 0; i < 400 && found < 24; ++i) {
        const auto at = t.cpu.gpr[Rsp] + 8 * i;
        if (!(memory_.rights(at) & Read)) break;
        if (const auto text = place(memory_.read<Va>(at)); !text.empty()) { line += ' ' + text; ++found; }
    }
    const bool access = record.code == 0xc0000005u && record.arguments.size() >= 2;
    std::fprintf(stderr,"exception %08x at %llx (%s) thread %u depth %u%s%llx\n  stack:%s\n",record.code,
        static_cast<unsigned long long>(record.address),place(record.address).c_str(),
        memory_.read<unsigned>(t.cpu.gs_base + 0x48),t.exception_depth,
        access ? (record.arguments[0] == 1 ? " writing " : record.arguments[0] ? " executing " : " reading ") : " info ",
        static_cast<unsigned long long>(access ? record.arguments[1] : record.arguments.empty() ? 0 : record.arguments[0]),
        line.c_str());
}

bool Runtime::raise(GuestThread& t, const SehException& record) {
    if (t.exception_depth >= t.exception_limit) throw std::runtime_error("nested exception limit");
    const auto origin = t.cpu;
    struct Restore {
        GuestThread& thread;
        const Cpu* origin;
        ~Restore() {
            --thread.exception_depth;
            thread.exception_origin = origin;
        }
    } restore{t,std::exchange(t.exception_origin,&origin)};
    if (options_.trace) std::fprintf(stderr,"  raise %08x at 0x%llx teb 0x%llx depth %u rsp 0x%llx\n",record.code,
        static_cast<unsigned long long>(record.address),static_cast<unsigned long long>(t.cpu.gs_base),
        t.exception_depth,static_cast<unsigned long long>(t.cpu.gpr[Rsp]));
    if (options_.trace && record.code == 0xc0000005u && record.arguments.size() >= 2)
        std::fprintf(stderr,"    access %llu to 0x%llx\n",static_cast<unsigned long long>(record.arguments[0]),
                     static_cast<unsigned long long>(record.arguments[1]));
    static const bool logged = std::getenv("TRANSMUTE_LOG_EXCEPTIONS") != nullptr;
    if (logged) log_exception(t,record);
    const auto scratch = t.exception_page();
    const auto pointers = scratch + 0x570;
    auto prepare = [&] {
        write_context(memory_,scratch,t.cpu);
        write_exception_record(memory_,scratch+0x4d0,record);
        memory_.write(pointers,std::array<Va,2>{scratch+0x4d0,scratch});
    };
    std::vector<std::pair<Va,Va>> handlers;
    {
        std::lock_guard lock(exception_mutex_);
        ++stats_.exceptions;
        handlers = vectored_;
    }
    auto invoke = [&](Va handler) {
        const auto result = static_cast<std::int32_t>(t.call(handler,std::array<Va,1>{pointers}));
        // A handler that ends the process (FPC's Halt(217)) never returns
        // a disposition; the thread just stops where it is.
        if (t.exited) return true;
        if (result == -1 && !(record.flags & 1)) {
            read_context(memory_,scratch,t.cpu);
            return true;
        }
        return false;
    };
    if (!handlers.empty()) {
        prepare();
        for (const auto& [_,handler] : handlers) if (invoke(handler)) return true;
    }
    auto annotate = [&](const std::runtime_error& error) {
        // Name the faulting guest thread; several may be dispatching.
        char suffix[64];
        std::snprintf(suffix,sizeof suffix," [teb 0x%llx code 0x%x]",
                      static_cast<unsigned long long>(t.cpu.gs_base),record.code);
        return std::runtime_error(error.what() + std::string(suffix));
    };
    bool handled;
    try {
        handled = dispatch_seh(t.cpu,memory_,record,seh_callbacks(t),scratch,page_size);
    } catch (const GuestTransfer&) {
        throw;
    } catch (const std::runtime_error& error) {
        if (!std::string_view(error.what()).starts_with("AMD64 SEH")) throw;
        throw annotate(error);
    }
    if (handled) {
        if (t.bridge && t.cpu.gpr[Rsp]>t.bridge->sp) throw GuestTransfer(t.cpu);
        return true;
    }
    // A VEH or language handler may have replaced the top-level filter.
    // Read it at the point of last-chance delivery, outside the callbacks.
    Va last;
    {
        std::lock_guard lock(exception_mutex_);
        last = top_filter_;
    }
    if (last) {
        if (options_.trace) std::fprintf(stderr,"  unhandled: top-level filter 0x%llx\n",
                                         static_cast<unsigned long long>(last));
        prepare();
        return invoke(last);
    }
    return false;
}

SehCallbacks Runtime::seh_callbacks(GuestThread& t) {
    return {
        [this,&t](Va pc) { return module_for(pc,&t); },
        [this](Va va) {
            std::shared_lock lock(addresses_mutex_);
            auto service = services_.find(va);
            return service != services_.end() && !service->second.unavailable &&
                   service->second.name.starts_with("__C_specific_handler");
        },
        [this,&t](Va va, std::span<const Va> args) {
            const auto result = t.call(va,args);
            // ExitProcess inside a language handler or __finally: stop the
            // dispatch rather than read a disposition that was never
            // returned. The run loop sees the exited thread and ends it.
            if (t.exited) throw GuestTransfer(t.cpu);
            if (options_.trace) {
                // Language handlers get (record, frame, context, dispatcher);
                // DISPATCHER_CONTEXT.ControlPc is the frame's PC.
                const auto pc = args.size() == 4 ? memory_.read<Va>(args[3]) : 0;
                std::fprintf(stderr,"    handler 0x%llx frame 0x%llx pc 0x%llx -> 0x%llx\n",
                             static_cast<unsigned long long>(va),
                             static_cast<unsigned long long>(args.size() > 1 ? args[1] : 0),
                             static_cast<unsigned long long>(pc),static_cast<unsigned long long>(result));
            }
            return result;
        },
        [&t](Cpu& frame) { return t.unwind_bridge(frame); },
        [this](Va va) {
            std::shared_lock lock(addresses_mutex_);
            const auto service = services_.find(va);
            return service != services_.end() && service->second.name == "__C_specific_handler_noexcept";
        },
        [this,&t] {
            Call c(memory_,{});
            signals_.dispatch("terminate",c,t,streams_);
            if (t.exited) throw GuestTransfer(t.cpu);
        },
        [&t](const Cpu& frame) { return t.guarded_bridge(frame); }
    };
}

// RtlUnwindEx enters from an ordinary guest frame or a nested language
// handler. In the latter case the host callback bridge is absent from the
// guest unwind tables, so resume the walk at the interrupted guest context.
[[noreturn]] void Runtime::transfer_context(std::string_view name, Call& c, GuestThread& t) {
    if (t.exception_depth >= t.exception_limit) throw std::runtime_error("nested unwind limit");
    struct Restore {
        unsigned& depth;
        ~Restore() { --depth; }
    } restore{t.exception_depth};
    if (options_.trace) std::fprintf(stderr,"  %s teb 0x%llx depth %u frame 0x%llx target 0x%llx\n",
        std::string(name).c_str(),static_cast<unsigned long long>(t.cpu.gs_base),t.exception_depth,
        static_cast<unsigned long long>(c.arg(0)),static_cast<unsigned long long>(c.arg(1)));
    const auto scratch = t.exception_page();
    Cpu next = t.cpu;
    next.rip = memory_.read<Va>(next.gpr[Rsp]);
    next.gpr[Rsp] += 8;
    constexpr unsigned long_jump=0x80000026;
    if (name=="longjmp") {
        const auto address=c.arg(0);
        const auto saved=memory_.read<JumpBuffer>(address);
        saved.validate(next,memory_);
        const auto value=static_cast<unsigned>(c.arg(1));
        const auto result=value ? value : 1u;
        // A null frame selects the non-unwinding form. Otherwise invoke
        // language termination handlers before installing nonvolatile state.
        if (saved.frame) {
            const SehException record{long_jump,0,next.rip,{address}};
            unwind_seh(next,memory_,record,seh_callbacks(t),scratch,saved.frame,saved.rip,result);
        }
        saved.restore(next);
        next.gpr[Rax]=result;
        throw GuestTransfer(next);
    }
    const bool restoring = name == "RtlRestoreContext";
    const auto record_address = c.arg(restoring ? 1 : 2);
    const auto context = restoring ? c.arg(0) : name == "RtlUnwindEx" ? c.arg(4) : scratch;
    auto record = record_address ? read_exception_record(memory_,record_address)
                                 : SehException{0xc0000027u,0,next.rip,{}};
    if (restoring) {
        read_context(memory_,context,next,true);
        install_xstate(memory_,context,next);
    } else {
        const auto frame = c.arg(0), target = c.arg(1), result = c.arg(3);
        if (t.exception_origin && (!frame || frame >= t.exception_origin->gpr[Rsp]))
            next = *t.exception_origin;
        const auto history = name == "RtlUnwindEx" ? c.arg(5) : 0;
        if (!frame) record.flags |= 4; // EXCEPTION_EXIT_UNWIND
        try {
            unwind_seh(next,memory_,record,seh_callbacks(t),scratch,frame,target,result,record_address,history);
        } catch (const GuestTransfer&) {
            throw;
        } catch (const std::runtime_error& error) {
            if (!std::string_view(error.what()).starts_with("AMD64 SEH")) throw;
            char suffix[64];
            std::snprintf(suffix,sizeof suffix," [unwind teb 0x%llx code 0x%x]",
                          static_cast<unsigned long long>(t.cpu.gs_base),record.code);
            throw std::runtime_error(error.what() + std::string(suffix));
        }
        write_context(memory_,context,next);
    }
    if (record.code == 0x80000029u) { // STATUS_UNWIND_CONSOLIDATE
        if (record.arguments.empty() || !(memory_.rights(record.arguments[0]) & Execute))
            throw std::runtime_error("invalid unwind consolidation callback");
        // Preserve the throw object's storage below the target stack while
        // asking the guest language runtime for its continuation address.
        // For an exception thrown there the frames in between are gone:
        // the callback was called from the target frame, at its target.
        const Cpu consolidated = next;
        next.rip = t.call(record.arguments[0],std::array<Va,1>{record_address},true,&consolidated);
        memory_.write(context+0xf8,next.rip);
    } else if (record.code==long_jump) {
        if (record.arguments.empty()) throw std::runtime_error("missing AMD64 jump buffer");
        const auto saved=memory_.read<JumpBuffer>(record.arguments[0]);
        // LuaJIT unwinds its C frames with a STATUS_LONGJUMP record whose
        // parameter is a CONTEXT, not a jump buffer, so that C++ frames run
        // their destructors; the virtually unwound registers are what it
        // expects at the target. Only RtlRestoreContext insists.
        bool usable=true;
        if (!restoring) {
            try { saved.validate(next,memory_); }
            catch (const std::runtime_error&) { usable=false; }
        } else saved.validate(next,memory_);
        if (usable) {
            saved.restore(next);
            write_context(memory_,context,next);
        }
    }
    if (!(memory_.rights(next.rip) & Execute) || (next.gpr[Rsp] & 7) ||
        next.gpr[Rsp] < memory_.read<Va>(t.cpu.gs_base+16) ||
        next.gpr[Rsp] >= memory_.read<Va>(t.cpu.gs_base+8))
        throw std::runtime_error("invalid guest continuation");
    throw GuestTransfer(next);
}

std::optional<Va> Runtime::exception_api(std::string_view name, Call& c, GuestThread& t) {
    if (name=="_setjmp" || name=="_setjmpex" || name=="__intrinsic_setjmp") {
        memory_.write(c.arg(0),JumpBuffer::capture(t.cpu,memory_,c.arg(1)));
        return 0;
    }
    if (FunctionTables::supports(name)) return function_tables_.dispatch(name,c);
    if (name == "AddVectoredExceptionHandler" || name == "RtlAddVectoredExceptionHandler") {
        std::lock_guard lock(exception_mutex_);
        if (!c.arg(1)) return 0;
        const auto token = next_handler_++;
        vectored_.emplace(c.arg(0) ? vectored_.begin() : vectored_.end(),token,c.arg(1));
        return token;
    }
    if (name == "RemoveVectoredExceptionHandler" || name == "RtlRemoveVectoredExceptionHandler") {
        std::lock_guard lock(exception_mutex_);
        auto token = c.arg(0);
        return std::erase_if(vectored_,[token](auto entry) { return entry.first == token; });
    }
    if (name == "UnhandledExceptionFilter") {
        Va filter;
        {
            std::lock_guard lock(exception_mutex_);
            filter=top_filter_;
        }
        // The guest has no debugger and error dialogs are suppressed.
        // EXCEPTION_CONTINUE_SEARCH falls through to the default handler.
        if (filter && c.arg(0)) {
            const auto disposition=static_cast<std::int32_t>(c.callback(filter,std::array<Va,1>{c.arg(0)}));
            if (disposition==-1) return UINT32_MAX;
        }
        return 1;
    }
    if (name == "SetUnhandledExceptionFilter") {
        std::lock_guard lock(exception_mutex_);
        return std::exchange(top_filter_,c.arg(0));
    }
    if (name == "RtlCaptureContext") {
        Cpu context = t.cpu;
        context.rip = memory_.read<Va>(context.gpr[Rsp]);
        context.gpr[Rsp] += 8;
        write_context(memory_,c.arg(0),context);
        return 0;
    }
    if (name == "RtlLookupFunctionEntry") {
        auto module = module_for(c.arg(0),&t);
        if (!module) return 0;
        auto found = lookup_runtime_function(memory_,*module,c.arg(0));
        if (found && c.arg(1)) memory_.write(c.arg(1),module->base);
        return found;
    }
    if (name == "RtlLookupFunctionTable") {
        // (pc, image base*, table length*): the RUNTIME_FUNCTION array
        // that covers pc and its size in bytes.
        const auto module = module_for(c.arg(0),&t);
        if (!module || !module->exceptions.size) {
            // No table covers pc: the image base is cleared.
            if (c.arg(1)) memory_.write<Va>(c.arg(1),0);
            return 0;
        }
        const auto table = module->dynamic_table ? module->dynamic_table : module->base + module->exceptions.rva;
        if (c.arg(1)) memory_.write<Va>(c.arg(1),module->base);
        if (c.arg(2)) memory_.write<std::uint32_t>(c.arg(2),module->exceptions.size);
        return table;
    }
    if (name == "RtlVirtualUnwind") {
        // RtlVirtualUnwind trusts its ImageBase and FunctionEntry arguments:
        // generated code and its unwind data need not lie in a loaded image
        // or inside the range a dynamic function table was registered for.
        auto module = module_for(c.arg(2),&t);
        if (!module || module->base != c.arg(1)) module = SehModule{c.arg(1),UINT32_MAX,{},0};
        else if (module->dynamic_table) module->size = UINT32_MAX;
        // The record is updated in place; its ContextFlags are not consulted
        // or changed.
        Cpu context = t.cpu;
        read_context(memory_,c.arg(4),context,true);
        context.rip = c.arg(2);
        auto frame = virtual_unwind(memory_,*module,context,c.arg(3));
        const auto flags = memory_.read<std::uint32_t>(c.arg(4) + 0x30);
        write_context(memory_,c.arg(4),frame.caller);
        memory_.write<std::uint32_t>(c.arg(4) + 0x30,flags);
        // HandlerData is written only for a frame with a language handler.
        if (c.arg(5) && frame.handler) memory_.write(c.arg(5),frame.handler_data);
        if (c.arg(6)) memory_.write(c.arg(6),frame.establisher);
        // KNONVOLATILE_CONTEXT_POINTERS: only registers this frame restored
        // are updated; the caller's other entries are left as they were.
        if (c.arg(7))
            for (unsigned i = 0; i < 16; ++i) {
                if (frame.saved_xmm[i]) memory_.write(c.arg(7) + i * 8,frame.saved_xmm[i]);
                if (frame.saved_gpr[i]) memory_.write(c.arg(7) + 128 + i * 8,frame.saved_gpr[i]);
            }
        return (c.arg(0) & frame.flags) ? frame.handler : 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
