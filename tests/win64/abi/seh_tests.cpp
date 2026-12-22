#include "win64/abi/seh.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace transmute::win64;

namespace {

using Word = std::uint32_t;
using Byte = std::uint8_t;
constexpr Va base = 0x140000000;
constexpr Va sp = 0x20001000;
constexpr Va scratch = 0x30000000;
constexpr Va caller = base + 0x1280;
constexpr Va handler = base + 0x1800;
constexpr Va service = 0xff000008;
constexpr Word exception_code = 0xe0000042;
const SehException exception{exception_code, 0, base + 0x1020, {0x1111, 0x1122334455667788}};

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class F>
void reject(F&& operation, std::string_view reason) {
    try {
        operation();
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(reason) != std::string_view::npos) return;
        throw std::runtime_error("expected " + std::string(reason) + ", got " + e.what());
    }
    throw std::runtime_error("accepted invalid " + std::string(reason));
}

struct Setup {
    Memory memory;
    SehModule module{base, 0x5000, {0x4000, 12}};
    Cpu cpu;

    Setup() {
        memory.map(base, module.size, Read | Write);
        memory.protect(base + 0x1000, page_size, Read | Write | Execute);
        memory.map(sp - page_size, page_size * 3, Read | Write);
        memory.map(scratch, page_size * 2, Read | Write);
        cpu.rip = base + 0x1020;
        cpu.gpr[Rsp] = sp;
        cpu.gs_base = 0x77770000;
        words(0x4000, {0x1000, 0x1100, 0x2000});
    }
    void bytes(Va rva, std::initializer_list<Byte> values) {
        memory.write(base + rva, values.begin(), values.size());
    }
    void words(Va rva, std::initializer_list<Word> values) {
        memory.write(base + rva, values.begin(), values.size() * sizeof(Word));
    }
    SehCallbacks hooks() {
        return {
            [this](Va pc) -> std::optional<SehModule> {
                if (pc >= base && pc < base + module.size) return module;
                return std::nullopt;
            },
            [](Va pointer) { return pointer == service; },
            {}
        };
    }

    // Inner: push rbp, sub rsp,32, lea rbp,[rsp+32].
    // Outer: push rbp, push rsi, sub rsp,40, lea rbp,[rsp+32].
    // Return from the inner function into the outer protected range.
    void nested() {
        module.exceptions.size = 24;
        words(0x4000, {0x1000, 0x1100, 0x2000});
        words(0x400c, {0x1200, 0x1300, 0x2100});
        bytes(0x2000, {0x19, 10, 3, 0x25, 10, 3, 5, 0x32, 1, 0x50, 0, 0});
        words(0x200c, {0x1800, 1, 0x100a, 0x1030, 0x1500, 0});
        bytes(0x2100, {0x19, 11, 4, 0x25, 11, 3, 6, 0x42, 2, 0x60, 1, 0x50});
        words(0x210c, {0x1800, 1, 0x1270, 0x1281, 0x1600, 0x1290});
        bytes(0x1800, {0xff, 0x25, 0xfa, 0x17, 0, 0}); // jmp [rip + 0x17fa]
        memory.write(base + 0x3000, service);
        cpu.gpr[Rbp] = sp + 32;
        memory.write(sp + 32, sp + 48 + 32);
        memory.write(sp + 40, caller);
        memory.write(sp + 48 + 40, Va{0xabcd});
        memory.write(sp + 48 + 48, Va{0x1234});
        memory.write(sp + 48 + 56, Va{0});
    }
};

