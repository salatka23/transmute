#include "win64/engine.hpp"
#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/block.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {
using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
constexpr Va code = 0x20000, end = 0x30000 + page_size, cell = end - 8;
constexpr Va sentinel = 0x89abcdef76543210;

Va mask(unsigned bits) { return UINT64_MAX >> (64 - bits); }

// Use signed mathematical bounds and separate unsigned nibble operations.
// This calculation knows nothing about NZCV or either engine's flag formulas.
Va evaluate(Op op, unsigned bits, Va a, Va b, Va& flags) {
    const Va last = mask(bits), sign = Va{1} << (bits - 1);
    a &= last;
    b &= last;
    const bool unary = op == Op::Inc || op == Op::Dec;
    if (unary) b = 1;
    const bool plus = op == Op::Add || op == Op::Inc;
    Va result, next = flags & ~Va{0x8d5};
    switch (op) {
    case Op::And: case Op::Test: result = a & b; break;
    case Op::Or: result = a | b; break;
    case Op::Xor: result = a ^ b; break;
    case Op::Add: case Op::Sub: case Op::Cmp: case Op::Inc: case Op::Dec: {
        result = (plus ? a + b : a - b) & last;
        const auto signed_value = [&](Va x) -> __int128_t {
            return x < sign ? __int128_t{x} : __int128_t{x} - (__int128_t{1} << bits);
        };
        const auto full = signed_value(a) + (plus ? signed_value(b) : -signed_value(b));
        if (full < -__int128_t{sign} || full >= sign) next |= 0x800;
        if (unary) next |= flags & 1;
        else if (plus ? a > last - b : a < b) next |= 1;
        if (plus ? (a & 15) + (b & 15) >= 16 : (a & 15) < (b & 15)) next |= 16;
        break;
    }
    default: throw std::logic_error("unexpected status operation");
    }
    bool even = true;
    for (unsigned bit = 1; bit < 256; bit *= 2) if (result & bit) even = !even;
    flags = next | (even ? 4 : 0) | (result ? 0 : 64) | (result >= sign ? 128 : 0);
    return result;
}

Cpu initial(Va a, Va b, Va flags) {
    Cpu cpu;
    cpu.rip = code;
    cpu.rflags = flags;
    for (unsigned i = 0; i < 16; ++i) cpu.gpr[i] = sentinel + i;
    cpu.gpr[Rax] = a;
    cpu.gpr[Rcx] = b;
    cpu.gpr[Rdx] = cell;
    cpu.gs_base = 0x12340000;
    cpu.fs_base = 0x56780000;
    cpu.mxcsr = 0x3f80;
    cpu.tsc_aux = 42;
    std::memset(cpu.xmm,0x5a,sizeof(cpu.xmm));
    std::memset(cpu.ymm_hi,0xa5,sizeof(cpu.ymm_hi));
    cpu.x87.ip = 0xcafe;
    return cpu;
}

bool same(const Cpu& a, const Cpu& b) {
    return a.rflags == b.rflags && a.rip == b.rip &&
        std::equal(std::begin(a.gpr),std::end(a.gpr),std::begin(b.gpr)) &&
        a.gs_base == b.gs_base && a.fs_base == b.fs_base && a.mxcsr == b.mxcsr &&
        a.tsc_aux == b.tsc_aux && a.x87 == b.x87 &&
        !std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) && !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi));
}

struct Cell {
    Va before{sentinel}, after{sentinel};
};

struct Suite {
    Memory memory;
    Engine interp{memory,Mode::Interpreter}, jit{memory,Mode::Jit};
    unsigned cases{}, faults{};
    Bytes bytes;

    Suite() {
        memory.map(code,page_size,Read|Write|Execute);
        memory.map(end-page_size,page_size,Read|Write);
    }

    std::vector<std::uint32_t> install(const Bytes& instruction, unsigned allowed_calls = 0) {
        bytes = instruction;
        memory.write(code,bytes.data(),bytes.size());
        std::vector<Decoded> block;
        for (Va pc = code; pc < code + bytes.size(); pc = block.back().next)
            block.push_back(decode(memory,pc));
        if (block.back().next != code + bytes.size()) throw std::logic_error("instruction length");
        // No call for register/immediate forms. Memory forms can still call
        // their checked load, store or atomic primitive.
        auto words = jit::lower(block);
        for (auto w : words) {
            if ((w & 0xfffffc1f) != 0xd63f0000 && (w & 0xfc000000) != 0x94000000) continue;
            if (!allowed_calls) throw std::runtime_error("unexpected status helper call");
            --allowed_calls;
        }
        return words;
    }

