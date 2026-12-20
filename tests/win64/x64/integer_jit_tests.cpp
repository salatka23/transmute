#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, data = 0x20000, end = data + page_size;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Fault {
    unsigned code{};
    Va address{};
    bool operator==(const Fault&) const = default;
};

Fault execute(Engine& engine, Cpu& cpu) {
    try { engine.step(cpu,1); }
    catch (const CpuFault& e) { return {e.code,e.address}; }
    catch (const MemoryFault& e) { return {e.access,e.address}; }
    return {};
}

struct Pair {
    Memory reference, translated;
    Engine interp{reference,Mode::Interpreter}, jit{translated,Mode::Jit};
    Bytes current;
    Pair() {
        for (auto m : {&reference,&translated}) {
            m->map(code,page_size,Read | Write | Execute);
            m->map(data,page_size,Read | Write);
        }
    }

    void install(Bytes bytes) {
        current = std::move(bytes);
        for (auto m : {&reference,&translated}) m->write(code,current.data(),current.size());
    }

    Fault compare(Cpu& cpu) {
        cpu.rip = code;
        Cpu other = cpu;
        const auto before = jit.counters().jit_blocks;
        const auto a = execute(interp,cpu), b = execute(jit,other);
        if (jit.counters().fallback || jit.counters().jit_blocks != before + 1 || a != b ||
            cpu.rip != other.rip || cpu.rflags != other.rflags ||
            !std::equal(std::begin(cpu.gpr),std::end(cpu.gpr),std::begin(other.gpr))) {
            std::fprintf(stderr,"integer bytes");
            for (auto v : current) std::fprintf(stderr," %02x",v);
            std::fprintf(stderr," fault %#x/%#x flags %#llx/%#llx RIP %#llx/%#llx fallback=%llu\n",
                         a.code,b.code,cpu.rflags,other.rflags,cpu.rip,other.rip,jit.counters().fallback);
            for (unsigned i = 0; i < 16; ++i) if (cpu.gpr[i] != other.gpr[i])
                std::fprintf(stderr,"gpr[%u] %#llx/%#llx\n",i,cpu.gpr[i],other.gpr[i]);
            throw std::runtime_error("integer differential mismatch");
        }
        return a;
    }
};

void known(Pair& p) {
    Cpu cpu;
    p.install({0x99}); // CDQ
    cpu.gpr[Rax] = 0x80000000;
    p.compare(cpu);
    check(cpu.gpr[Rdx] == UINT32_MAX, "CDQ must sign-fill EDX and zero the high half");
    p.install({0x48,0x99}); // CQO
    cpu.gpr[Rax] = -Va{19};
    p.compare(cpu);
    check(cpu.gpr[Rdx] == UINT64_MAX, "CQO");
    cpu.gpr[Rcx] = 4;
    p.install({0x48,0xf7,0xf9}); // IDIV RCX
    p.compare(cpu);
    check(cpu.gpr[Rax] == -Va{4} && cpu.gpr[Rdx] == -Va{3}, "signed quotient and remainder");
    cpu.gpr[Rcx] = 0;
    check(p.compare(cpu) == Fault{0xc0000094,code} && cpu.gpr[Rax] == -Va{4}, "division by zero");
    cpu.gpr[Rax] = 1ULL << 63;
    cpu.gpr[Rdx] = cpu.gpr[Rcx] = UINT64_MAX;
    check(p.compare(cpu) == Fault{0xc0000094,code}, "signed quotient overflow");
    cpu.gpr[Rdx] = 1;
    cpu.gpr[Rax] = 0;
    cpu.gpr[Rcx] = 3;
    p.install({0x48,0xf7,0xf1}); // DIV RCX
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x5555555555555555 && cpu.gpr[Rdx] == 1, "full 128-bit dividend");
    p.install({0x48,0xf7,0xe1}); // MUL RCX
    cpu.gpr[Rax] = UINT64_MAX;
    p.compare(cpu);
    check(cpu.gpr[Rax] == UINT64_MAX - 2 && cpu.gpr[Rdx] == 2 && (cpu.rflags & 0x801) == 0x801,
          "wide multiply high half and carry");
    cpu.gpr[Rax] = 0x777777770000ff80;
    cpu.gpr[Rcx] = 2;
    p.install({0xf6,0xf9}); // IDIV CL
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x77777777000000c0, "IDIV CL partial AH:AL result");
    cpu.gpr[Rcx] = 0x1000000000400;
    p.install({0x48,0x0f,0xbd,0xc1}); // BSR RAX,RCX
    p.compare(cpu);
    check(cpu.gpr[Rax] == 48 && !(cpu.rflags & 64), "BSR index");
    p.install({0x48,0x0f,0xbc,0xc1}); // BSF RAX,RCX
    p.compare(cpu);
    check(cpu.gpr[Rax] == 10 && !(cpu.rflags & 64), "BSF index");
    cpu.gpr[Rcx] = 0;
    p.install({0xf3,0x48,0x0f,0xbd,0xc1}); // LZCNT RAX,RCX
    p.compare(cpu);
    check(cpu.gpr[Rax] == 64 && (cpu.rflags & 65) == 1, "LZCNT zero");
    cpu.gpr[Rcx] = 0x0123456789abcdef;
    p.install({0x48,0x0f,0xc9});
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 0xefcdab8967452301, "BSWAP");
}

void shifts(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rax] = 0xfeedface0000cafe;
    cpu.rflags = 0x802;
    p.install({0x66,0xc1,0xc8,0x08}); // ROR AX,8
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0xfeedface0000feca && cpu.rflags == 0x803,
          "16-bit rotate must preserve the enclosing register and masked flags");

    cpu.gpr[Rax] = 0x280;
    cpu.rflags = 3;
    p.install({0xd0,0xd0}); // RCL AL,1
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x201 && cpu.rflags == 0x803, "RCL AL incoming and outgoing carry");
    p.install({0xd0,0xdc}); // RCR AH,1
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x8101 && cpu.rflags == 0x802, "RCR AH overflow and byte aliasing");
    p.install({0xc0,0xd4,9}); // RCL AH,9
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x8101 && cpu.rflags == 0x802, "RCL byte full carry cycle");

    cpu.gpr[Rax] = 0xfedcba9812345678;
    cpu.gpr[Rdx] = 0x9abcdef0;
    p.install({0x0f,0xa4,0xd0,4}); // SHLD EAX,EDX,4
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x23456789 && (cpu.rflags & 1), "SHLD immediate and carry");
    cpu.gpr[Rax] = cpu.gpr[Rdx] = 1;
    cpu.gpr[Rcx] = 65;
    cpu.rflags = 2;
    p.install({0x48,0x0f,0xad,0xd0}); // SHRD RAX,RDX,CL
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x8000000000000000 && cpu.rflags == 0x887, "SHRD count mask and overflow");

    cpu.gpr[Rcx] = data + 9;
    cpu.rflags = 3;
    p.reference.write<Va>(data+9,1);
    p.translated.write<Va>(data+9,1);
    p.install({0x48,0xd1,0x19}); // RCR qword ptr [rcx],1
    p.compare(cpu);
    check(p.translated.read<Va>(data+9) == 0x8000000000000000 && cpu.rflags == 0x803,
          "unaligned RCR memory destination");

    // A following XOR writes all status bits. The ADD is still live
    // because RCL consumes its carry, even if RCL's output flags die.
    p.install({0x83,0xc3,1,0xd1,0xd0,0x31,0xdb});
    cpu.rip = code;
    cpu.gpr[Rax] = 2;
    cpu.gpr[Rbx] = UINT32_MAX;
    cpu.rflags = 2;
    const auto retired = p.jit.counters().jit_instructions;
    p.jit.step(cpu,3);
    check(cpu.gpr[Rax] == 5 && !cpu.gpr[Rbx] && cpu.rflags == 0x46 && cpu.rip == code + 7 &&
          p.jit.counters().jit_instructions == retired + 3, "RCL carry-in lost by flag elimination");
}

