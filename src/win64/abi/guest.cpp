#include "win64/abi/guest.hpp"

#include "win64/x64/x64.hpp"

#include <algorithm>
#include <cstring>

namespace transmute::win64 {
namespace {
constexpr Va trap_flag = 1u << 8;
}

Va GuestThread::argument(unsigned index) const {
    if (index < argument_registers.size()) return cpu.gpr[argument_registers[index]];
    return memory.read<Va>(cpu.gpr[Rsp] + 8ull * (index + 1));
}

void GuestThread::complete(Va result) {
    cpu.rip = memory.read<Va>(cpu.gpr[Rsp]);
    cpu.gpr[Rsp] += 8;
    cpu.gpr[Rax] = result;
}

Va GuestThread::exception_page() {
    constexpr unsigned beside_teb = 12;
    const auto depth = exception_depth++;
    if (depth < beside_teb) return cpu.gs_base + 0x4000 + page_size * depth;
    const auto page = cpu.gs_base + 0x20000 + page_size * (depth - beside_teb);
    if (!(memory.rights(page) & Write)) memory.map(page, page_size, Read | Write);
    return page;
}

bool GuestThread::unwind_bridge(Cpu& cursor) const {
    if (cursor.rip!=return_pc) return false;
    for (auto frame=bridge;frame;frame=frame->previous) {
        if (cursor.gpr[Rsp]!=frame->sp+8) continue;
        auto next=frame->caller;
        if (next.rip>=service_base && next.rip<return_pc) {
            next.rip=memory.read<Va>(next.gpr[Rsp]);
            next.gpr[Rsp]+=8;
        }
        if (!next.rip || next.gpr[Rsp]<=cursor.gpr[Rsp]) return false;
        cursor=next;
        return true;
    }
    return false;
}

bool GuestThread::guarded_bridge(const Cpu& cursor) const {
    if (cursor.rip!=return_pc) return false;
    for (auto frame=bridge;frame;frame=frame->previous)
        if (cursor.gpr[Rsp]==frame->sp+8) return frame->guarded;
    return false;
}

bool GuestThread::abandoned_bridge() const {
    if (!bridge || cpu.gpr[Rsp] <= bridge->sp + 8) return false;
    // Compare only addresses on the current thread stack (TEB StackBase,
    // DeallocationStack): a fiber switch moves RSP to an unrelated stack.
    const auto base = memory.read<Va>(cpu.gs_base + 8);
    auto low = memory.read<Va>(cpu.gs_base + 0x1478);
    if (!low) low = memory.read<Va>(cpu.gs_base + 0x10);
    return bridge->sp >= low && bridge->sp < base && cpu.gpr[Rsp] <= base;
}

Va GuestThread::call(Va address, std::span<const Va> arguments, bool nested, const Cpu* unwind_caller) {
    return invoke(address,arguments,nested,unwind_caller,nullptr);
}

Va GuestThread::call_guarded(Va address, std::span<const Va> arguments) {
    return invoke(address,arguments,true,nullptr,nullptr,true);
}

Va GuestThread::call_fp(Va address, std::span<const Va> arguments, const CallbackFp& layout) {
    const auto valid=[](unsigned bytes) { return !bytes || bytes==4 || bytes==8; };
    if (!valid(layout.result_bytes)) throw std::invalid_argument("invalid Win64 floating return width");
    for (std::size_t i=0;i<layout.slot_bytes.size();++i) {
        const auto bytes=layout.slot_bytes[i];
        if (!valid(bytes) || (bytes && i>=arguments.size()))
            throw std::invalid_argument("invalid Win64 floating argument slot");
    }
    return invoke(address,arguments,true,nullptr,&layout);
}

Va GuestThread::invoke(Va address, std::span<const Va> arguments, bool nested, const Cpu* unwind_caller,
                       const CallbackFp* layout, bool guarded) {
    const auto saved = cpu;
    if (arguments.size() > 64) throw std::runtime_error("too many guest arguments");
    // Reserve four home slots even for a parameterless call. At function
    // entry Win64 RSP+8 must be 16-byte aligned, independently of host SP.
    const auto area = 8 * std::max<std::size_t>(4, arguments.size());
    const auto sp = ((cpu.gpr[Rsp] - area) & ~Va{15}) - 8;
    memory.write(sp, return_pc);
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        // https://learn.microsoft.com/cpp/build/x64-calling-convention
        // Prototyped FP parameters do not receive a vararg GPR duplicate.
        if (i >= 4) memory.write(sp + 8 * (i + 1), arguments[i]);
        else if (layout && layout->slot_bytes[i])
            std::memcpy(cpu.xmm[i], &arguments[i], layout->slot_bytes[i]);
        else cpu.gpr[argument_registers[i]] = arguments[i];
    }
    cpu.gpr[Rsp] = sp;
    cpu.rip = address;
    // A handler starts with TF clear. A faulted instruction keeps its
    // own TF in the interrupted context, so it can be stepped on retry.
    if (nested && exception_depth) cpu.rflags &= ~trap_flag;
    // A catch funclet's caller during unwind is the caller of its parent
    // function. Normal callback return still restores the interrupted CPU.
    const CallbackFrame frame{sp,unwind_caller ? *unwind_caller : saved,bridge,guarded};
    struct RestoreBridge {
        GuestThread& thread;
        const CallbackFrame* previous;
        ~RestoreBridge() { thread.bridge=previous; }
    } restore{*this,bridge};
    if (nested) { ++callbacks; bridge=&frame; }
    for (;;) {
        try {
            run_until_return();
            break;
        } catch (const GuestTransfer& resume) {
            // Guest stacks grow down. Pop nested ABI bridges until the
            // continuation belongs to this invocation.
            // RSP sp+8 is this frame's own return to the host.
            if (resume.context.gpr[Rsp] > sp + 8) throw;
            cpu = resume.context;
        }
    }
    Va value = cpu.gpr[Rax];
    if (layout && layout->result_bytes) {
        value = 0;
        std::memcpy(&value, cpu.xmm[0], layout->result_bytes);
    }
    if (nested && !exited) cpu = saved;
    return value;
}

