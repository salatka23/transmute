#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <utility>

namespace transmute::win64 {

std::optional<SehModule> Runtime::module_for(Va pc) {
    std::lock_guard lock(modules_mutex_);
    auto after = modules_.upper_bound(pc);
    if (after == modules_.begin()) return std::nullopt;
    const auto& module = std::prev(after)->second;
    if (!module.image || pc - module.base >= module.image->size()) return std::nullopt;
    return SehModule{module.base,module.image->size(),module.image->exception_directory()};
}

bool Runtime::raise(GuestThread& t, const SehException& record) {
    if (t.exception_depth >= 12) throw std::runtime_error("nested exception limit");
    struct Restore {
        unsigned& depth;
        ~Restore() { --depth; }
    } restore{t.exception_depth};
    const auto scratch = t.cpu.gs_base + 0x4000 + page_size * t.exception_depth++;
    const auto pointers = scratch + 0x570;
    auto prepare = [&] {
        write_context(memory_,scratch,t.cpu);
        write_exception_record(memory_,scratch+0x4d0,record);
        memory_.write(pointers,std::array<Va,2>{scratch+0x4d0,scratch});
    };
    std::vector<std::pair<Va,Va>> handlers;
    Va last;
    {
        std::lock_guard lock(exception_mutex_);
        ++stats_.exceptions;
        handlers = vectored_;
        last = top_filter_;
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
    const SehCallbacks callbacks{
        [this](Va pc) { return module_for(pc); },
        [this](Va va) {
            std::lock_guard lock(modules_mutex_);
            auto service = services_.find(va);
            return service != services_.end() && service->second.name == "__C_specific_handler";
        },
        [&t](Va va, std::span<const Va> args) { return t.call(va,args); }
    };
    if (dispatch_seh(t.cpu,memory_,record,callbacks,scratch,page_size)) return true;
    if (last) {
        prepare();
        return invoke(last);
    }
    return false;
}

std::optional<Va> Runtime::exception_api(std::string_view name, Call& c, GuestThread& t) {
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