void prefetch(Pair& p) {
    // Cache hints must not dereference the guest address or alter state.
    // The first form is emitted in a Windows x64 CRT startup path.
    for (const Bytes& bytes : {Bytes{0x0f,0x0d,0x4b,0x14},Bytes{0x0f,0x0d,0x03},
                               Bytes{0x0f,0x0d,0x13},Bytes{0x0f,0x18,0x0b},
                               Bytes{0x43,0x0f,0x0d,0x8c,0x98,1,2,3,4}}) {
        Cpu cpu;
        cpu.gpr[Rbx] = end;
        cpu.gpr[R8] = 0x1122334455667788;
        cpu.rflags = 0xcd7;
        p.install(bytes);
        check(!p.compare(cpu).code && cpu.rip == code + bytes.size() && cpu.gpr[Rbx] == end &&
              cpu.gpr[R8] == 0x1122334455667788 && cpu.rflags == 0xcd7, "prefetch touched guest memory");
    }
}

void control(Pair& p) {
    Cpu cpu;
    cpu.rflags = 0xcd7;
    cpu.gpr[Rax] = UINT64_MAX;
    p.install({0x9f}); // LAHF
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0xffffffffffffd7ff, "LAHF high-byte result and reserved bit");
    cpu.gpr[Rax] = 0x2400;
    p.install({0x9e}); // SAHF
    p.compare(cpu);
    check(cpu.rflags == 0xc06, "SAHF must preserve OF and DF");
    p.install({0xf5}); // CMC
    p.compare(cpu);
    check(cpu.rflags == 0xc07, "CMC");
    p.install({0xf8}); // CLC
    p.compare(cpu);
    check(cpu.rflags == 0xc06, "CLC");

    cpu.gpr[Rsp] = data + 256;
    cpu.rflags = 0x308d7;
    p.install({0x9c}); // PUSHFQ
    p.compare(cpu);
    check(cpu.gpr[Rsp] == data + 248 && p.translated.read<Va>(data+248) == 0x8d7, "PUSHFQ masks VM/RF");
    cpu.rflags = 0x202;
    for (auto m : {&p.reference,&p.translated}) m->write<Va>(data+248,UINT64_MAX);
    p.install({0x9d}); // POPFQ
    p.compare(cpu);
    check(cpu.gpr[Rsp] == data + 256 && cpu.rflags == 0x244fd7, "ring-three POPFQ write mask");
    cpu.gpr[Rbp] = data + 103;
    for (auto m : {&p.reference,&p.translated}) m->write<Va>(data+103,0x44332211);
    p.install({0xc9}); // LEAVE
    p.compare(cpu);
    check(cpu.gpr[Rbp] == 0x44332211 && cpu.gpr[Rsp] == data+111, "LEAVE frame and stack updates");
    for (auto m : {&p.reference,&p.translated}) m->write<Va>(data+111,0x0123456789abcdef);
    p.install({0x8f,0x04,0x24}); // POP [RSP]
    p.compare(cpu);
    check(cpu.gpr[Rsp] == data + 119 && p.translated.read<Va>(data + 119) == 0x0123456789abcdef,
          "POP effective address uses the incremented RSP");

    cpu.gpr[Rcx] = 0xffffffff00000002;
    cpu.rflags = 0x42;
    p.install({0x67,0xe1,0xfd}); // LOOPE with ECX
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 1 && cpu.rip == code && cpu.rflags == 0x42, "LOOPE decrements ECX without flags");
    p.compare(cpu);
    check(cpu.gpr[Rcx] == 0 && cpu.rip == code + 3, "LOOPE zero termination");
    cpu.gpr[Rcx] = Va{1} << 32;
    p.install({0x67,0xe3,0x06}); // JECXZ
    p.compare(cpu);
    check(cpu.gpr[Rcx] == (Va{1} << 32) && cpu.rip == code + 9, "JECXZ tests, never decrements");
}

// Intel SDM Vol. 2 CPL and IOPL checks, with a guest running at CPL3,
// no I/O permissions, and the Windows x64 INT 29h fast-fail convention.
void privilege_matrix(Pair& p) {
    constexpr unsigned priv = 0xc0000096, ud = 0xc000001d;
    const auto started = std::chrono::steady_clock::now();
    const auto before = p.jit.counters();
    unsigned probes = 0;
    auto test = [&](const Bytes& bytes, unsigned expected = priv) {
        Bytes block{0x83,0xc3,1}; // add ebx,1
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rax] = 0x11223344;
            cpu.gpr[Rcx] = 0xfedcba9876543210ULL;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rsp] = cpu.gpr[Rsi] = cpu.gpr[Rdi] = end; // no usable stack or string operand
            const auto prior = engine->counters().instructions();
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const CpuFault& e) {
                caught = e.address == code + 3 && e.code == expected;
            }
            check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.gpr[Rax] == 0x11223344 && cpu.gpr[Rcx] == 0xfedcba9876543210ULL &&
                  cpu.gpr[Rsp] == end && cpu.gpr[Rsi] == end && cpu.gpr[Rdi] == end &&
                  engine->counters().instructions() == prior + 1, "imprecise privileged or fast-fail trap");
        }
        check(decode(p.reference,code+3).next == code+3+bytes.size(), "wrong trap instruction length");
        ++probes;
    };
    test({0xcd,0x29},0xc0000409);
    test({0x0f,0x33}); // RDPMC, CR4.PCE=0
    // CR4.UMIP=1 prevents SGDT, SIDT, SLDT, SMSW and STR at CPL3.
    // LLDT, LTR, LGDT, LIDT, LMSW and INVLPG always require CPL0.
    // Check privilege before touching an inaccessible operand, including
    // full SIB and displacement forms. LOCK has higher priority (#UD).
    for (std::uint8_t group : {0,1,2,3,4,6,7}) {
        for (std::uint8_t op : {0,1}) {
            if (!op && group >= 4) continue;
            const auto mod = std::uint8_t(group << 3);
            test({0x0f,op,std::uint8_t(mod+7)});
            test({0x66,0x67,0x0f,op,std::uint8_t(mod+4),0x24});
            test({0x48,0x0f,op,std::uint8_t(mod+0x84),0x24,0,0,0,0});
            test({0xf0,0x0f,op,std::uint8_t(mod+7)},ud);
            if (!op || group == 4 || group == 6) {
                test({0x0f,op,std::uint8_t(mod+0xc0)});
                test({0x66,0x0f,op,std::uint8_t(mod+0xc1)});
                test({0x49,0x0f,op,std::uint8_t(mod+0xc7)});
            }
        }
    }
    test({0xf0,0x0f,0x01,0xf9},ud); // LOCK RDTSCP
    test({0xf0,0xf3,0x0f,0xc7,0xf8},ud); // LOCK RDPID
    test({0xf3,0x0f,0xc7,0x3e},ud); // memory destination is invalid

    // UD0 and UD1 consume addressing bytes, but never access the operand.
    for (const Bytes& b : {Bytes{0x0f,0xff,0xc0},Bytes{0x0f,0xb9,0xc0},
                          Bytes{0x48,0x0f,0xff,0x04,0x24},Bytes{0x0f,0xb9,0x84,0x24,0,0,0,0},
                          Bytes{0x8d,0xc0},Bytes{0x48,0x8d,0xd1}}) test(b,ud);
    // Intel SDM Vol. 1, instructions invalid in 64-bit mode.
    for (std::uint8_t op : {0x06,0x07,0x0e,0x16,0x17,0x1e,0x1f,0x27,0x2f,0x37,0x3f,
                    0x60,0x61,0x9a,0xce,0xd4,0xd5,0xea}) test({op},ud);
    for (const Bytes& b : {Bytes{0xf4},Bytes{0xfa},Bytes{0xfb},Bytes{0x0f,0x06},Bytes{0x0f,0x08},
                          Bytes{0x0f,0x09},Bytes{0x0f,0x30},Bytes{0x0f,0x32},Bytes{0x0f,0x01,0xf8},
                          Bytes{0x0f,0x20,0xc0},Bytes{0x44,0x0f,0x22,0xc1},Bytes{0x0f,0x21,0xf9},
                          Bytes{0x0f,0x23,0xc0},Bytes{0x0f,0x20,0x04}}) test(b);
    for (std::uint8_t op = 0; op < 4; ++op) {
        test({std::uint8_t(0xe4+op),0xff}); // immediate port
        test({std::uint8_t(0xec+op)});      // DX port
        test({std::uint8_t(0x6c+op)});      // INS/OUTS
    }
    for (const Bytes& b : {Bytes{0xf0,0xcd,0x29},Bytes{0xf0,0xfb},Bytes{0xf0,0x0f,0x20,0xc0},
                          Bytes{0x0f,0x20,0xc8},Bytes{0x44,0x0f,0x22,0xc8},Bytes{0x44,0x0f,0x21,0xc0}})
        test(b,ud);
    const auto c = p.jit.counters();
    check(c.jit_blocks - before.jit_blocks == probes && c.jit_instructions - before.jit_instructions == probes &&
          !c.fallback, "privileged traps did not use precise JIT exits");
    std::printf("CPL3 probes=%u jit=%llu bytes=%llu fallback=%llu %.3f ms\n",probes,
                c.jit_instructions - before.jit_instructions,c.code_bytes - before.code_bytes,c.fallback,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count());
}