void floating_context() {
    // AMD64 FltSave starts at +0x100. Its tag byte identifies physical
    // registers, while FloatRegisters starts at logical ST(0).
    Setup setup;
    auto& m = setup.memory;
    auto& cpu = setup.cpu;
    for (unsigned top = 0; top < 8; ++top) for (unsigned valid = 0; valid < 256; ++valid) {
        auto& f = cpu.x87;
        f.control = 0x0b7f;
        f.status = (top << 11) | 0x4101;
        f.opcode = 0x5d1;
        f.ip = 0x140000123;
        f.dp = 0x180003abc;
        f.ip_selector = 0x33;
        f.dp_selector = 0x2b;
        f.tags = 0;
        for (unsigned r = 0; r < 8; ++r) {
            unsigned tag;
            switch (r & 3) {
            case 0: f.regs[r] = {0x8000000000000000ULL+r,0x3fff}; tag = 0; break;
            case 1: f.regs[r] = {0,0x8000}; tag = 1; break;
            case 2: f.regs[r] = {0x8000000000000000ULL,0x7fff}; tag = 2; break;
            default: f.regs[r] = {r,0}; tag = 2; break;
            }
            f.tags |= ((valid >> r) & 1 ? tag : 3) << (2*r);
        }
        write_context(m,scratch,cpu);
        check(m.read<std::uint16_t>(scratch+0x100) == f.control &&
              m.read<std::uint16_t>(scratch+0x102) == f.status &&
              m.read<Byte>(scratch+0x104) == valid && m.read<std::uint16_t>(scratch+0x106) == 0x5d1 &&
              m.read<Word>(scratch+0x108) == 0x40000123 && m.read<std::uint16_t>(scratch+0x10c) == 0x33 &&
              m.read<Word>(scratch+0x110) == 0x80003abc && m.read<std::uint16_t>(scratch+0x114) == 0x2b,
              "CONTEXT x87 control, status, tags or pointers");
        for (unsigned i = 0; i < 8; ++i) {
            const auto& expected = f.regs[(top+i)%8];
            check(m.read<Va>(scratch+0x120+16*i) == expected.significand &&
                  m.read<Va>(scratch+0x128+16*i) == expected.sign_exponent, "CONTEXT logical x87 payload");
        }
        Cpu restored;
        restored.x87.ip = f.ip;
        restored.x87.dp = f.dp;
        restored.x87.ip_selector = f.ip_selector;
        restored.x87.dp_selector = f.dp_selector;
        restored.ymm_hi[11][12] = 0x71;
        read_context(m,scratch,restored);
        check(f == restored.x87 && restored.ymm_hi[11][12] == 0x71, "CONTEXT lost x87 or non-legacy state");
    }
    // A handler can replace the stack and expose a previously masked
    // invalid operation. Rebuild the pending status when restoring.
    m.write<std::uint16_t>(scratch+0x100,0x37e);
    m.write<std::uint16_t>(scratch+0x102,1);
    m.write<Byte>(scratch+0x104,1);
    m.write<Word>(scratch+0x108,0x1234);
    m.write<Va>(scratch+0x120,0xe000000000000000);
    m.write<std::uint16_t>(scratch+0x128,0x3fff);
    read_context(m,scratch,cpu);
    check(cpu.x87.control == 0x37e && cpu.x87.status == 0x8081 && cpu.x87.tags == 0xfffc &&
          cpu.x87.ip == 0x1234 && cpu.x87.regs[0] == Binary80{0xe000000000000000,0x3fff},
          "CONTEXT x87 edits or pending #MF");
    const auto saved = cpu.x87;
    m.write<Word>(scratch+0x30,0x100001);
    m.write<std::uint16_t>(scratch+0x100,0x37f);
    read_context(m,scratch,cpu);
    check(cpu.x87 == saved, "CONTEXT_CONTROL changed x87 state");

    // MMX aliases use valid tags even when their raw encoding is a NaN.
    cpu.x87 = {};
    cpu.x87.tags = 0;
    for (unsigned i = 0; i < 8; ++i) cpu.x87.regs[i] = {UINT64_MAX-i,0xffff};
    write_context(m,scratch,cpu);
    check(m.read<Byte>(scratch+0x104) == 0xff, "CONTEXT lost MMX tag bits");
    m.write<Va>(scratch+0x120,0);
    m.write<std::uint16_t>(scratch+0x128,0);
    read_context(m,scratch,cpu);
    check(cpu.x87.tags == 1 && cpu.x87.regs[0] == Binary80{} &&
          cpu.x87.regs[1] == Binary80{UINT64_MAX-1,0xffff}, "CONTEXT replaced preserved MMX tags");
}

