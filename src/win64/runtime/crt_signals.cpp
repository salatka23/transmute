#include "win64/runtime/crt_signals.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <utility>

namespace transmute::win64::crt {
namespace {

// These are guest CRT constants. The Darwin signal table is never used.
constexpr unsigned interrupt=2, illegal=4, abort_compat=6, floating=8, access=11,
                   terminate=15, control_break=21, abnormal=22;
constexpr Va ignore=1, invalid=~Va{0};
constexpr unsigned explicit_generation=0x8c;

struct Fault {
    unsigned code,signal,subcode;
};
constexpr Fault faults[]{
    {0xc0000005,access,0}, {0xc000001d,illegal,0}, {0xc0000096,illegal,0},
    {0xc000008d,floating,0x82}, {0xc000008e,floating,0x83}, {0xc000008f,floating,0x86},
    {0xc0000090,floating,0x81}, {0xc0000091,floating,0x84}, {0xc0000092,floating,0x8a},
    {0xc0000093,floating,0x85}
};

bool per_thread(unsigned sig) {
    return sig==illegal || sig==floating || sig==access;
}

[[noreturn]] void stop(GuestThread& t) {
    if (t.stop) t.stop->store(true,std::memory_order_relaxed);
    throw Aborted{};
}

} // namespace

bool Signals::supports(std::string_view name) {
    return name=="signal" || name=="raise" || name=="abort" || name=="_XcptFilter" ||
           name=="_seh_filter_exe" || name=="__pxcptinfoptrs" || name=="__fpecode" ||
           name=="terminate" || name=="set_terminate" || name=="_get_terminate" ||
           name=="_purecall" || name=="_get_purecall_handler" || name=="_set_purecall_handler" ||
           name=="_SetWinRTOutOfMemoryExceptionCallback";
}

Va Signals::info(Va teb) {
    std::lock_guard lock(mutex_);
    auto& p=locals_[teb].info;
    if (!p) {
        p=vm_.allocate(16,true);
        if (!p) throw std::runtime_error("CRT signal state allocation failed");
    }
    return p;
}

void Signals::thread_exit(Va teb) {
    std::lock_guard lock(mutex_);
    if (auto local=locals_.extract(teb); local && local.mapped().info)
        vm_.release(local.mapped().info);
}

Va Signals::dispatch(std::string_view name,Call& c,GuestThread& t,Streams& streams) {
    const auto teb=t.cpu.gs_base;
    if (name=="_set_purecall_handler" || name=="_get_purecall_handler" ||
        name=="set_terminate" || name=="_get_terminate") {
        std::lock_guard lock(mutex_);
        if (name=="_set_purecall_handler") return std::exchange(purecall_,c.arg(0));
        if (name=="_get_purecall_handler") return purecall_;
        auto& current=locals_[teb].terminate;
        return name=="set_terminate" ? std::exchange(current,c.arg(0)) : current;
    }
    // It supplies the exception for a failed allocation of a C++/CX exception.
    if (name=="_SetWinRTOutOfMemoryExceptionCallback") return 0;
    if (name=="terminate" || name=="_purecall") {
        Va action;
        {
            std::lock_guard lock(mutex_);
            auto& current=locals_[teb];
            // A pure virtual call has one process-wide hook. terminate()
            // has a different hook for every guest thread. Returning from
            // either hook still terminates this process.
            action=current.terminating ? 0 : name=="terminate" ? current.terminate : purecall_;
            current.terminating=true;
        }
        if (action) c.callback(action,{});
        if (t.exited) return 0;
        name="abort";
    }
    if (name=="__pxcptinfoptrs") return info(teb);
    if (name=="__fpecode") return info(teb)+8;
    const bool filter=name=="_XcptFilter" || name=="_seh_filter_exe";
    const bool aborting=name=="abort";
    unsigned sig=aborting ? abnormal : static_cast<unsigned>(c.arg(0));
    unsigned subcode=explicit_generation;
    if (filter) {
        const auto code=sig;
        sig=0;
        for (auto fault : faults) if (fault.code==code) {
            sig=fault.signal;
            subcode=fault.subcode;
            break;
        }
        if (!sig) return 0; // EXCEPTION_CONTINUE_SEARCH
    }
    if (sig==abort_compat) sig=abnormal;
    const bool local=per_thread(sig);
    const bool install=name=="signal";
    if ((!local && sig!=abnormal && sig!=terminate && sig!=interrupt && sig!=control_break) ||
        (install && c.arg(1)==invalid)) {
        c.memory.write<unsigned>(streams.dispatch("_errno",c,teb).value(),22);
        return install ? invalid : 1;
    }
    Va action;
    {
        std::lock_guard lock(mutex_);
        auto& current=(local ? locals_[teb].actions : process_)[sig];
        if (install) return std::exchange(current,c.arg(1));
        action=current;
        // A handler may reinstall itself, raise another signal or create a
        // new thread. Reset under the lock and run it outside the lock.
        if (action!=ignore && sig!=floating) current=0;
    }
    if (!action) {
        if (filter) return 0;
        stop(t);
    }
    if (action!=ignore) {
        if (local) {
            const auto cell=info(teb);
            const auto saved=c.memory.read<std::array<Va,2>>(cell);
            c.memory.write<Va>(cell,filter ? c.arg(1) : 0);
            if (sig==floating) c.memory.write(cell+8,subcode);
            try {
                if (sig==floating) c.callback(action,std::array<Va,2>{sig,subcode});
                else c.callback(action,std::array<Va,1>{sig});
            } catch (...) {
                c.memory.write(cell,saved);
                throw;
            }
            c.memory.write(cell,saved);
        } else c.callback(action,std::array<Va,1>{sig});
    }
    if (aborting && !t.exited) stop(t);
    return filter ? static_cast<Va>(UINT32_MAX) : 0; // EXCEPTION_CONTINUE_EXECUTION
}

} // namespace transmute::win64::crt