void descriptor_queries(Pair& p) {
    // Only three DPL3 entries exist in this guest. Each accepts any
    // requested privilege level. TI=1 selects the absent LDT.
    constexpr Va sentinel = 0x1122334455667788;
    const auto start = std::chrono::steady_clock::now();
    const auto before = p.jit.counters();
    unsigned probes{};
    struct Query { std::uint8_t opcode, field; };
    for (const Query q : {Query{2,0},Query{3,0},Query{0,0x20},Query{0,0x28}}) {
        const auto result = [&](Va selector, Va prior, unsigned bits) {
            const unsigned entry = (selector & 0xffff) >> 2;
            const bool code = entry == 12;
            const bool data = entry == 10 || entry == 20;
            const bool valid = data || (code && q.field != 0x28);
            const Va rights = code ? 0x00a0fb00 : 0x00c0f300;
            const Va value = q.opcode == 2 ? rights : UINT32_MAX;
            const auto narrowed = bits == 16 ? (prior & ~Va{0xffff}) | (value & 0xffff) : value;
            return std::pair{valid && q.opcode ? narrowed : prior,valid};
        };
        p.install({0x0f,q.opcode,std::uint8_t(0xc1 | q.field)});
        for (Va selector = 0; selector <= 0xffff; ++selector) {
            Cpu c;
            c.gpr[Rax] = sentinel;
            c.gpr[Rcx] = 0x123456789abc0000 | selector;
            const auto [value,valid] = result(selector,sentinel,32);
            c.rflags = valid ? 0x897 : 0x8d7; // force a ZF transition
            check(!p.compare(c).code && c.gpr[Rax] == value && c.gpr[Rcx] == (0x123456789abc0000 | selector) &&
                  c.rflags == (valid ? 0x8d7 : 0x897),"LAR/LSL/VERR/VERW accessibility or ZF");
            ++probes;
        }

        // Every memory form reads exactly two bytes. Vary destination
        // width, REX.R and the RPL of a long code and a flat data selector.
        for (unsigned bits : {16,32,64}) for (std::uint16_t selector : {0,0x29,0x33,0x52,0x56,0xffff}) {
            Bytes bytes;
            if (bits == 16) bytes.push_back(0x66);
            bytes.push_back(bits == 64 ? 0x4c : 0x44);
            bytes.insert(bytes.end(),{0x0f,q.opcode,std::uint8_t(q.opcode ? 0x19 : q.field | 1)});
            p.install(bytes);
            p.reference.write(end-2,selector);
            p.translated.write(end-2,selector);
            Cpu c;
            c.gpr[Rcx] = end-2;
            c.gpr[R11] = sentinel;
            c.rflags = 0x403;
            const auto [value,valid] = result(selector,sentinel,bits);
            check(!p.compare(c).code && c.gpr[R11] == value && c.rflags == (valid ? 0x443 : 0x403),
                  "descriptor m16 source or REX destination");
            ++probes;
        }
        for (bool lock : {false,true}) {
            Bytes block{0x83,0xc3,1};
            if (lock) block.push_back(0xf0);
            block.insert(block.end(),{0x0f,q.opcode,std::uint8_t(q.field | 1),0x31,0xc0});
            p.install(block);
            for (auto engine : {&p.interp,&p.jit}) {
                Cpu c;
                c.rip = code;
                c.gpr[Rax] = sentinel;
                c.gpr[Rcx] = end-1;
                c.gpr[Rbx] = 0x7fffffff;
                bool caught = false;
                try {
                    if (engine == &p.interp) engine->step(c,1);
                    engine->step(c,3);
                } catch (const MemoryFault& e) { caught = !lock && e.address == end && e.access == Read; }
                  catch (const CpuFault& e) { caught = lock && e.address == code+3 && e.code == 0xc000001d; }
                check(caught && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                      c.gpr[Rax] == sentinel && c.gpr[Rcx] == end-1,"descriptor fault precision");
            }
            ++probes;
        }
    }
    const auto counts = p.jit.counters();
    check(counts.jit_instructions-before.jit_instructions == probes && !counts.fallback,
          "descriptor query lost native coverage");
    const auto elapsed = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start);
    std::printf("descriptor probes=%u bytes=%llu fallback=0 time_ms=%.3f\n",probes,
                counts.code_bytes-before.code_bytes,elapsed.count());
}