void serialization() {
    Setup s;
    auto& m = s.memory;
    s.cpu.gpr[Rax] = 0x1122334455667788;
    s.cpu.gpr[R15] = 0x2233445566778899;
    s.cpu.xmm[6][15] = 0x44;
    s.cpu.mxcsr = 0x5f80;
    s.cpu.rflags = 0x246;
    s.cpu.fs_base = 0x123450000;
    s.cpu.gs_base = 0x234560000;
    write_context(m, scratch, s.cpu);
    check(m.read<std::array<std::uint16_t,6>>(scratch+0x38) ==
          std::array<std::uint16_t,6>{0x33,0x2b,0x2b,0x53,0x2b,0x2b},
          "CONTEXT selectors must remain independent of FS/GS bases");
    check(m.read<Word>(scratch + 0x30) == 0x10000f && m.read<Word>(scratch + 0x34) == 0x5f80 &&
          m.read<Word>(scratch + 0x44) == 0x246 && m.read<Word>(scratch + 0x118) == 0x5f80,
          "CONTEXT flags and MXCSR");
    check(m.read<Va>(scratch + 0x78) == s.cpu.gpr[Rax] && m.read<Va>(scratch + 0x98) == sp &&
          m.read<Va>(scratch + 0xf0) == s.cpu.gpr[R15] && m.read<Va>(scratch + 0xf8) == s.cpu.rip &&
          m.read<Byte>(scratch + 0x20f) == 0x44, "CONTEXT register offsets");
    m.write(scratch + 0x78, Va{12});
    m.write(scratch + 0xf8, caller);
    m.write(scratch + 0x290, Byte{0x57});
    Cpu restored;
    restored.gs_base = 0x11220000;
    restored.fs_base = 0x33440000;
    restored.tsc_aux = 7;
    restored.ymm_hi[4][3] = 0xac;
    read_context(m, scratch, restored);
    check(restored.gpr[Rax] == 12 && restored.rip == caller && restored.gpr[Rsp] == sp &&
          restored.xmm[15][0] == 0x57 && restored.gs_base == 0x11220000 && restored.fs_base == 0x33440000 &&
          restored.tsc_aux == 7 && restored.ymm_hi[4][3] == 0xac,
          "guest CONTEXT edits or non-CONTEXT state");
    m.write(scratch + 0x30, Word{0x100001}); // control only
    m.write(scratch + 0x78, Va{22});
    m.write(scratch + 0xf8, Va{0x00001000});
    read_context(m, scratch, restored);
    check(restored.gpr[Rax] == 12 && restored.rip == 0x1000, "CONTEXT flag mask");

    write_exception_record(m, scratch, exception);
    check(m.read<Word>(scratch) == exception_code && m.read<Va>(scratch + 16) == exception.address &&
          m.read<Word>(scratch + 24) == 2 && m.read<Va>(scratch + 40) == 0x1122334455667788,
          "EXCEPTION_RECORD offsets");
    const auto copy = read_exception_record(m, scratch);
    check(copy.code == exception_code && copy.arguments == exception.arguments, "exception parameters");
    m.write(scratch + 24, Word{16});
    reject([&] { read_exception_record(m, scratch); }, "parameter");
    SehException huge;
    huge.arguments.resize(16);
    reject([&] { write_exception_record(m, scratch, huge); }, "parameter");
}

