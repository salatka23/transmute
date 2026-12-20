#include "win64/abi/guest.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>

using namespace transmute::win64;

namespace {

constexpr Va code = 0x10000, data = 0x20000, stack = 0x30000, sp = stack + 0x800;
constexpr unsigned trace = 0x100, single_step = 0x80000004;
constexpr Va initial = 0x202;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    GuestThread t;
    unsigned events{};

    explicit Harness(Mode mode) : t(memory,mode,4096) {
        memory.map(code,page_size,Read|Write|Execute);
        memory.map(data,page_size,Read|Write);
        memory.map(stack,page_size,Read|Write);
    }

    void reset(std::initializer_list<std::uint8_t> instruction) {
        t.cpu = {};
        t.cpu.rip = code;
        t.cpu.gpr[Rsp] = sp;
        t.cpu.rflags = initial;
        t.exception = {};
        memory.write(code,instruction.begin(),instruction.size());
        memory.write(sp,return_pc);
    }

    void verify(unsigned status, Va address, std::span<const Va> info, Va ip) {
        ++events;
        check(status == single_step && info.empty() && address == ip && t.cpu.rip == ip &&
              !(t.cpu.rflags & trace),"wrong single-step status, address, parameters or live TF");
    }
};

// Intel SDM Vol. 3 §18.3.1.4. POPF enabling TF is not itself stepped,
// but POPF begun under TF is. Re-arming after a trap is explicit.
void activation(Harness& h) {
    auto& t = h.t;
    h.reset({0x9d,0x83,0xc3,1,0xeb,2,0x0f,0x0b,0x83,0xc0,7,0xc3});
    h.memory.write(sp,initial|trace);
    h.memory.write(sp+8,return_pc);
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        t.cpu.rip = code;
        t.cpu.gpr[Rsp] = sp;
        t.cpu.gpr[Rax] = 5;
        t.cpu.gpr[Rbx] = 0x7fffffff;
        const auto start = t.engine.counters().instructions();
        unsigned hits{};
        t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
            constexpr Va offsets[]{4,8,11};
            check(hits < 3,"unexpected trap after TF cleared");
            h.verify(status,address,info,code+offsets[hits]);
            check(t.engine.counters().instructions() == start+hits+2 && t.cpu.gpr[Rbx] == 0x80000000 &&
                  t.cpu.gpr[Rax] == (hits < 2 ? 5 : 12) && t.cpu.rflags == (hits < 2 ? 0xa96 : 0x206),
                  "single-step skipped a branch or lost arithmetic state");
            if (++hits < 3) t.cpu.rflags |= trace;
            return true;
        };
        t.run_until_return();
        check(hits == 3 && t.cpu.rip == return_pc && t.cpu.gpr[Rsp] == sp+16 &&
              t.engine.counters().instructions() == start+5,"POPFQ activation and re-arm");
    }

    for (bool short_form : {false,true}) for (bool set : {false,true}) {
        if (short_form) h.reset({0x66,0x9d,0xc3});
        else h.reset({0x9d,0xc3});
        const auto consumed = short_form ? 2 : 8;
        h.memory.write(sp,initial | 1 | (set ? trace : 0));
        h.memory.write(sp+consumed,return_pc);
        t.cpu.rflags |= trace;
        const auto before = h.events;
        t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
            h.verify(status,address,info,code+1+short_form);
            check(t.cpu.gpr[Rsp] == sp+consumed && t.cpu.rflags == (initial|1),"TF sampled after POPF");
            return true;
        };
        t.run_until_return();
        check(h.events == before+1,"already-stepped POPF lost its trap");
    }
}

void cached_block(Harness& h) {
    auto& t = h.t;
    // Prime the exact PC with a multi-instruction translation. Enabling
    // tracing must stop after the first instruction even on a cache hit.
    h.reset({0x83,0xc0,1,0x83,0xc0,2,0x83,0xc0,4,0xc3});
    t.run_until_return();
    check(t.cpu.gpr[Rax] == 7,"untraced arithmetic block");
    t.cpu.rip = code;
    t.cpu.gpr[Rsp] = sp;
    t.cpu.rflags = initial|trace;
    const auto start = t.engine.counters().instructions();
    unsigned hits{};
    t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
        h.verify(status,address,info,code+3);
        check(t.cpu.gpr[Rax] == 8 && t.engine.counters().instructions() == start+1,
              "reused a long block under TF");
        ++hits;
        return true;
    };
    t.run_until_return();
    check(hits == 1 && t.cpu.gpr[Rax] == 14,"cached block continuation");

    h.reset({0x9c,0x58,0xc3}); // PUSHFQ; POP RAX; RET
    t.cpu.rflags |= trace;
    t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
        h.verify(status,address,info,code+1);
        check(t.cpu.gpr[Rsp] == sp-8 && h.memory.read<Va>(sp-8) == (initial|trace),
              "cleared TF before retiring PUSHFQ");
        ++hits;
        return true;
    };
    t.run_until_return();
    check(hits == 2 && t.cpu.gpr[Rax] == (initial|trace),"stepped PUSHFQ image");
}