// Intel SDM Vol. 2 near control transfers. A noncanonical branch target
// raises #GP at the branch. A canonical inaccessible address faults on
// the following instruction fetch, after any stack update has retired.
void target_faults(Pair& p) {
    constexpr Va sp = data+256, sentinel = 0x1122334455667788;
    constexpr Va limit = Va{1} << 47;
    const auto start = std::chrono::steady_clock::now();
    const auto initial = p.jit.counters();
    unsigned probes{};
    struct Target { Va address; bool gp; };
    enum Action { Jump, Call, Return };
    struct Form { Bytes bytes; Action action; bool memory; };
    for (const Form& form : {Form{{0xff,0xe1},Jump,false},Form{{0xff,0xd1},Call,false},
                             Form{{0xff,0x21},Jump,true},Form{{0xff,0x11},Call,true},
                             Form{{0xc3},Return,false},Form{{0xc2,0x10,0x00},Return,false}}) {
        Bytes block{0x83,0xc3,1}; // ADD EBX,1 commits before any trap.
        block.insert(block.end(),form.bytes.begin(),form.bytes.end());
        p.install(block);
        for (const auto [target,gp] : {Target{limit,true},Target{limit*2,true},Target{-limit-1,true},
                                       Target{INT64_MAX,true},Target{Va{1}<<63,true},Target{0,false},
                                       Target{limit-1,false},Target{-limit,false},Target{UINT64_MAX,false}}) {
            for (auto engine : {&p.interp,&p.jit}) {
                auto& memory = engine == &p.interp ? p.reference : p.translated;
                memory.write(sp-8,sentinel);
                memory.write(sp,target);
                const auto generation = memory.generation(sp);
                Cpu c;
                c.rip = code;
                c.gpr[Rsp] = sp;
                c.gpr[Rcx] = form.memory ? sp : target;
                c.gpr[Rbx] = 0x7fffffff;
                const auto before = engine->counters().instructions();
                bool trapped{};
                try {
                    if (engine == &p.interp) engine->step(c,1);
                    engine->step(c,2);
                } catch (const CpuFault& fault) {
                    check(fault.code == 0xc0000005 && fault.address == code+3,"wrong branch #GP");
                    trapped = true;
                }
                check(trapped == gp && c.rip == (gp ? code+3 : target) &&
                      c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                      engine->counters().instructions() == before + (gp ? 1 : 2),"imprecise target fault");
                const bool push = form.action == Call && !gp;
                const auto pop = form.action == Return && !gp ? (form.bytes.size() == 1 ? 8 : 24) : 0;
                check(c.gpr[Rsp] == sp - (push ? 8 : 0) + pop && memory.read<Va>(sp) == target &&
                      memory.read<Va>(sp-8) == (push ? code+block.size() : sentinel) &&
                      (memory.generation(sp) != generation) == push,"branch stack commit");
                if (!gp) {
                    check(execute(*engine,c) == Fault{Execute,target} && c.rip == target &&
                          engine->counters().instructions() == before+2,"canonical target fetch fault");
                }
            }
            ++probes;
        }
    }

    // Reading a branch operand precedes checking its value. A rejected
    // target must not access the stack page or consume its guard.
    p.install({0xff,0x11});
    Cpu c;
    c.gpr[Rcx] = end;
    c.gpr[Rsp] = sp;
    check(p.compare(c) == Fault{Read,end} && c.gpr[Rsp] == sp,"CALL indirect read fault ordering");
    p.install({0xff,0xd1});
    for (auto m : {&p.reference,&p.translated}) m->protect(data,page_size,Read|Write|Guard);
    c.gpr[Rcx] = limit;
    check(p.compare(c) == Fault{0xc0000005,code} && c.gpr[Rsp] == sp,"CALL target before push");
    for (auto m : {&p.reference,&p.translated}) {
        check((m->rights(data) & Guard) != 0,"CALL target consumed stack guard");
        m->protect(data,page_size,Read|Write);
        m->map(limit-page_size,page_size,Read|Write|Execute);
    }
    probes += 2;

    // Reach the canonical boundary with short and near displacements.
    // Jcc, JRCXZ, LOOP and LOOPcc only validate the selected target.
    constexpr Va high = limit-64;
    struct Relative { Bytes bytes; Va count; bool taken; bool loop; };
    for (const Relative& test : {Relative{{0xeb,0x40},2,true,false},
            Relative{{0xe9,0x40,0,0,0},2,true,false},Relative{{0xe8,0x40,0,0,0},2,true,false},
            Relative{{0x70,0x40},2,true,false},Relative{{0x71,0x40},2,false,false},
            Relative{{0xe3,0x40},0,true,false},Relative{{0xe3,0x40},2,false,false},
            Relative{{0x67,0xe3,0x40},0x100000000,true,false},
            Relative{{0xe2,0x40},2,true,true},Relative{{0xe2,0x40},1,false,true},
            Relative{{0xe0,0x40},2,true,true},Relative{{0xe1,0x40},2,false,true},
            Relative{{0x67,0xe2,0x40},0x100000002,true,true},
            Relative{{0x67,0xe2,0x40},0x100000001,false,true}}) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),test.bytes.begin(),test.bytes.end());
        for (auto engine : {&p.interp,&p.jit}) {
            auto& memory = engine == &p.interp ? p.reference : p.translated;
            memory.write(high,block.data(),block.size());
            const auto generation = memory.generation(sp);
            Cpu state;
            state.rip = high;
            state.gpr[Rsp] = sp;
            state.gpr[Rcx] = test.count;
            state.gpr[Rbx] = 0x7fffffff;
            bool trapped{};
            const auto before = engine->counters().instructions();
            try {
                if (engine == &p.interp) engine->step(state,1);
                engine->step(state,2);
            } catch (const CpuFault& fault) {
                check(fault.code == 0xc0000005 && fault.address == high+3,"relative branch #GP");
                trapped = true;
            }
            const auto decremented = test.bytes.front() == 0x67 ? std::uint32_t(test.count-1) : test.count-1;
            check(trapped == test.taken && state.rip == high + (trapped ? 3 : block.size()) &&
                  state.gpr[Rcx] == (test.loop && !trapped ? decremented : test.count) &&
                  state.gpr[Rsp] == sp && memory.generation(sp) == generation && state.rflags == 0x896 &&
                  state.gpr[Rbx] == 0x80000000 && engine->counters().instructions() == before+(trapped ? 1 : 2),
                  "relative branch selected wrong target or committed state on #GP");
        }
        ++probes;
    }
    const auto& stats = p.jit.counters();
    check(stats.jit_blocks-initial.jit_blocks == probes && !stats.fallback,"control transfer fallback");
    std::printf("target probes=%u jit=%llu bytes=%llu fallback=0 %.3f ms\n",probes,
                stats.jit_instructions-initial.jit_instructions,stats.code_bytes-initial.code_bytes,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
}

void control_faults(Pair& p) {
    for (const Bytes& bytes : {Bytes{0xcc},Bytes{0x0f,0x0b},Bytes{0x0f,0x01,0xd0},Bytes{0x0f,0x01,0xd1},
                               Bytes{0xf0,0x0f,0x01,0xd0},Bytes{0xf0,0x01,0xc0},
                               Bytes{0x0f,0x38,0xf0,0xc1},Bytes{0xc4,0xe2,0xec,0xf2,0xc1},
                               Bytes{0xc4,0xe3,0xf3,0xf0,0xc2,0x41},Bytes{0x9c},Bytes{0x9d},Bytes{0xc9},Bytes{0x8f,0x04,0x24}}) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        const auto sp = bytes.front() == 0x9c ? data : bytes.front() == 0x8f ? end-8 : end;
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rax] = 0x11223344;
            cpu.gpr[Rcx] = 1; // XGETBV(1) is unavailable without XGETBV1.
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rsp] = sp;
            cpu.gpr[Rbp] = end;
            const auto before = engine->counters().instructions();
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const CpuFault& e) {
                auto expected = bytes.front() == 0xcc ? 0x80000003u : 0xc000001du;
                if (bytes[0] == 0x0f && bytes[1] == 0x01)
                    expected = bytes[2] == 0xd0 ? 0xc0000005u : 0xc0000096u;
                caught = e.address == code + 3 && e.code == expected;
            } catch (const MemoryFault& e) {
                caught = e.address == (bytes.front() == 0x9c ? data-8 : end);
            }
            check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.gpr[Rax] == 0x11223344 && cpu.gpr[Rsp] == sp && cpu.gpr[Rbp] == end &&
                  engine->counters().instructions() == before + 1, "imprecise control instruction fault");
        }
    }
}