void unwind_frames() {
    Setup s;
    auto& m = s.memory;
    // push rbp, sub rsp,64, set rbp=rsp+32, save xmm7 at +32 and rsi at +48.
    s.bytes(0x2000, {9, 20, 7, 0x25, 20, 0x64, 6, 0, 15, 0x78, 2, 0,
                     10, 3, 5, 0x72, 1, 0x50, 0, 0});
    s.words(0x2014, {0x1800});
    s.cpu.gpr[Rbp] = sp + 32;
    s.cpu.gpr[Rsp] = sp - 96; // dynamic allocation below the fixed frame
    const std::array<Va, 2> saved{0x0123456789abcdef, 0xfedcba9876543210};
    m.write(sp + 32, saved);
    m.write(sp + 48, Va{0xaaaabbbb});
    m.write(sp + 64, Va{0xccccdddd});
    m.write(sp + 72, caller);

    check(lookup_runtime_function(m, s.module, base + 0x1000) == base + 0x4000 &&
          lookup_runtime_function(m, s.module, base + 0x1100) == 0, "half-open pdata interval");
    const auto frame = virtual_unwind(m, s.module, s.cpu);
    check(frame.establisher == sp && frame.handler == handler && frame.handler_data == base + 0x2018 &&
          frame.function_entry == base + 0x4000 && frame.flags == 1, "frame metadata");
    check(frame.caller.gpr[Rsi] == 0xaaaabbbb && frame.caller.gpr[Rbp] == 0xccccdddd &&
          frame.caller.rip == caller && frame.caller.gpr[Rsp] == sp + 80 &&
          std::memcmp(frame.caller.xmm[7], saved.data(), 16) == 0, "restored GPR, XMM, RIP and RSP");

    check(frame.saved_xmm[7] == sp + 32 && frame.saved_gpr[Rsi] == sp + 48 &&
          frame.saved_gpr[Rbp] == sp + 64, "nonvolatile save addresses");

    // Fault after the push but before stack allocation. FP does not exist yet.
    s.cpu.rip = base + 0x1001;
    s.cpu.gpr[Rbp] = 0;
    s.cpu.gpr[Rsp] = sp + 64;
    const auto partial = virtual_unwind(m, s.module, s.cpu);
    check(!partial.handler && partial.caller.gpr[Rbp] == 0xccccdddd &&
          partial.caller.gpr[Rsp] == sp + 80 && partial.caller.rip == caller, "partial prolog");
    s.bytes(0x10f8, {0x48, 0x83, 0xc4, 0x40, 0x5d, 0xc2, 0x08, 0});
    s.cpu.rip = base + 0x10fc; // ADD RSP has already executed
    const auto epilog = virtual_unwind(m, s.module, s.cpu);
    check(!epilog.handler && epilog.caller.rip == caller && epilog.caller.gpr[Rbp] == 0xccccdddd &&
          epilog.caller.gpr[Rsp] == sp + 88, "partly executed epilog");
    s.cpu.rip = base + 0x1120;
    s.cpu.gpr[Rsp] = sp + 72;
    const auto leaf = virtual_unwind(m, s.module, s.cpu);
    check(leaf.caller.rip == caller && leaf.caller.gpr[Rsp] == sp + 80 && !leaf.function_entry, "leaf");
}

void chained_frames() {
    Setup s;
    s.bytes(0x2000, {0x21, 4, 2, 0, 4, 0xc4, 2, 0}); // SAVE_NONVOL R12 +16
    s.words(0x2008, {0x1100, 0x1200, 0x2100});
    s.bytes(0x2100, {1, 7, 2, 0, 7, 1, 32, 0}); // scaled ALLOC_LARGE
    s.memory.write(sp + 16, Va{0xabc});
    s.memory.write(sp + 256, caller);
    const auto result = virtual_unwind(s.memory, s.module, s.cpu);
    check(result.caller.gpr[R12] == 0xabc && result.caller.rip == caller &&
          result.caller.gpr[Rsp] == sp + 264, "chained metadata");

    // Unscaled ALLOC_LARGE, SAVE_NONVOL_FAR and SAVE_XMM128_FAR.
    s.bytes(0x2000, {1, 20, 9, 0, 20, 0xd9, 0x80, 0, 0, 0, 15, 0xf5, 0x10, 0, 0, 0,
                     7, 0x11, 0, 1, 0, 0, 0, 0});
    s.memory.write(sp + 128, Va{0xabcd1234});
    const auto far = virtual_unwind(s.memory, s.module, s.cpu);
    check(far.caller.gpr[R15] == 0xabc && far.caller.xmm[13][0] == 0x34 &&
          far.caller.rip == caller && far.caller.gpr[Rsp] == sp + 264, "far unwind encodings");

    s.bytes(0x2000, {1, 1, 1, 0, 1, 0x1a, 0, 0}); // machine frame with error code
    s.memory.write(sp + 8, caller);
    s.memory.write(sp + 32, sp + 112);
    const auto machine = virtual_unwind(s.memory, s.module, s.cpu);
    check(machine.caller.gpr[Rsp] == sp + 112 && machine.caller.rip == caller, "machine frame");
}

