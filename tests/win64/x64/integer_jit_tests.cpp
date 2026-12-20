#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <random>
#include <stdexcept>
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
                    Bytes{0x0f,0xbd,0x01},Bytes{0xf3,0xa4},Bytes{0xf3,0xab}}) {
        Bytes block{0x83,0xc3,1}; // add ebx,1
        block.insert(block.end(),op.begin(),op.end());
        block.insert(block.end(),{0x31,0xc0}); // xor eax,eax must not suppress the ADD's flags.
        p.install(block);
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.gpr[Rax] = 0x1234;
        cpu.gpr[Rcx] = op.front() == 0xf3 ? 5 : 0;
        cpu.gpr[Rsi] = data;
        cpu.gpr[Rdi] = end;
        const auto before = p.jit.counters().jit_instructions;
        bool caught = false;
        try { p.jit.step(cpu,3); }
        catch (const MemoryFault& e) { caught = e.address == (op.front() == 0xf3 ? end : 0); }
        catch (const CpuFault& e) { caught = e.address == code + 3 && e.code == 0xc0000094; }
        check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
              cpu.gpr[Rax] == 0x1234 && cpu.gpr[Rdi] == end && cpu.gpr[Rsi] == data &&
              p.jit.counters().jit_instructions == before + 1, "imprecise fault after retired ADD");
    }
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
    known(pair);
    randomized(pair);
    strings(pair);
    faults(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"integer JIT: %s\n",e.what());
    return 1;
}