// Intel SDM Vol. 1 §5.1.16 and Vol. 2 flags tables. Expected fields
// come from individual bits, independently of native CLZ/RBIT and shifts.
void count_bits(Pair& p) {
    for (unsigned width : {16,32,64}) for (std::uint8_t op : {0xb8,0xbc,0xbd}) {
        Bytes bytes{0xf3};
        if (width == 16) bytes.push_back(0x66);
        bytes.insert(bytes.end(),{std::uint8_t(width == 64 ? 0x49 : 0x41),0x0f,op,0xc2});
        p.install(bytes);
        for (unsigned i = 0; i < (width == 16 ? 65536u : 1024u); ++i) {
            const Va source = width == 16 ? 0xfedcba9876540000ULL | i :
                i < width ? Va{1} << i : i == width ? 0 : i*0x9e3779b97f4a7c15ULL;
            unsigned pop = 0, leading = width, trailing = width;
            for (unsigned j = 0; j < width; ++j) if ((source >> j) & 1) {
                if (!pop) trailing = j;
                leading = width-1-j;
                ++pop;
            }
            const auto result = op == 0xb8 ? pop : op == 0xbc ? trailing : leading;
            const Va flags = op == 0xb8 ? (pop ? 0 : 64) : (pop ? 0 : 1) | (result ? 0 : 64);
            Cpu cpu;
            cpu.gpr[Rax] = UINT64_MAX;
            cpu.gpr[R10] = source;
            cpu.rflags = 0x8d7;
            check(!p.compare(cpu).code && cpu.gpr[Rax] == ((width == 16 ? ~Va{65535} : 0) | result) &&
                  (cpu.rflags & (op == 0xb8 ? 0x8d5 : 65)) == flags, "POPCNT/TZCNT/LZCNT value or flags");
        }
    }
}

void bit_fields(Pair& p, unsigned width) {
    using Byte = std::uint8_t;
    const Byte w = width == 64 ? 0x80 : 0;
    const Va mask = UINT64_MAX >> (64-width), sign = Va{1} << (width-1);
    constexpr Va pattern = 0x8f0d143912decba5;
    Cpu cpu;
    const auto run = [&](Va src, Va arg, Va value, Va flags, Va defined) {
        cpu.gpr[R10] = src;
        cpu.gpr[R11] = arg;
        cpu.gpr[Rax] = UINT64_MAX;
        cpu.rflags = 0x8d7;
        check(!p.compare(cpu).code && cpu.gpr[Rax] == value && (cpu.rflags & defined) == flags,
              "BMI field selection, shift or flags");
    };
    p.install({0xc4,0xc2,Byte(w|0x20),0xf7,0xc2}); // BEXTR
    for (unsigned start = 0; start < 256; ++start) {
        Va expected = 0;
        for (unsigned n = 0; n < 256; ++n) {
            run(pattern,n << 8 | start,expected,expected ? 0 : 64,0x841);
            if (start+n < width) expected |= ((pattern >> (start+n)) & 1) << n;
        }
    }
    for (Byte operation : {0,1,2,3}) {
        p.install({0xc4,0xc2,Byte(w|0x20|operation),Byte(operation ? 0xf7 : 0xf5),0xc2});
        for (unsigned k = 0; k < 512; ++k) {
            const auto amount = k % width;
            Va expected = 0;
            for (unsigned j = 0; j < width; ++j) {
                const auto bit = operation == 1 ? j-amount : operation ? j+amount : j;
                const bool on = bit < width ? (pattern >> bit) & 1 : operation == 2 && (pattern & sign);
                if (on && (operation || j < (k & 255))) expected |= Va{1} << j;
            }
            const Va flags = ((k & 255) >= width) | (expected ? 0 : 64) | (expected & sign ? 128 : 0);
            run(pattern,k,expected,operation ? 0x8d5 : flags,operation ? 0x8d5 : 0x8c1);
        }
    }
    for (Byte suffix : {0xca,0xd2,0xda}) {
        p.install({0xc4,0xc2,Byte(w|0x78),0xf3,suffix}); // BLSR, BLSMSK, BLSI
        for (unsigned i = 0; i <= width; ++i) {
            const Va bit = i == width ? 0 : Va{1} << i;
            const Va src = bit ? (pattern & mask & -bit) | bit : 0;
            const Va result = suffix == 0xca ? src-bit : suffix == 0xda ? bit : (2*bit-1) & mask;
            const Va carry = suffix == 0xda ? src != 0 : src == 0;
            run(src,0,result,carry | (result ? 0 : 64) | (result & sign ? 128 : 0),0x8c1);
        }
    }
    p.install({0xc4,0xc2,Byte(w|0x20),0xf2,0xc2}); // ANDN
    for (unsigned i = 0; i <= width; ++i) {
        const Va omit = i == width ? mask : (Va{1} << i)-1;
        const Va result = mask-omit;
        run(UINT64_MAX,omit,result,result ? 128 : 64,0x8c1);
    }
    for (Byte imm = 0; ; ++imm) {
        p.install({0xc4,0xc3,Byte(w|0x7b),0xf0,0xc2,imm}); // RORX
        Va expected = 0;
        for (unsigned j = 0; j < width; ++j) expected |= ((pattern >> ((j+imm)%width)) & 1) << j;
        run(pattern,0,expected,0x8d5,0x8d5);
        if (imm == 255) break;
    }
}

void wide_arithmetic(Pair& p, unsigned width) {
    using Byte = std::uint8_t;
    std::mt19937_64 random(0xb1700 + width);
    const Byte w = width == 64 ? 0x80 : 0;
    const Va mask = UINT64_MAX >> (64-width);
    for (Byte operation : {0x22,0x23}) {
        p.install({0xc4,0xc2,Byte(w|operation),0xf5,0xc2}); // PEXT, PDEP
        for (unsigned i = 0; i < 2048; ++i) {
            Cpu cpu;
            cpu.rflags = 0x8d7;
            cpu.gpr[R10] = i == 0 ? 0 : i == 1 ? mask : random();
            cpu.gpr[R11] = random();
            Va expected = 0, rank = 1;
            for (Va selected = cpu.gpr[R10] & mask; selected; selected &= selected-1) {
                const Va bit = selected & -selected;
                if (operation == 0x22) {
                    if (cpu.gpr[R11] & bit) expected |= rank;
                } else if (cpu.gpr[R11] & rank) expected |= bit;
                rank <<= 1;
            }
            check(!p.compare(cpu).code && cpu.gpr[Rax] == expected && cpu.rflags == 0x8d7,
                  "PEXT/PDEP mask rank or clobbered flags");
        }
    }
    p.install({0xc4,0xc2,Byte(w|0x63),0xf6,0xc2}); // MULX
    for (unsigned i = 0; i < 2048; ++i) {
        Cpu cpu;
        cpu.rflags = 0x8d7;
        cpu.gpr[R10] = i == 0 ? 0 : i == 1 ? UINT64_MAX : random();
        cpu.gpr[Rdx] = i == 1 ? UINT64_MAX : random();
        const Va a = cpu.gpr[R10] & mask, b = cpu.gpr[Rdx] & mask;
        // Form the product by summing shifted copies into two limbs.
        Va low = 0, high = 0;
        for (unsigned j = 0; j < width; ++j) if ((a >> j) & 1) {
            const auto before = low;
            low = (low + (b << j)) & mask;
            high += (j ? b >> (width-j) : 0) + (low < before);
        }
        check(!p.compare(cpu).code && cpu.gpr[Rax] == high && cpu.gpr[Rbx] == low && cpu.rflags == 0x8d7,
              "MULX paired product or flags");
    }
    for (Byte prefix : {0x66,0xf3}) {
        p.install({prefix,Byte(w ? 0x49 : 0x41),0x0f,0x38,0xf6,0xc2});
        const Va chain = prefix == 0x66 ? 1 : 0x800;
        for (unsigned i = 0; i < 2048; ++i) {
            Cpu cpu;
            const Va flags = cpu.rflags = 2 | (random() & 0x8d5);
            const Va a = cpu.gpr[Rax] = random() & mask;
            const Va b = cpu.gpr[R10] = i & 1 ? mask-a : random() & mask;
            const Va carry = bool(flags & chain);
            const Va result = (a+b+carry) & mask;
            const bool overflow = b > mask-a || (carry && b == mask-a);
            check(!p.compare(cpu).code && cpu.gpr[Rax] == result &&
                  cpu.rflags == ((flags & ~chain) | (overflow ? chain : 0)), "ADX independent carry chains");
        }
    }
}