// A return address in front of a jump to another part of the same function
// is not an epilog; a jump to the start of a function is a tail call.
void split_function() {
    Setup s;
    s.module.exceptions.size = 24;
    s.words(0x400c, {0x1100, 0x1200, 0x2100});
    s.bytes(0x2000, {1, 4, 1, 0, 4, 0x42, 0, 0}); // sub rsp,40
    s.bytes(0x2100, {0x21, 0, 0, 0});
    s.words(0x2104, {0x1000, 0x1100, 0x2000});
    s.bytes(0x1020, {0xe9, 0xeb, 0, 0, 0});            // jmp 0x1110
    s.bytes(0x1120, {0xe9, 0xdb, 0xfe, 0xff, 0xff});   // jmp 0x1000
    s.memory.write(sp, Va{0x2af8});
    s.memory.write(sp + 40, caller);
    const auto body = virtual_unwind(s.memory, s.module, s.cpu);
    check(body.caller.rip == caller && body.caller.gpr[Rsp] == sp + 48, "jump between function parts");
    s.cpu.rip = base + 0x1120;
    s.cpu.gpr[Rsp] = sp + 40;
    const auto tail = virtual_unwind(s.memory, s.module, s.cpu);
    check(tail.caller.rip == caller && tail.caller.gpr[Rsp] == sp + 48, "tail call from a function part");
}

void dispatch() {
    Setup s;
    s.nested();
    auto hooks = s.hooks();
    std::string trace;
    hooks.invoke = [&](Va routine, std::span<const Va> args) -> Va {
        check(args.size() == 2, "wrong funclet arity");
        if (routine == base + 0x1600) {
            check(args[1] == sp + 48, "filter frame");
            const auto rec = s.memory.read<Va>(args[0]);
            const auto ctx = s.memory.read<Va>(args[0] + 8);
            check(s.memory.read<Word>(rec) == exception_code &&
                  s.memory.read<Va>(ctx + 0x98) == sp && s.memory.read<Va>(ctx + 0xf8) == exception.address,
                  "filter exception pointers");
            trace += "filter ";
            return 1;
        }
        check(routine == base + 0x1500 && args[0] == 1 && args[1] == sp, "finally arguments");
        trace += "finally";
        return 0;
    };
    check(dispatch_seh(s.cpu, s.memory, exception, hooks, scratch, page_size), "dispatch failed");
    check(trace == "filter finally" && s.cpu.gpr[Rsp] == sp + 48 && s.cpu.gpr[Rbp] == sp + 80 &&
          s.cpu.rip == base + 0x1290 && s.cpu.gpr[Rax] == exception_code, "unwind target and ordering");

    Setup resume;
    resume.nested();
    hooks = resume.hooks();
    hooks.invoke = [&](Va routine, std::span<const Va> args) -> Va {
        check(routine == base + 0x1600, "unexpected finally on resume");
        const auto ctx = resume.memory.read<Va>(args[0] + 8);
        resume.memory.write(ctx + 0xf8, base + 0x1028);
        return 0xffffffffu;
    };
    check(dispatch_seh(resume.cpu, resume.memory, exception, hooks, scratch, page_size) &&
          resume.cpu.rip == base + 0x1028 && resume.cpu.gpr[Rsp] == sp, "resume edited context");

    auto noncontinuable = exception;
    noncontinuable.flags = 1;
    reject([&] { dispatch_seh(resume.cpu, resume.memory, noncontinuable, hooks, scratch, page_size); },
           "noncontinuable");
    hooks.invoke = [](Va routine, auto) {
        check(routine == base + 0x1600, "unexpected finally on failed search");
        return 0u;
    };
    const auto unchanged = resume.cpu;
    check(!dispatch_seh(resume.cpu, resume.memory, exception, hooks, scratch, page_size) &&
          resume.cpu.rip == unchanged.rip && resume.cpu.gpr[Rsp] == unchanged.gpr[Rsp],
          "failed dispatch changed CPU");

    // Catch-all is encoded as 1, not a filter pointer.
    resume.words(0x211c, {1});
    hooks.invoke = [](Va routine, auto) {
        check(routine == base + 0x1500, "catch-all called a filter");
        return 0u;
    };
    check(dispatch_seh(resume.cpu, resume.memory, exception, hooks, scratch, page_size) &&
          resume.cpu.rip == base + 0x1290, "constant filter");
}