    void verify(const Cpu& input, const Cpu& expected, Cell word = {}, unsigned fault = 0,
                unsigned count = 1) {
        for (auto* engine : {&interp,&jit}) {
            memory.write(cell,word.before);
            auto cpu = input;
            const auto before = engine->counters().instructions();
            unsigned access{};
            Va at{};
            try {
                if (engine == &jit) engine->step(cpu,count);
                else for (unsigned i = 0; i < count; ++i) engine->step(cpu,1);
            } catch (const MemoryFault& f) {
                access = f.access;
                at = f.address;
            }
            if (!same(cpu,expected) || memory.read<Va>(cell) != word.after ||
                access != fault || at != (fault ? end : 0) ||
                engine->counters().instructions() != before + count - (fault ? 1 : 0)) {
                std::fprintf(stderr,"%s",engine == &jit ? "jit" : "interp");
                for (auto b : bytes) std::fprintf(stderr," %02x",b);
                std::fprintf(stderr," a=%#llx b=%#llx in=%#llx flags=%#llx/%#llx rip=%#llx/%#llx fault=%u/%u\n",
                    input.gpr[Rax],input.gpr[Rcx],input.rflags,cpu.rflags,expected.rflags,
                    cpu.rip,expected.rip,access,fault);
                throw std::runtime_error("status, CPU, memory, fault or retirement mismatch");
            }
        }
        ++cases;
        if (fault) ++faults;
    }

    void run(Op op, Byte opcode, unsigned bits) {
        const bool unary = op == Op::Inc || op == Op::Dec;
        const bool write = op != Op::Cmp && op != Op::Test;
        auto encode = [&](Byte rm) {
            Bytes ins;
            if (bits == 16) ins.push_back(0x66);
            if (bits == 64) ins.push_back(0x48);
            ins.push_back(static_cast<Byte>(opcode + (bits != 8)));
            ins.push_back(static_cast<Byte>(rm | (op == Op::Inc ? 0 : 8)));
            return ins;
        };
        const Va sign = Va{1} << (bits - 1), last = mask(bits);
        const Va edges[]{0,1,2,7,15,16,17,sign-1,sign,sign+1,last-1,last,sentinel};
        // Exercise AH with CL, then AX/EAX/RAX with the matching CX width.
        const unsigned shift = bits == 8 ? 8 : 0;
        install(encode(bits == 8 ? 0xc4 : 0xc0));
        auto check = [&](Va a, Va b, Va flags) {
            const Va reg = (sentinel & ~(last << shift)) | ((a & last) << shift);
            const auto in = initial(reg,b,flags);
            auto out = in;
            const auto value = evaluate(op,bits,a,b,out.rflags);
            out.rip += bytes.size();
            if (write) out.gpr[Rax] = bits >= 32 ? value : (reg & ~(last << shift)) | (value << shift);
            verify(in,out);
        };
        for (Va flags : {Va{2},Va{0xa55ac3d700250fff}}) {
            for (auto a : edges) {
                if (unary) check(a,0,flags);
                else for (auto b : edges) check(a,b,flags);
            }
            // Every low byte with nonzero upper bits, including parity of zero.
            for (unsigned i = 0; i < 256; ++i)
                check((sentinel & ~Va{255}) | i,op == Op::And || op == Op::Test ? last : 0,flags);
        }

        // Overwrite [rdx] only after the entire operand is accessible.
        auto ins = encode(2);
        for (bool locked : {false,true}) {
            if (locked && !write) continue;
            if (locked) ins.insert(ins.begin(),0xf0);
            install(ins,locked || !write ? 1 : 2);
            for (auto a : {last,sign-1,sign}) {
                const auto word = (sentinel & ~last) | a;
                auto in = initial(sentinel,1,0x250fd7);
                auto out = in;
                const auto value = evaluate(op,bits,a,1,out.rflags);
                out.rip += bytes.size();
                verify(in,out,{word,write ? (word & ~last) | value : word});
                in.gpr[Rdx] = end - bits / 16; // split for all but the byte form
                verify(in,in,{word,word},write ? Write : Read);
            }
        }
    }