void count_profile(Pair& p) {
    // Intel SDM Vol. 1 §5.1.16.1. F3 0F BC executes as BSF on a CPU
    // without BMI1. Its zero-input ZF distinguishes that from TZCNT.
    Cpu cpu;
    p.install({0x0f,0xa2});
    cpu.gpr[Rax] = 7;
    p.compare(cpu);
    const bool bmi1 = cpu.gpr[Rbx] & 8;
    p.install({0xf3,0x0f,0xbc,0xc1});
    cpu.gpr[Rcx] = 0;
    p.compare(cpu);
    check(bmi1 ? cpu.gpr[Rax] == 32 && (cpu.rflags & 65) == 1 : (cpu.rflags & 64) != 0,
          "CPUID.BMI1 disagrees with F3 0F BC zero-input behavior");
}

void bit_matrix(Pair& p) {
    const auto start = std::chrono::steady_clock::now();
    const auto before = p.jit.counters().jit_instructions;
    count_profile(p);
    count_bits(p);
    for (unsigned width : {32,64}) {
        bit_fields(p,width);
        wide_arithmetic(p,width);
    }
    const auto elapsed = std::chrono::steady_clock::now()-start;
    std::printf("bit_matrix_jit=%llu fallback=%llu time_ms=%.3f\n",p.jit.counters().jit_instructions-before,
        p.jit.counters().fallback,std::chrono::duration<double,std::milli>(elapsed).count());
}