void reentrant_filter() {
    Setup s;
    s.nested();
    auto outer = s.hooks();
    outer.invoke = [&](Va routine, std::span<const Va> args) -> Va {
        if (routine == base + 0x1500) return 0;
        check(routine == base + 0x1600, "unexpected outer filter");
        const auto record = s.memory.read<Va>(args[0]);
        const auto context = s.memory.read<Va>(args[0] + 8);
        auto inner = s.hooks();
        inner.invoke = [&](Va target, std::span<const Va> arguments) -> Va {
            check(target == base + 0x1600 && arguments[0] != args[0], "shared dispatch pointers");
            const auto inner_record = read_exception_record(s.memory, s.memory.read<Va>(arguments[0]));
            check(inner_record.nested == record && inner_record.code == 0x80000003, "nested record");
            const auto inner_context = s.memory.read<Va>(arguments[0] + 8);
            s.memory.write(inner_context + 0xf8, base + 0x1027);
            return 0xffffffffu;
        };
        auto cpu = s.cpu;
        const SehException breakpoint{0x80000003, 0, cpu.rip, {}, record};
        check(dispatch_seh(cpu, s.memory, breakpoint, inner, scratch + page_size, page_size) &&
              cpu.rip == base + 0x1027, "nested continue execution");
        check(s.memory.read<Word>(record) == exception_code && s.memory.read<Va>(context + 0xf8) == s.cpu.rip,
              "nested dispatch overwrote the outer context");
        return 1;
    };
    check(dispatch_seh(s.cpu, s.memory, exception, outer, scratch, page_size) &&
          s.cpu.rip == base + 0x1290, "reentrant filter");
}

void noexcept_handler() {
    // __C_specific_handler_noexcept: an exception that no scope of the
    // function handles ends in terminate() before any outer frame is asked.
    struct Terminated {};
    Setup s;
    s.nested();
    auto hooks = s.hooks();
    unsigned filters = 0;
    hooks.is_noexcept = hooks.is_c_specific;
    hooks.terminate = [] { throw Terminated{}; };
    hooks.invoke = [&](Va, std::span<const Va>) -> Va { ++filters; return 1; };
    bool terminated = false;
    try { dispatch_seh(s.cpu,s.memory,exception,hooks,scratch,page_size); }
    catch (const Terminated&) { terminated = true; }
    check(terminated && !filters,"noexcept function let an exception out");

    // A scope that handles it works as in any other function.
    Setup t;
    t.nested();
    t.words(0x200c,{0x1800,1,0x100a,0x1030,1,0x1028});
    hooks = t.hooks();
    hooks.is_noexcept = hooks.is_c_specific;
    hooks.terminate = [] { throw Terminated{}; };
    check(dispatch_seh(t.cpu,t.memory,exception,hooks,scratch,page_size) && t.cpu.rip == base + 0x1028,
          "noexcept function lost its own handler");
}

void generic_handler() {
    Setup s;
    s.nested();
    auto hooks = s.hooks();
    hooks.is_c_specific = {};
    hooks.invoke = [&](Va routine, std::span<const Va> args) -> Va {
        check(routine == handler && args.size() == 4 && args[1] == sp, "language handler arguments");
        const auto dispatcher = args[3];
        check(s.memory.read<Va>(dispatcher) == s.cpu.rip &&
              s.memory.read<Va>(dispatcher + 8) == base &&
              s.memory.read<Va>(dispatcher + 16) == base + 0x4000 &&
              s.memory.read<Va>(dispatcher + 24) == sp &&
              s.memory.read<Va>(dispatcher + 48) == handler &&
              s.memory.read<Va>(dispatcher + 56) == base + 0x2010, "DISPATCHER_CONTEXT");
        s.memory.write(args[2] + 0xf8, caller);
        return 0; // ExceptionContinueExecution
    };
    check(dispatch_seh(s.cpu, s.memory, exception, hooks, scratch, page_size) && s.cpu.rip == caller,
          "language handler resume");
}