    void known() {
        // Literal outcomes also cover callers that pass nonstandard operands
        // to update_flags, and a carry-dependent operation on the generic path.
        auto answer = [&](Bytes ins, Va a, Va b, Va result, Va flags, unsigned calls = 0) {
            install(ins,calls);
            const auto in = initial(a,b,0x8d7);
            auto out = in;
            out.rip += bytes.size();
            out.gpr[Rax] = result;
            out.rflags = flags;
            verify(in,out);
        };
        answer({0x04,1},0x127f,0,0x1280,0x892); // ADD AL,1
        answer({0x66,0x29,0xc8},0x12340000,1,0x1234ffff,0x97); // SUB AX,CX
        answer({0x48,0x83,0xf8,1},Va{1}<<63,0,Va{1}<<63,0x816); // CMP RAX,1
        answer({0x48,0x83,0xc0,0xff},Va{1}<<63,0,(Va{1}<<63)-1,0x807); // ADD RAX,-1
        answer({0x85,0xc0},0x80000000,0,0x80000000,0x86); // TEST EAX,EAX
        answer({0x20,0xc8},0x12,0xc0,0,0x46); // AND AL,CL
        answer({0x66,0x09,0xc8},0x8000,0x81,0x8081,0x86); // OR AX,CX
        answer({0x31,0xc0},sentinel,0,0,0x46); // XOR EAX,EAX
        answer({0xfe,0xc0},0x12ff,0,0x1200,0x57); // INC AL
        answer({0x66,0xff,0xc8},0x8000,0,0x7fff,0x817); // DEC AX
        answer({0x0f,0xb1,0xd9},0x80000000,1,1,0x816); // CMPXCHG ECX,EBX
        answer({0x14,0xff},0,0,0,0x57,1); // ADC AL,-1

        install({0x0f,0xc1,0xc8}); // XADD EAX,ECX
        auto out = initial(0,0xffffffff,0x57);
        out.rip += bytes.size();
        verify(initial(0xffffffff,1,2),out);

        install({0xf3,0xa6},2); // REPE CMPSB, first mismatch ends the comparison
        auto in = initial(0,2,2);
        in.gpr[Rsi] = cell;
        in.gpr[Rdi] = cell+1;
        out = in;
        ++out.gpr[Rsi];
        ++out.gpr[Rdi];
        --out.gpr[Rcx];
        out.rflags = 0x812;
        out.rip += bytes.size();
        verify(in,out,{0x0180,0x0180});

        install({0x83,0xc0,1,0xff,0xc1,0x0f,0x92,0xc2}); // ADD EAX,1 / INC ECX / SETC DL
        out = initial(0,0x80000000,0x897);
        out.gpr[Rdx] = (cell & ~Va{255}) | 1;
        out.rip += bytes.size();
        verify(initial(0xffffffff,0x7fffffff,2),out,{},0,3);
    }

    void restart() {
        const auto words = install({0x3c,1,0xff,0x02},2); // CMP AL,1 / INC dword [RDX]
        auto in = initial(0,0,2);
        auto out = in;
        out.rip += 2;
        out.rflags = 0x97;
        in.gpr[Rdx] = out.gpr[Rdx] = end-1;
        verify(in,out,{},Write,2);

        // A normal permission error already trips read_for_update. Fail the
        // subsequent store itself to check that INC still hasn't committed.
        in.gpr[Rdx] = out.gpr[Rdx] = cell;
        auto cpu = in;
        JitArena arena(65536);
        auto entry = std::bit_cast<jit::Entry>(arena.publish(words));
        std::exception_ptr error;
        auto frame = jit::frame(memory,error,1);
        frame.store = [](jit::Frame* f, Va, Va, unsigned) { f->failed = 1; };
        // Route the store through the checked helper instead of inline flat access.
        frame.flat_table = Memory::checked().table;
        if (entry(&cpu,&frame) != 1 || !frame.failed || !same(cpu,out) || memory.read<Va>(cell) != sentinel)
            throw std::runtime_error("late store fault changed architectural state");
        out.rip += 2;
        out.rflags = 7; // CF from CMP and even parity of 0x11
        verify(in,out,{sentinel,sentinel+1},0,2);
    }
};
} // namespace

int main() try {
    Suite suite;
    constexpr struct { Op op; Byte opcode; } forms[]{
        {Op::Add,0x00},{Op::Sub,0x28},{Op::Cmp,0x38},{Op::Test,0x84},{Op::And,0x20},
        {Op::Or,0x08},{Op::Xor,0x30},{Op::Inc,0xfe},{Op::Dec,0xfe}};
    for (auto [op,opcode] : forms)
        for (unsigned bits : {8,16,32,64}) suite.run(op,opcode,bits);
    suite.known();
    suite.restart();
    const auto& c = suite.jit.counters();
    if (c.fallback || c.interpreted || c.jit_blocks != suite.cases)
        throw std::runtime_error("unexpected status fallback or block count");
    std::printf("status cases=%u faults=%u jit=%llu fallback=%llu code=%llu\n",
        suite.cases,suite.faults,c.jit_instructions,c.fallback,c.code_bytes);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"status: %s\n",e.what());
    return 1;
}