void repeated_moves(Harness& h) {
    auto& t = h.t;
    h.memory.write<std::uint32_t>(data,0x44332211);
    for (bool rep : {false,true}) for (unsigned count : {0,1,3}) {
        if (rep) h.reset({0xf3,0xa4,0xc3});
        else h.reset({0xa4,0xc3});
        t.cpu.rflags |= trace;
        t.cpu.gpr[Rcx] = count;
        t.cpu.gpr[Rsi] = data;
        t.cpu.gpr[Rdi] = data+8;
        h.memory.write<std::uint32_t>(data+8,0);
        unsigned hits{};
        const auto start = t.engine.counters().instructions();
        t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
            const unsigned moved = rep && !count ? 0 : hits+1;
            const auto left = rep ? count-moved : count;
            h.verify(status,address,info,rep && left ? code : code+1+rep);
            check(t.cpu.gpr[Rcx] == left && t.cpu.gpr[Rsi] == data+moved && t.cpu.gpr[Rdi] == data+8+moved &&
                  h.memory.read<unsigned>(data+8) == (0x44332211u & ((1u << (moved*8))-1)) &&
                  t.engine.counters().instructions() == start+hits+1,"REP MOVSB iteration boundary");
            ++hits;
            if (rep && left) t.cpu.rflags |= trace;
            return true;
        };
        t.run_until_return();
        check(hits == (rep && count ? count : 1),"REP MOVSB trap count");
    }
}

void call_return(Harness& h) {
    auto& t = h.t;
    h.reset({0xe8,1,0,0,0,0xc3,0xc3}); // CALL code+6; RET; RET
    t.cpu.rflags |= trace;
    unsigned hits{};
    t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
        h.verify(status,address,info,code+(hits ? 5 : 6));
        check(t.cpu.gpr[Rsp] == (hits ? sp : sp-8) && h.memory.read<Va>(sp-8) == code+5,
              "trap before CALL/RET stack effects");
        if (++hits == 1) t.cpu.rflags |= trace;
        return true;
    };
    t.run_until_return();
    check(hits == 2,"missing stepped CALL or RET");
}

void fault_retry(Harness& h) {
    auto& t = h.t;
    h.reset({0x8b,0x01,0xc3}); // MOV EAX,[RCX]; RET
    h.memory.write(code+16,std::array<std::uint8_t,3>{0x9c,0x58,0xc3}); // PUSHFQ; POP RAX; RET
    h.memory.write<unsigned>(data,0x87654321);
    h.memory.protect(data,page_size,Read|Write|Guard);
    t.cpu.rflags |= trace;
    t.cpu.gpr[Rcx] = data;
    const auto start = t.engine.counters().instructions();
    unsigned hits{};
    t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
        if (++hits == 1) {
            check(status == 0x80000001 && address == code && info.size() == 2 && !info[0] && info[1] == data &&
                  t.cpu.rflags == (initial|trace) && t.engine.counters().instructions() == start,
                  "non-retired load generated a step or lost retry state");
            ++t.exception_depth;
            const auto flags = t.call(code+16,{});
            --t.exception_depth;
            check(flags == initial && t.cpu.rflags == (initial|trace),"exception callback inherited or discarded TF");
        } else {
            h.verify(status,address,info,code+2);
            check(hits == 2 && t.cpu.gpr[Rax] == 0x87654321 && t.engine.counters().instructions() == start+4,
                  "single-step did not follow successful retry");
        }
        return true;
    };
    t.run_until_return();
    check(hits == 2 && t.callbacks == 1,"wrong guard retry/callback count");
}

void limits(Harness& h) {
    auto& t = h.t;
    h.reset({0x90,0x90,0xc3});
    t.cpu.rflags |= trace;
    const auto start = t.engine.counters().instructions();
    t.instruction_limit = start+1;
    unsigned hits{};
    t.exception = [&](GuestThread&, unsigned status, Va address, std::span<const Va> info) {
        h.verify(status,address,info,code+1);
        ++hits;
        return true;
    };
    bool stopped{};
    try { t.run_until_return(); }
    catch (const std::runtime_error& e) { stopped = std::string_view(e.what()) == "guest instruction limit reached"; }
    check(stopped && hits == 1 && t.cpu.rip == code+1 && t.engine.counters().instructions() == start+1,
          "instruction budget hid trap or allowed an additional instruction");
    t.instruction_limit += 2;
    t.exception = {};
    t.cpu.rflags |= trace;
    bool unhandled{};
    try { t.run_until_return(); }
    catch (const CpuFault& fault) { unhandled = fault.code == single_step && fault.address == code+2; }
    check(unhandled && t.engine.counters().instructions() == start+2,"unhandled trap lost retired count");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    for (auto mode : {Mode::Interpreter,Mode::Jit}) {
        Harness h(mode);
        activation(h);
        cached_block(h);
        repeated_moves(h);
        call_return(h);
        fault_retry(h);
        limits(h);
        const auto& stats = h.t.engine.counters();
        check(!stats.fallback && (mode == Mode::Interpreter || (!stats.interpreted && stats.cache_hits)),
              "single-step bypassed native code");
        if (mode == Mode::Jit)
            std::printf("single-step events=%u jit=%llu blocks=%llu bytes=%llu fallback=0 %.3f ms\n",h.events,
                        stats.jit_instructions,stats.jit_blocks,stats.code_bytes,
                        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"single-step: %s\n",e.what());
    return 1;
}
