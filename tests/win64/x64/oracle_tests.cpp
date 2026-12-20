#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <thread>

using namespace transmute::win64;

namespace {

using Bytes = std::initializer_list<std::uint8_t>;
constexpr Va code = 0x10000;
constexpr Va data = 0x20000;
constexpr Va status = 0x8d5; // OF SF ZF AF PF CF

void require(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

void flags(const Cpu& cpu, Va expected, Va mask = status) {
    if ((cpu.rflags & mask) != expected || !(cpu.rflags & 2)) {
        std::fprintf(stderr, "expected flags %#llx mask %#llx got %#llx\n", expected, mask, cpu.rflags);
        throw std::runtime_error("incorrect arithmetic flags");
    }
}

struct Test {
    Cpu cpu;
    Memory memory;

    Test() {
        memory.map(code, page_size, Read | Write | Execute);
        memory.map(data, page_size, Read | Write);
        cpu.gpr[Rsp] = data + 0x800;
    }

    Decoded instruction(Bytes bytes) {
        memory.write(code, bytes.begin(), bytes.size());
        cpu.rip = code;
        const auto d = decode(memory, code);
        require(d.next == code + bytes.size(), "wrong instruction length");
        return d;
    }

    void run(Bytes bytes) {
        const auto d = instruction(bytes);
        interpret(cpu, memory, d);
    }

    void fault(Bytes bytes, Va expected) {
        try {
            run(bytes);
        } catch (const CpuFault& fault) {
            require(fault.code == expected && fault.address == code && cpu.rip == code,
                    "incorrect CPU fault or RIP advanced");
            return;
        }
        throw std::runtime_error("missing CPU fault");
    }

    void inaccessible(Bytes bytes, Va where, unsigned access) {
        try {
            run(bytes);
        } catch (const MemoryFault& fault) {
            require(fault.access == access && fault.address == where && cpu.rip == code,
                    "incorrect memory fault or RIP advanced");
            return;
        }
        throw std::runtime_error("missing memory fault");
    }
};

// Exhaustive 8-bit truth table. Compute each flag independently from
// integer ranges and digit carries without reusing the interpreter formulas.
void exhaustive_alu() {
    Test t;
    unsigned cases = 0;
    const auto start = std::chrono::steady_clock::now();
    for (std::uint8_t op : {0x00, 0x10, 0x18, 0x28}) { // add/adc/sbb/sub al,cl
        const auto d = t.instruction({op, 0xc8});
        const bool sub = op == 0x18 || op == 0x28;
        const int direction = sub ? -1 : 1;
        const auto signed8 = [](int v) { return v >= 128 ? v - 256 : v; };
        for (int lhs = 0; lhs < 256; ++lhs) {
            for (int rhs = 0; rhs < 256; ++rhs) {
                for (int carry = 0; carry <= 1; ++carry) {
                    const auto input = (op == 0x10 || op == 0x18) ? carry : 0;
                    const auto exact = lhs + direction * (rhs + input);
                    const auto sum = signed8(lhs) + direction * (signed8(rhs) + input);
                    const auto nibble = (lhs % 16) + direction * (rhs % 16 + input);
                    const unsigned value = exact & 255;
                    unsigned parity = 1;
                    for (auto v = value; v; v >>= 1) parity ^= v & 1;
                    const unsigned expected =
                        (exact < 0 || exact > 255) | parity * 4 | (nibble < 0 || nibble > 15) * 16 |
                        (value == 0) * 64 | (value & 128) | (sum < -128 || sum > 127) * 2048;
                    t.cpu.gpr[Rax] = 0x12345600u + lhs;
                    t.cpu.gpr[Rcx] = rhs;
                    t.cpu.rflags = 0x602 + carry;
                    t.cpu.rip = code;
                    interpret(t.cpu, t.memory, d);
                    require(t.cpu.gpr[Rax] == 0x12345600u + value && t.cpu.gpr[Rcx] == Va(rhs) &&
                            t.cpu.rflags == (0x602 | expected) && t.cpu.rip == code + 2, "exhaustive ALU");
                    ++cases;
                }
            }
        }
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::printf("x64 oracle verified %u ALU cases in %.3f ms\n", cases,
                std::chrono::duration<double, std::milli>(elapsed).count());
}

void arithmetic() {
    Test t;
    auto& cpu = t.cpu;
    cpu.gpr[Rax] = 0x555555557fffffff;
    t.run({0x83,0xc0,0x01}); // add eax,1
    require(cpu.gpr[Rax] == 0x80000000 && cpu.rip == code + 3, "add eax did not zero extend");
    flags(cpu, 0x894);
    cpu.gpr[Rax] = UINT64_MAX;
    t.run({0x48,0x83,0xc0,0x01}); // add rax,1
    require(!cpu.gpr[Rax], "add rax overflow");
    flags(cpu, 0x55);
    t.run({0x48,0x83,0xd8,0x00}); // sbb rax,0
    require(cpu.gpr[Rax] == UINT64_MAX, "sbb borrow");
    flags(cpu, 0x95);
    t.run({0x48,0xff,0xc0}); // inc rax
    require(!cpu.gpr[Rax], "inc rax");
    flags(cpu, 0x55);
    t.run({0x48,0x83,0xd0,0xff}); // adc rax,-1
    require(cpu.gpr[Rax] == 0, "adc sign extension and carry");
    flags(cpu, 0x55);
    cpu.gpr[Rax] = 0x8000000000000000;
    t.run({0x48,0xf7,0xd8}); // neg rax
    flags(cpu, 0x885);
    t.run({0x48,0x6b,0xc8,0xff}); // imul rcx,rax,-1
    require(cpu.gpr[Rcx] == 0x8000000000000000, "three operand imul");
    flags(cpu, 0x801, 0x801);
    cpu.gpr[Rax] = UINT64_MAX;
    cpu.gpr[Rcx] = 3;
    t.run({0x48,0xf7,0xe1}); // mul rcx
    require(cpu.gpr[Rdx] == 2 && cpu.gpr[Rax] == UINT64_MAX - 2, "128-bit product");
    flags(cpu, 0x801, 0x801);
    t.run({0x48,0xf7,0xf1}); // div rcx
    require(cpu.gpr[Rax] == UINT64_MAX && !cpu.gpr[Rdx], "128-bit dividend");
    cpu.gpr[Rax] = -Va{17};
    t.run({0x48,0x99}); // cqo
    t.run({0x48,0xf7,0xf9}); // idiv rcx
    require(cpu.gpr[Rax] == -Va{5} && cpu.gpr[Rdx] == -Va{2}, "signed rounding and remainder");
    cpu.gpr[Rax] = 0x8000000000000000;
    cpu.gpr[Rcx] = UINT64_MAX;
    t.run({0x48,0x99}); // cqo
    t.fault({0x48,0xf7,0xf9}, 0xc0000094);
    require(cpu.gpr[Rax] == 0x8000000000000000 && cpu.gpr[Rdx] == UINT64_MAX, "idiv mutated on overflow");
    cpu.gpr[Rcx] = 0;
    t.fault({0x48,0xf7,0xf1}, 0xc0000094);
    t.fault({0x0f,0x0b}, 0xc000001d);
    t.fault({0xcc}, 0x80000003);
}

void shifts_and_branches() {
    Test t;
    auto& cpu = t.cpu;
    cpu.gpr[Rax] = 0x8000000000000001;
    cpu.gpr[Rcx] = 64;
    cpu.rflags = 0x8d7;
    t.run({0x48,0xd3,0xe0}); // shl rax,cl
    require(cpu.gpr[Rax] == 0x8000000000000001, "64-bit shift masking");
    flags(cpu, status);
    cpu.gpr[Rcx] = 65;
    t.run({0x48,0xd3,0xe0});
    require(cpu.gpr[Rax] == 2, "shl count=65");
    flags(cpu, 0x801, 0x8c5);
    t.run({0x48,0xd1,0xd8}); // rcr rax,1
    require(cpu.gpr[Rax] == 0x8000000000000001, "rcr through carry");
    flags(cpu, 0x800, 0x801);
    t.run({0x48,0xd1,0xf8}); // sar rax,1
    require(cpu.gpr[Rax] == 0xc000000000000000, "sar sign extension");
    flags(cpu, 0x85, 0x8c5);
    t.run({0xc1,0xe8,0x20}); // shr eax,32
    require(cpu.gpr[Rax] == 0, "32-bit shift masking and zero extension");
    flags(cpu, 0x85, 0x8c5);
    t.run({0xb0,0x81});
    t.run({0xc0,0xc0,0x08}); // rol al,8
    require(cpu.gpr[Rax] == 0x81 && (cpu.rflags & 1), "rol width still computes carry");
    t.run({0xd0,0xc8}); // ror al,1
    require(cpu.gpr[Rax] == 0xc0, "ror al,1");
    flags(cpu, 1, 0x801);
    cpu.gpr[Rax] = 0x80000000;
    t.run({0x83,0xf8,0x01}); // cmp eax,1
    t.run({0x7c,0xfe}); // jl -2
    require(cpu.rip == code, "signed branch must use SF != OF");
    t.run({0x0f,0x82,0x12,0,0,0}); // jb +18
    require(cpu.rip == code + 6, "unsigned branch must use CF");
    t.run({0x0f,0x9d,0xc1}); // setge cl
    require((cpu.gpr[Rcx] & 255) == 0, "signed setcc");
    cpu.gpr[Rcx] = 0x1111222233334444;
    t.run({0x0f,0x4c,0xc1}); // cmovl eax,ecx
    require(cpu.gpr[Rax] == 0x33334444, "cmov signed condition");
    t.inaccessible({0x0f,0x42,0x01}, cpu.gpr[Rcx], Read);
}

void addresses() {
    Test t;
    auto& cpu = t.cpu;
    cpu.gpr[Rax] = 0x1234567887654321;
    t.run({0xb4,0xab}); // mov ah,0xab
    require(cpu.gpr[Rax] == 0x123456788765ab21, "high byte register");
    t.run({0x40,0xb4,0x67}); // mov spl,0x67
    require(cpu.gpr[Rsp] == data + 0x867 && cpu.gpr[Rax] == 0x123456788765ab21, "REX byte registers");
    t.run({0x66,0xb8,0x81,0x80});
    require(cpu.gpr[Rax] == 0x1234567887658081, "16-bit merge");
    t.run({0x4c,0x0f,0xbf,0xc0}); // movsx r8,ax
    require(cpu.gpr[R8] == 0xffffffffffff8081, "movsx r8,ax");
    cpu.gpr[R12] = 0x100000005;
    cpu.gpr[R13] = data;
    t.run({0x67,0x4f,0x8d,0x44,0xa5,0xf8}); // lea r8,[r13d+r12d*4-8]
    require(cpu.gpr[R8] == data + 12, "SIB index=r12d, displacement and address truncation");
    cpu.gs_base = data;
    t.memory.write<Va>(data + 0x30, 0x123456789abcu);
    t.run({0x65,0x48,0x8b,0x04,0x25,0x30,0,0,0}); // mov rax,gs:[0x30]
    require(cpu.gpr[Rax] == 0x123456789abcu, "synthetic GS base");
    t.run({0x65,0x48,0x8d,0x04,0x25,0x30,0,0,0});
    require(cpu.gpr[Rax] == 0x30, "LEA ignores GS");
    t.run({0xc7,0x05,0xfe,0xff,0x00,0x00,0x44,0x33,0x22,0x11});
    require(t.memory.read<unsigned>(data + 8) == 0x11223344, "RIP-relative immediate store");
    cpu.gpr[Rsp] = data + 0x900;
    t.run({0xe8,0xf0,0xff,0xff,0xff}); // call rel32
    require(cpu.rip == code - 11 && cpu.gpr[Rsp] == data + 0x8f8 &&
            t.memory.read<Va>(cpu.gpr[Rsp]) == code + 5, "call return slot");
    t.run({0xc2,0x20,0x00}); // ret 32
    require(cpu.rip == code + 5 && cpu.gpr[Rsp] == data + 0x920, "callee stack adjustment");
    t.run({0x6a,0xff}); // push -1
    t.run({0x8f,0x04,0x24}); // pop [rsp]
    require(t.memory.read<Va>(data + 0x920) == UINT64_MAX && cpu.gpr[Rsp] == data + 0x920,
            "POP must calculate memory address after incrementing RSP");
}

void faults_and_strings() {
    Test t;
    auto& cpu = t.cpu;
    const Va edge = data + page_size;
    cpu.gpr[Rcx] = edge - 2;
    cpu.gpr[Rax] = 0xabcdef;
    t.memory.write<std::uint16_t>(edge - 2, 0x1234);
    t.inaccessible({0x48,0x89,0x01}, edge, Write);
    require(t.memory.read<std::uint16_t>(edge - 2) == 0x1234, "partial faulting store");
    t.inaccessible({0x48,0x8b,0x01}, edge, Read);
    require(cpu.gpr[Rax] == 0xabcdef, "faulting load changed destination");
    cpu.gpr[Rsp] = data;
    t.inaccessible({0x50}, data - 8, Write);
    require(cpu.gpr[Rsp] == data, "faulting PUSH changed RSP");
    t.memory.map(edge, page_size, Read | Write);
    t.run({0x48,0x89,0x01});
    require(t.memory.read<Va>(edge - 2) == 0xabcdef, "cross-page unaligned write");
    t.memory.protect(edge, page_size, Read);
    cpu.rflags = 0x8d7;
    t.inaccessible({0x48,0x83,0x01,0x01}, edge, Write);
    flags(cpu, status);
    require(t.memory.read<Va>(edge - 2) == 0xabcdef, "cross-page arithmetic fault");
    cpu.gpr[Rsi] = edge - 2;
    cpu.gpr[Rdi] = data;
    cpu.gpr[Rcx] = 3;
    const auto copy = t.instruction({0xf3,0xa4}); // rep movsb
    for (unsigned i = 0; i < 3; ++i) {
        interpret(cpu, t.memory, copy);
        require(cpu.rip == (i == 2 ? code + 2 : code) && cpu.gpr[Rcx] == 2 - i, "restartable REP MOVSB");
    }
    require(t.memory.read<unsigned>(data) == 0xabcdef && cpu.gpr[Rdi] == data + 3, "REP MOVSB data");
    t.memory.write<std::uint8_t>(code + page_size - 1, 0xc3);
    const auto last = decode(t.memory, code + page_size - 1);
    require(last.op == Op::Ret && last.next == code + page_size, "decode read past page boundary");
    t.memory.write<std::uint8_t>(code + page_size - 1, 0x48);
    bool fetch_fault = false;
    try { decode(t.memory, code + page_size - 1); }
    catch (const MemoryFault& e) { fetch_fault = e.address == code + page_size && e.access == Execute; }
    require(fetch_fault, "truncated instruction did not fault on fetch");
    std::array<std::uint8_t,16> long_nop;
    long_nop.fill(0x66);
    long_nop.back() = 0x90;
    t.memory.write(code, long_nop);
    require(decode(t.memory, code + 1).next == code + 16, "valid 15-byte NOP");
    bool rejected = false;
    try { decode(t.memory, code); }
    catch (const CpuFault& fault) { rejected = fault.code == 0xc0000005 && fault.address == code; }
    require(rejected, "overlong x64 instruction must raise #GP at its first byte");
}

void atomics() {
    Test t;
    auto& cpu = t.cpu;
    cpu.gpr[Rcx] = data;
    cpu.gpr[Rax] = 9;
    cpu.gpr[Rdx] = 42;
    t.memory.write<unsigned>(data, 10);
    t.run({0xf0,0x0f,0xb1,0x11}); // lock cmpxchg [rcx],edx
    require(t.memory.read<unsigned>(data) == 10 && cpu.gpr[Rax] == 10, "failed CMPXCHG");
    flags(cpu, 1, 0x41);
    t.run({0xf0,0x0f,0xb1,0x11});
    require(t.memory.read<unsigned>(data) == 42 && cpu.gpr[Rax] == 10, "successful CMPXCHG");
    flags(cpu, 0x40, 0x41);
    cpu.gpr[Rcx] = data + 4;
    cpu.gpr[Rdx] = UINT64_MAX;
    t.run({0xf0,0x0f,0xab,0x11}); // lock bts [rcx],edx
    require(t.memory.read<unsigned>(data) == 0x8000002a, "negative bit string index");
    t.memory.write<unsigned>(data, 0);
    const auto inc = t.instruction({0xf0,0xff,0x01});
    auto worker = [&] {
        Cpu state{};
        state.gpr[Rcx] = data;
        for (unsigned n = 0; n < 4096; ++n) {
            state.rip = code;
            interpret(state, t.memory, inc);
        }
    };
    std::thread thread(worker);
    worker();
    thread.join();
    require(t.memory.read<unsigned>(data) == 8192, "lost LOCK INC update");
}

} // namespace

int main() try {
    exhaustive_alu();
    arithmetic();
    shifts_and_branches();
    addresses();
    faults_and_strings();
    atomics();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "oracle: %s\n", e.what());
    return 1;
}