Cpu GuestThread::entry_context(Va address, std::span<const Va> arguments) const {
    if (arguments.size() > argument_registers.size()) throw std::runtime_error("too many thread arguments");
    Cpu context = cpu;
    // Same frame as invoke(): four home slots, RSP+8 16-byte aligned at entry.
    const auto sp = ((cpu.gpr[Rsp] - 8 * argument_registers.size()) & ~Va{15}) - 8;
    for (std::size_t i = 0; i < arguments.size(); ++i) context.gpr[argument_registers[i]] = arguments[i];
    context.gpr[Rsp] = sp;
    context.rip = address;
    return context;
}

Va GuestThread::enter(const Cpu& context) {
    cpu = context;
    const auto sp = context.gpr[Rsp];
    for (;;) {
        try {
            run_until_return();
            return cpu.gpr[Rax];
        } catch (const GuestTransfer& resume) {
            if (resume.context.gpr[Rsp] > sp + 8) throw;
            cpu = resume.context;
        }
    }
}

void GuestThread::run_until_return() {
    for (;;) {
        // A suspended thread stops here, before it retires another guest
        // instruction. The hook may replace the whole CPU context.
        if (attention && !exited && attention->load(std::memory_order_acquire) && attend) attend(*this);
        if (exited) break;
        if (cpu.rip == return_pc) {
            // A return that lands above this callback frame belongs to an
            // outer invocation whose frames the guest already discarded.
            if (abandoned_bridge()) throw GuestTransfer(cpu);
            break;
        }
        if (stop && stop->load(std::memory_order_relaxed)) {
            exited = true;
            break;
        }
        const auto count = engine.counters().instructions();
        if (count >= instruction_limit) throw std::runtime_error("guest instruction limit reached");
        const auto address = cpu.rip;
        const bool high = address >= service_base && address < return_pc && service;
        const bool code = high && patched && patched->load(std::memory_order_acquire) && code_at(address);
        const bool slot = high && !code;
        try {
            if (slot) {
                if (abandoned_bridge()) throw GuestTransfer(cpu);
                ++service_count;
                service(*this);
            } else {
                // Intel SDM Vol. 3 §18.3.1.4. Sample TF before execution,
                // including a POPF that changes it. Only a successful
                // retirement (one iteration for REP) delivers #DB.
                const bool stepping = cpu.rflags & trap_flag;
                engine.step(cpu, stepping || code ? 1 : instruction_limit - count,service_base);
                if (stepping) {
                    cpu.rflags &= ~trap_flag;
                    throw CpuFault(0x80000004,cpu.rip,"x64 #DB single step");
                }
            }
        } catch (const Engine::ServiceFailure& failure) {
            // A registered service fault follows the slot path above.
            // It is not a fault of the instruction that called the service.
            std::rethrow_exception(failure.error);
        } catch (const MemoryFault& fault) {
            // An unregistered service slot is an inaccessible execute
            // target. Leave any fault inside an actual service unchanged.
            if (slot) {
                if (fault.access != Execute || fault.address != address || cpu.rip != address) throw;
                --service_count;
            }
            const std::array<Va,2> info{fault.access == Write ? 1ull : fault.access == Execute ? 8ull : 0ull,
                                        fault.address};
            if (!exception || !exception(*this, fault.guard ? 0x80000001u : 0xc0000005u, cpu.rip, info))
                throw;
        } catch (const CpuFault& fault) {
            if (slot) throw;
            if (fault.code == GuestFastFail::code) {
                if (stop) stop->store(true,std::memory_order_relaxed);
                throw GuestFastFail{fault.address,cpu.gpr[Rcx]};
            }
            // #GP supplies no linear address. Windows x64 reports a
            // read at -1, unlike a page fault with a real address.
            constexpr std::array<Va,2> gp{0,UINT64_MAX};
            std::span<const Va> info;
            if (fault.code == 0xc0000005) info = gp;
            if (!exception || !exception(*this,fault.code,fault.address,info)) throw;
        }
    }
}

} // namespace transmute::win64