void bitops(Pair& p) {
    // All byte streams are from freestanding LLVM MC x86-64 assembly.
    Cpu cpu;
    cpu.gpr[Rcx] = data + 3;
    cpu.rflags = 0x8d7;
    for (auto m : {&p.reference,&p.translated}) m->write<Va>(data+3,0x0123456789abcdef);
    for (auto prefix : {Bytes{0x66},Bytes{},Bytes{0x48}}) {
        Bytes op = prefix;
        op.insert(op.end(),{0x0f,0x38,0xf0,0x01}); // MOVBE load
        p.install(op);
        cpu.gpr[Rax] = UINT64_MAX;
        p.compare(cpu);
        check(cpu.gpr[Rax] == (prefix.empty() ? 0xefcdab89 : prefix[0] == 0x66 ?
              0xffffffffffffefcd : 0xefcdab8967452301) && cpu.rflags == 0x8d7, "MOVBE load width");
        op[op.size()-2] = 0xf1;
        p.install(op);
        for (auto m : {&p.reference,&p.translated}) m->write<Va>(data+3,0x0123456789ab0000);
        p.compare(cpu);
        for (auto m : {&p.reference,&p.translated})
            check(m->read<Va>(data+3) == 0x0123456789abcdef && cpu.rflags == 0x8d7,
                  "MOVBE store must preserve adjacent bytes");
    }
    for (std::uint8_t prefix : {0x66,0xf3}) {
        const Va flag = prefix == 0x66 ? 1 : 0x800;
        p.install({prefix,0x48,0x0f,0x38,0xf6,0xc2});
        cpu.gpr[Rax] = 1;
        cpu.gpr[Rdx] = 2;
        cpu.rflags = 0x8d7;
        p.compare(cpu);
        check(cpu.gpr[Rax] == 4 && cpu.rflags == (0x8d7 ^ flag), "independent carry in");
        cpu.gpr[Rax] = UINT64_MAX;
        p.compare(cpu);
        check(cpu.gpr[Rax] == 1 && cpu.rflags == 0x8d7, "independent carry out");
        p.install({0x83,0xc3,1, prefix,0x0f,0x38,0xf6,0xc2, 0x31,0xc9});
        cpu.rip = code;
        cpu.rflags = 2;
        cpu.gpr[Rbx] = prefix == 0x66 ? UINT32_MAX : INT32_MAX;
        cpu.gpr[Rax] = 0x7777777700000001;
        p.jit.step(cpu,3);
        check(cpu.gpr[Rax] == 4 && cpu.rip == code + 10 && cpu.rflags == 0x46,
              "following XOR cannot kill ADD carry consumed by ADCX/ADOX");
    }
    const auto run = [&](Bytes op, Va cx, Va dx, Va ax, Va flags, Va defined = 0x8d5) {
        p.install(std::move(op));
        cpu.rflags = 0x8d7;
        cpu.gpr[Rax] = UINT64_MAX;
        cpu.gpr[Rcx] = cx;
        cpu.gpr[Rdx] = dx;
        check(!p.compare(cpu).code && cpu.gpr[Rax] == ax && (cpu.rflags & defined) == flags,
              "BMI known-answer result or defined flags");
    };
    run({0xc4,0xe2,0xe8,0xf2,0xc1},0xf3,0xaa,0x51,0,0x8c1); // ANDN
    run({0xc4,0xe2,0xf8,0xf3,0xd9},0,0,0,0x40,0x8c1);       // BLSI
    run({0xc4,0xe2,0xf8,0xf3,0xd1},0,0,UINT64_MAX,0x81,0x8c1); // BLSMSK
    run({0xc4,0xe2,0xf8,0xf3,0xc9},0,0,0,0x41,0x8c1);       // BLSR
    run({0xc4,0xe2,0xf8,0xf3,0xd9},0x28,0,8,1,0x8c1);
    run({0xc4,0xe2,0xf8,0xf3,0xc9},0x28,0,0x20,0,0x8c1);
    cpu.gpr[R12] = Va{1} << 63;
    p.install({0xc4,0xc2,0xa0,0xf3,0xdc});
    p.compare(cpu);
    check(cpu.gpr[R11] == (Va{1} << 63) && (cpu.rflags & 0x8c1) == 0x81, "BLSI high registers");
    for (auto control : {0x0404,0xff3c,0x0001,0x4040}) {
        const auto expected = control == 0x0404 ? 0xa : control == 0xff3c ? 0xc : 0;
        run({0xc4,0xe2,0xf0,0xf7,0xc2},control,0xc0000000000000ab,expected,expected ? 0 : 0x40,0x841);
    }
    run({0xc4,0xe2,0xf0,0xf5,0xc2},0x100,UINT64_MAX,0,0x40,0x8c1); // BZHI low byte
    run({0xc4,0xe2,0xf0,0xf5,0xc2},64,UINT64_MAX,UINT64_MAX,0x81,0x8c1);
    run({0xc4,0xe2,0xf1,0xf7,0xc2},65,0x71,0xe2,0x8d5); // SHLX
    run({0xc4,0xe2,0x73,0xf7,0xc2},33,0x80000000,0x40000000,0x8d5); // SHRX
    run({0xc4,0xe2,0x72,0xf7,0xc2},33,0x80000000,0xc0000000,0x8d5); // SARX
    run({0xc4,0xe3,0xfb,0xf0,0xc2,0x41},0,1,Va{1} << 63,0x8d5); // RORX
    run({0xc4,0xe2,0xea,0xf5,0xc1},0x55,0x51,0xd,0x8d5); // PEXT
    run({0xc4,0xe2,0xeb,0xf5,0xc1},0x55,0xd,0x51,0x8d5); // PDEP
    run({0xc4,0xe2,0xe3,0xf6,0xc1},3,UINT64_MAX,2,0x8d5);
    check(cpu.gpr[Rbx] == UINT64_MAX - 2, "MULX low half");
    run({0xc4,0xe2,0xfb,0xf6,0xc1},3,UINT64_MAX,2,0x8d5); // high wins if destinations alias
    p.install({0xc4,0xe2,0xf3,0xf6,0x11});
    cpu.gpr[Rcx] = data + 3;
    p.compare(cpu);
    check(cpu.gpr[Rcx] == -Va{0x0123456789abcdef} && cpu.gpr[Rdx] == 0x0123456789abcdee,
          "MULX must read both implicit operands before either destination write");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0xb17'5ca1);
    std::vector<Bytes> forms{{0xf6,0xe1},{0xf6,0xe9},{0xf6,0xf1},{0xf6,0xf9},
                             {0xf6,0xed},{0xf6,0xf4},{0x0f,0xc9},{0x49,0x0f,0xcf}};
    for (auto prefix : {Bytes{},Bytes{0x66},Bytes{0x48}}) {
        for (Bytes suffix : {Bytes{0x99},Bytes{0xf7,0xe1},Bytes{0xf7,0xe9},Bytes{0xf7,0xf1},
                             Bytes{0xf7,0xf9},Bytes{0xf7,0xf0},Bytes{0x0f,0xbc,0xc1},Bytes{0x0f,0xbd,0xc1}}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(),suffix.begin(),suffix.end());
            forms.push_back(bytes);
        }
        for (std::uint8_t op : {0xb8,0xbc,0xbd}) {
            auto bytes = prefix;
            bytes.insert(bytes.begin(),0xf3);
            bytes.insert(bytes.end(),{0x0f,op,0xc1});
            forms.push_back(bytes);
        }
    }
    for (Bytes form : {Bytes{0xc4,0xe2,0xe8,0xf2,0xc1},Bytes{0xc4,0xe2,0xf8,0xf3,0xd9},
                       Bytes{0xc4,0xe2,0xf8,0xf3,0xd1},Bytes{0xc4,0xe2,0xf8,0xf3,0xc9},
                       Bytes{0xc4,0xe2,0xf0,0xf7,0xc2},Bytes{0xc4,0xe2,0xf0,0xf5,0xc2},
                       Bytes{0xc4,0xe2,0xf1,0xf7,0xc2},Bytes{0xc4,0xe2,0xf3,0xf7,0xc2},
                       Bytes{0xc4,0xe2,0xf2,0xf7,0xc2},Bytes{0xc4,0xe3,0xfb,0xf0,0xc2,0x41},
                       Bytes{0xc4,0xe2,0xea,0xf5,0xc1},Bytes{0xc4,0xe2,0xeb,0xf5,0xc1},
                       Bytes{0xc4,0xe2,0xe3,0xf6,0xc1},Bytes{0xc4,0xe2,0xfb,0xf6,0xc1}}) {
        forms.push_back(form);
        form[2] &= 0x7f; // VEX.W=0
        forms.push_back(form);
    }
    for (std::uint8_t prefix : {0x66,0xf3}) {
        forms.push_back({prefix,0x0f,0x38,0xf6,0xc2});
        forms.push_back({prefix,0x48,0x0f,0x38,0xf6,0xc2});
    }
    for (std::uint8_t rm : {0xc0,0xc8,0xd0,0xd8}) {
        forms.push_back({0xd2,rm});
        forms.push_back({0xd2,static_cast<std::uint8_t>(rm | 4)}); // AH
        forms.push_back({0x66,0xd3,rm});
        forms.push_back({0xd3,rm});
        forms.push_back({0x49,0xd3,rm}); // R8
    }
    for (std::uint8_t op : {0xa5,0xad}) {
        forms.push_back({0x66,0x0f,op,0xd0});
        forms.push_back({0x0f,op,0xd0});
        forms.push_back({0x4d,0x0f,op,0xd0});
    }
    for (std::uint8_t op : {0xf5,0xf8,0x9e,0x9f}) forms.push_back({op});
    for (std::uint8_t op : {0xe0,0xe1,0xe2,0xe3}) {
        forms.push_back({op,0xfe});
        forms.push_back({0x67,op,0x43});
    }
    for (std::uint8_t rm : {0xe8,0xf0,0xf8}) forms.push_back({0x0f,0xae,rm});
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : forms) {
        p.install(bytes);
        for (unsigned i = 0; i < 512; ++i) {
            Cpu cpu;
            for (auto& r : cpu.gpr) r = random();
            cpu.rflags |= random() & 0x8d5;
            if (i % 3 == 0) cpu.gpr[Rdx] = 0;
            if (i % 3 == 1) cpu.gpr[Rdx] = UINT64_MAX;
            if (i < 64) cpu.gpr[Rcx] = (Va{1} << i) - (i & 1);
            if (i == 64) cpu.gpr[Rcx] = 0;
            if (i == 65) cpu.gpr[Rcx] = UINT64_MAX;
            if (i >= 256) cpu.gpr[Rcx] = i & 255; // exercise every CL value
            p.compare(cpu);
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto& c = p.jit.counters();
    std::printf("seed=0xb175ca1 forms=%zu jit_blocks=%llu retired=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms.size(),c.jit_blocks,c.jit_instructions,c.code_bytes,c.fallback,
        std::chrono::duration<double,std::milli>(elapsed).count());
}

void faults(Pair& p) {
    for (auto op : {Bytes{0x48,0xf7,0xf1}, Bytes{0x48,0xf7,0xf9}, Bytes{0x48,0xf7,0x21},
                    Bytes{0x0f,0xbd,0x01},Bytes{0xf3,0xa4},Bytes{0xf3,0xab},
                    Bytes{0x48,0x0f,0x38,0xf0,0x01},Bytes{0x48,0x0f,0x38,0xf1,0x01},
                    Bytes{0x66,0x48,0x0f,0x38,0xf6,0x01},Bytes{0xf3,0x48,0x0f,0x38,0xf6,0x01},
                    Bytes{0xc4,0xe2,0xf3,0xf6,0x11},Bytes{0xc4,0xe2,0xe8,0xf2,0x01},
                    Bytes{0x48,0xd1,0x19},Bytes{0x0f,0xa4,0x11,1}}) {
        Bytes block{0x83,0xc3,1}; // add ebx,1
        block.insert(block.end(),op.begin(),op.end());
        block.insert(block.end(),{0x31,0xc0}); // xor eax,eax must not suppress the ADD's flags.
        p.install(block);
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.gpr[Rax] = 0x1234;
        cpu.gpr[Rcx] = op.front() == 0xf3 && op.size() == 2 ? 5 : 0;
        cpu.gpr[Rsi] = data;
        cpu.gpr[Rdi] = end;
        const auto before = p.jit.counters().jit_instructions;
        bool caught = false;
        try { p.jit.step(cpu,3); }
        catch (const MemoryFault& e) { caught = e.address == (op.front() == 0xf3 && op.size() == 2 ? end : 0); }
        catch (const CpuFault& e) { caught = e.address == code + 3 && e.code == 0xc0000094; }
        check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
              cpu.gpr[Rax] == 0x1234 && cpu.gpr[Rdi] == end && cpu.gpr[Rsi] == data &&
              p.jit.counters().jit_instructions == before + 1, "imprecise fault after retired ADD");
    }
}

