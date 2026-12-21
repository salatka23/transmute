#include "win64/runtime/runtime.hpp"
#include "win64/abi/jump.hpp"

#include <algorithm>
#include <utility>

namespace transmute::win64 {

std::optional<SehModule> Runtime::module_for(Va pc) {
    {
        std::lock_guard lock(modules_mutex_);
        const auto after = modules_.upper_bound(pc);
        if (after != modules_.begin()) {
            const auto& module = std::prev(after)->second;
            if (module.image && pc - module.base < module.image->size())
                return SehModule{module.base,module.image->size(),module.image->exception_directory()};
        }
    }
    if (auto synthetic = cxx_image_module(pc)) return synthetic;
    return function_tables_.lookup(pc);
}

bool Runtime::raise(GuestThread& t, const SehException& record) {
    if (t.exception_depth >= 12) throw std::runtime_error("nested exception limit");
    const auto origin = t.cpu;
    struct Restore {
        GuestThread& thread;
        const Cpu* origin;
        ~Restore() {
            --thread.exception_depth;
            thread.exception_origin = origin;
        }
    } restore{t,std::exchange(t.exception_origin,&origin)};
    const auto scratch = t.cpu.gs_base + 0x4000 + page_size * t.exception_depth++;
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
    if (dispatch_seh(t.cpu,memory_,record,seh_callbacks(t),scratch,page_size)) {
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
        prepare();
        return invoke(last);
    }
    return false;
}

SehCallbacks Runtime::seh_callbacks(GuestThread& t) {
    return {
        [this](Va pc) { return module_for(pc); },
        [this](Va va) {
            std::lock_guard lock(modules_mutex_);
            auto service = services_.find(va);
            return service != services_.end() && !service->second.unavailable &&
                   service->second.name == "__C_specific_handler";
        },
        [&t](Va va, std::span<const Va> args) { return t.call(va,args); },
        [&t](Cpu& frame) { return t.unwind_bridge(frame); }
    };
}

// RtlUnwindEx enters from an ordinary guest frame or a nested language
// handler. In the latter case the host callback bridge is absent from the
// guest unwind tables, so resume the walk at the interrupted guest context.
[[noreturn]] void Runtime::transfer_context(std::string_view name, Call& c, GuestThread& t) {
    if (t.exception_depth >= 12) throw std::runtime_error("nested unwind limit");
    struct Restore {
        unsigned& depth;
        ~Restore() { --depth; }
    } restore{t.exception_depth};
    const auto scratch = t.cpu.gs_base + 0x4000 + page_size * t.exception_depth++;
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
        read_context(memory_,context,next);
    } else {
        const auto frame = c.arg(0), target = c.arg(1), result = c.arg(3);
        if (t.exception_origin && (!frame || frame >= t.exception_origin->gpr[Rsp]))
            next = *t.exception_origin;
        const auto history = name == "RtlUnwindEx" ? c.arg(5) : 0;
        if (!frame) record.flags |= 4; // EXCEPTION_EXIT_UNWIND
        unwind_seh(next,memory_,record,seh_callbacks(t),scratch,frame,target,result,record_address,history);
        write_context(memory_,context,next);
    }
    if (record.code == 0x80000029u) { // STATUS_UNWIND_CONSOLIDATE
        if (record.arguments.empty() || !(memory_.rights(record.arguments[0]) & Execute))
            throw std::runtime_error("invalid unwind consolidation callback");
        // Preserve the throw object's storage below the target stack while
        // asking the guest language runtime for its continuation address.
        next.rip = t.call(record.arguments[0],std::array<Va,1>{record_address});
        memory_.write(context+0xf8,next.rip);
    } else if (record.code==long_jump) {
        if (record.arguments.empty()) throw std::runtime_error("missing AMD64 jump buffer");
        const auto saved=memory_.read<JumpBuffer>(record.arguments[0]);
        saved.validate(next,memory_);
        saved.restore(next);
        write_context(memory_,context,next);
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
        auto module = module_for(c.arg(0));
        if (!module) return 0;
        auto found = lookup_runtime_function(memory_,*module,c.arg(0));
        if (found && c.arg(1)) memory_.write(c.arg(1),module->base);
        return found;
    }
    if (name == "RtlVirtualUnwind") {
        const auto module = module_for(c.arg(2));
        if (!module || module->base != c.arg(1)) return 0;
        Cpu context = t.cpu;
        read_context(memory_,c.arg(4),context);
        context.rip = c.arg(2);
        auto frame = virtual_unwind(memory_,*module,context,c.arg(3));
        write_context(memory_,c.arg(4),frame.caller);
        if (c.arg(5)) memory_.write(c.arg(5),frame.handler_data);
        if (c.arg(6)) memory_.write(c.arg(6),frame.establisher);
        if (c.arg(7)) {
            memory_.write(c.arg(7),frame.saved_xmm);
            memory_.write(c.arg(7)+128,frame.saved_gpr);
        }
        return (c.arg(0) & frame.flags) ? frame.handler : 0;
    }
    return std::nullopt;
}

} // namespace transmute::win64