void explicit_unwind() {
    Setup s;
    s.nested();
    auto hooks = s.hooks();
    unsigned cleanups = 0;
    hooks.invoke = [&](Va routine, std::span<const Va> args) -> Va {
        check(routine == base + 0x1500 && args[0] == 1 && args[1] == sp, "wrong cleanup frame");
        ++cleanups;
        return 0;
    };
    auto transfer = [&](Va fp, Va pc) {
        unwind_seh(s.cpu,s.memory,exception,hooks,scratch,fp,pc,0x76543210);
    };
    reject([&]{ transfer(sp + 4,caller); }, "invalid target frame");
    reject([&]{ transfer(sp + 40,caller); }, "unreachable target frame");
    reject([&]{ transfer(sp + 48,base + 0x4000); }, "invalid unwind destination");
    check(!cleanups && s.cpu.gpr[Rsp] == sp && s.cpu.rip == base + 0x1020,
          "failed unwind committed side effects");
    transfer(sp + 48,base + 0x1290);
    check(cleanups == 1 && s.cpu.gpr[Rsp] == sp + 48 && s.cpu.gpr[Rbp] == sp + 80 &&
          s.cpu.rip == base + 0x1290 && s.cpu.gpr[Rax] == 0x76543210, "explicit unwind result");
}

void external_tables() {
    Setup s;
    auto& m = s.memory;
    // The dynamic .pdata array straddles two pages below the code allocation.
    // The UNWIND_INFO can itself live at RVA zero in generated code.
    const auto table = scratch + page_size - 4;
    s.module.dynamic_table = table;
    s.module.exceptions = {0, 12};
    m.write(table, std::array<Word,3>{0x1000,0x1100,0});
    s.bytes(0, {1,4,1,0,4,0x42,0,0});
    m.write(sp + 40,caller);
    check(lookup_runtime_function(m,s.module,s.cpu.rip) == table, "external pdata lookup");
    const auto frame = virtual_unwind(m,s.module,s.cpu);
    check(frame.function_entry == table && frame.caller.rip == caller &&
          frame.caller.gpr[Rsp] == sp + 48, "external dynamic unwind");
    const auto lookup = [&] { lookup_runtime_function(m,s.module,s.cpu.rip); };
    reject([&] { virtual_unwind(m,s.module,s.cpu,table + 4); }, "misaligned dynamic");
    m.protect(scratch + page_size,page_size,None);
    reject(lookup, "read fault");
    m.protect(scratch + page_size,page_size,Read | Write);
    m.write(table + 4, Word{0x1000});
    reject(lookup, "invalid function entry");
    s.module.dynamic_table = (Va{1} << 47) - 4;
    reject(lookup, "function table address");
    check(s.cpu.rip == base + 0x1020 && s.cpu.gpr[Rsp] == sp, "bad dynamic table changed CPU");
}

void malformed() {
    Setup s;
    const auto unwind = [&] { virtual_unwind(s.memory, s.module, s.cpu); };
    s.bytes(0x2000, {1, 7, 1, 0, 7, 1, 0, 0});
    reject(unwind, "truncated");
    s.bytes(0x2000, {1, 1, 1, 0, 1, 7, 0, 0});
    reject(unwind, "opcode");
    s.bytes(0x2000, {0x21, 0, 0, 0});
    s.words(0x2004, {0x1000, 0x1100, 0x2000});
    reject(unwind, "chain");
    s.words(0x4008, {0x4ffc});
    s.bytes(0x4ffc, {1, 4, 2, 0});
    reject(unwind, "outside");
    s.nested();
    s.words(0x2110, {0xffffffff});
    reject([&] { dispatch_seh(s.cpu, s.memory, exception, s.hooks(), scratch, page_size); }, "scope");
    reject([&] { dispatch_seh(s.cpu, s.memory, exception, s.hooks(), scratch, 512); }, "scratch");
    check(s.cpu.rip == base + 0x1020 && s.cpu.gpr[Rsp] == sp, "malformed metadata mutated CPU");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    serialization();
    floating_context();
    unwind_frames();
    chained_frames();
    split_function();
    dispatch();
    noexcept_handler();
    generic_handler();
    reentrant_filter();
    explicit_unwind();
    external_tables();
    malformed();
    std::cout << "AMD64 unwind and SEH tests passed in "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
              << " ms\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "SEH test failed: " << e.what() << '\n';
    return 1;
}