// Intel SDM Vol. 2, REP/REPE/REPZ/REPNE/REPNZ. A page fault restarts
// CMPS/SCAS with the original flags but the remaining count and indices.
void compare_restarts(Pair& p) {
    constexpr auto rw = Read | Write;
    for (auto m : {&p.reference,&p.translated}) {
        m->map(data-page_size,page_size,rw);
        m->map(end,page_size,rw);
    }
    const auto before = p.jit.counters().jit_instructions;
    const auto start = std::chrono::steady_clock::now();
    unsigned forms = 0;
    for (unsigned bytes : {1,2,4,8}) for (bool addr32 : {false,true})
    for (bool backwards : {false,true}) for (bool equal : {false,true})
    for (unsigned site : {0,1,2}) { // SCAS, CMPS destination, CMPS source
        const bool cmps = site != 0;
        const Va high = addr32 ? Va{1} << 36 : 0;
        const Va delta = backwards ? -Va{bytes} : Va{bytes};
        const Va boundary = backwards ? data-bytes : end;
        const Va source = site == 2 ? boundary : data+256;
        const Va target = site == 2 ? data+512 : boundary;
        const Va direction = backwards ? 0x400 : 0;
        Bytes block{0x83,0xc3,1}; // ADD EBX,1 sets AF, PF, SF and OF.
        if (addr32) block.push_back(0x67);
        block.push_back(equal ? 0xf3 : 0xf2);
        if (bytes == 2) block.push_back(0x66);
        if (bytes == 8) block.push_back(0x48);
        block.push_back((cmps ? 0xa6 : 0xae) + (bytes != 1));
        const auto next = code+block.size();
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        ++forms;
        for (auto engine : {&p.interp,&p.jit}) {
            auto& m = engine == &p.interp ? p.reference : p.translated;
            for (Va i = 0; i <= 2; ++i) {
                const Va a = 1, b = equal == (i != 0) ? 1 : 2;
                m.write(source-i*delta,&a,bytes);
                m.write(target-i*delta,&b,bytes);
            }
            m.protect(backwards ? data-page_size : end,page_size,rw | Guard);
            Cpu cpu;
            cpu.rip = code;
            cpu.rflags |= direction;
            cpu.gpr[Rax] = 1;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rcx] = high+4;
            cpu.gpr[Rsi] = high+source-2*delta;
            cpu.gpr[Rdi] = high+target-2*delta;
            const Va saved_si = cpu.gpr[Rsi];
            engine->step(cpu,1);
            engine->step(cpu,1);
            engine->step(cpu,1);
            bool caught = false;
            try { engine->step(cpu,1); }
            catch (const MemoryFault& e) { caught = e.guard && e.address == boundary && e.access == Read; }
            check(caught && cpu.rip == code+3 && cpu.rflags == (0x896 | direction) &&
                  cpu.gpr[Rbx] == 0x80000000 && cpu.gpr[Rcx] == 2 && cpu.gpr[Rdi] == target &&
                  cpu.gpr[Rsi] == (cmps ? source : saved_si), "faulted REP compare restart state");
            engine->step(cpu,1); // The guard is gone. Stop on 1-2 (REPE) or 1-1 (REPNE).
            check(cpu.rip == next && cpu.rflags == ((equal ? 0x97 : 0x46) | direction) &&
                  cpu.gpr[Rcx] == 1 && cpu.gpr[Rdi] == target+delta &&
                  cpu.gpr[Rsi] == (cmps ? source+delta : saved_si), "resumed REP compare result");
            // The final compared lane still sets flags when count reaches
            // zero and the repeat predicate itself remains true.
            cpu.rip = code+3;
            cpu.gpr[Rcx] = 1;
            cpu.gpr[Rsi] = source-delta;
            cpu.gpr[Rdi] = target-delta;
            engine->step(cpu,1);
            check(cpu.rip == next && cpu.gpr[Rcx] == 0 &&
                  cpu.rflags == ((equal ? 0x46 : 0x97) | direction), "REP exhausted count flags");
            cpu.rip = code+3;
            cpu.gpr[Rdi] = UINT64_MAX;
            cpu.rflags = 0x896 | direction;
            engine->step(cpu,1);
            check(cpu.rip == next && cpu.gpr[Rdi] == UINT64_MAX && cpu.rflags == (0x896 | direction),
                  "zero count REP compare changed flags or read guest memory");
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto retired = p.jit.counters().jit_instructions - before;
    check(retired == 6*forms && !p.jit.counters().fallback, "REP compare escaped JIT");
    std::printf("rep_restart_forms=%u retired=%llu fallback=0 time_ms=%.3f\n",forms,retired,
        std::chrono::duration<double,std::milli>(elapsed).count());
}

void strings(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rcx] = 3;
    cpu.gpr[Rdi] = data + 8;
    cpu.gpr[Rax] = 0x1234abcd;
    p.install({0x66,0xf3,0xab}); // REP STOSW, as emitted by MSVC
    for (int i = 0; i < 3; ++i) {
        p.compare(cpu);
        check(cpu.rip == (i == 2 ? code + 3 : code), "REP STOSW restart");
    }
    check(cpu.gpr[Rdi] == data + 14 && p.translated.read<Va>(data+8) == 0xabcdabcdabcd, "STOSW data");
    cpu.gpr[Rsi] = data + 8;
    cpu.gpr[Rdi] = data + 0x20;
    cpu.gpr[Rcx] = 3;
    p.install({0xf3,0xa4}); // REP MOVSB
    for (int i = 0; i < 3; ++i) p.compare(cpu);
    check(p.translated.read<unsigned>(data+0x20) == 0xcdabcd, "MOVSB bytes");
    p.install({0xf3,0xa6}); // REPE CMPSB
    cpu.gpr[Rcx] = 10;
    cpu.gpr[Rsi] = data + 8;
    cpu.gpr[Rdi] = data + 0x20;
    for (int i = 0; i < 4; ++i) p.compare(cpu);
    check(cpu.gpr[Rcx] == 6 && cpu.rip == code + 2 && !(cpu.rflags & 64), "REPE short-circuit");
    p.install({0xf2,0xae}); // REPNE SCASB in reverse
    cpu.rflags |= 0x400;
    cpu.gpr[Rax] = 0xab;
    cpu.gpr[Rcx] = 6;
    cpu.gpr[Rdi] = data + 0x22;
    p.compare(cpu);
    p.compare(cpu);
    check(cpu.rip == code + 2 && cpu.gpr[Rcx] == 4 && cpu.gpr[Rdi] == data + 0x20 && (cpu.rflags & 64),
          "backward REPNE SCASB");
    p.install({0x67,0xad}); // LODSD with ESI
    cpu.gpr[Rsi] = (Va{1} << 36) + data + 8;
    p.compare(cpu);
    check(cpu.gpr[Rsi] == data + 4 && cpu.gpr[Rax] == 0xabcdabcd, "32-bit index update");
    cpu.gpr[Rcx] = 0;
    cpu.gpr[Rdi] = UINT64_MAX;
    p.install({0xf3,0x48,0xab});
    p.compare(cpu);
    check(cpu.rip == code + 3 && cpu.gpr[Rdi] == UINT64_MAX, "zero REP count touched guest memory");
    cpu.gpr[Rcx] = 2;
    cpu.gpr[Rdi] = end - 4;
    check(p.compare(cpu) == Fault{Write,end} && cpu.gpr[Rcx] == 2 && cpu.gpr[Rdi] == end - 4,
          "faulting REP touched indices");
}

} // namespace

int main() try {
    Pair pair;
    privilege_matrix(pair);
    descriptor_queries(pair);
    known(pair);
    shifts(pair);
    prefetch(pair);
    control(pair);
    control_faults(pair);
    target_faults(pair);
    bitops(pair);
    randomized(pair);
    strings(pair);
    faults(pair);
    compare_restarts(pair);
    bit_matrix(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"integer JIT: %s\n",e.what());
    return 1;
}
