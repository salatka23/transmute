#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, boundary = code+page_size, data = 0x20000, limit = Va{1} << 47;
constexpr unsigned gp = 0xc0000005, ud = 0xc000001d;
constexpr Va sentinel = 0x1122334455667788;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    Engine engine;
    unsigned probes{};

    explicit Harness(Mode mode) : engine(memory,mode) {
        memory.map(code,2*page_size,Read|Write|Execute);
        memory.map(data,page_size,Read|Write);
        memory.map(limit-2*page_size,2*page_size,Read|Write);
    }

    // ADD EBX,1 supplies independently known flags at the fault boundary.
    // A decoding exception may first end the block containing only ADD.
    Cpu probe(const Bytes& instruction, Cpu c, unsigned expected = 0, Va ip = code+3) {
        memory.write(ip-3,std::array<std::uint8_t,3>{0x83,0xc3,1});
        memory.write(ip,instruction.data(),instruction.size());
        c.rip = ip-3;
        c.gpr[Rbx] = 0x7fffffff;
        const auto start = engine.counters().instructions();
        unsigned status{};
        try {
            while (engine.counters().instructions() < start+2)
                engine.step(c,start+2-engine.counters().instructions());
        } catch (const CpuFault& fault) {
            check(fault.address == ip,"CPU fault reported wrong RIP");
            status = fault.code;
        } catch (const MemoryFault& fault) {
            check(fault.address == boundary && fault.guard && fault.access == Execute,
                  "unexpected #PF in place of CPU fault");
            status = 0x80000001;
        }
        check(status == expected && c.rip == (expected ? ip : ip + instruction.size()) &&
              c.gpr[Rbx] == 0x80000000 && c.rflags == 0x896 &&
              engine.counters().instructions() == start + (expected ? 1 : 2),
              "incorrect trap status, RIP or retired prefix");
        ++probes;
        return c;
    }
};

void data_faults(Harness& h) {
    auto& m = h.memory;
    m.write<Va>(limit-8,sentinel);
    m.write<Va>(data,sentinel);
    // Not all invalid ranges start outside the canonical lower half.
    // At limit-3 the first three bytes of the operand are still mapped.
    for (Va at : {limit,limit*2,-limit-1,limit-3}) {
        for (const Bytes& instruction : {
                Bytes{0x48,0x8b,0x01},        // MOV RAX,[RCX]
                Bytes{0x48,0x89,0x01},        // MOV [RCX],RAX
                Bytes{0x48,0x0f,0x44,0x01},   // CMOVZ still reads its source when ZF=0
                Bytes{0x48,0x83,0x01,1},      // ADD qword ptr [RCX],1
                Bytes{0xf0,0x48,0x83,0x01,1}, // LOCK ADD
                Bytes{0xff,0x11},             // CALL [RCX]
                Bytes{0x0f,0x10,0x01},        // MOVUPS XMM0,[RCX]
                Bytes{0x0f,0x11,0x01}}) {     // MOVUPS [RCX],XMM0
            Cpu c;
            c.gpr[Rcx] = at;
            c.gpr[Rax] = sentinel;
            c.gpr[Rsp] = data+8;
            std::fill_n(c.xmm[0],16,0xa5);
            const auto stack = m.generation(data), last = m.generation(limit-1);
            const auto result = h.probe(instruction,c,gp);
            check(result.gpr[Rcx] == at && result.gpr[Rax] == sentinel && result.gpr[Rsp] == data+8 &&
                  std::equal(c.xmm[0],c.xmm[0]+16,result.xmm[0]) &&
                  m.generation(data) == stack && m.generation(limit-1) == last &&
                  m.read<Va>(limit-8) == sentinel && m.read<Va>(data) == sentinel,
                  "noncanonical data fault committed a result or partial write");
        }
        Cpu c;
        c.gpr[Rcx] = 1;
        c.gpr[Rsi] = at;
        c.gpr[Rdi] = data;
        const auto copy = h.probe({0xf3,0x48,0xa5},c,gp);
        check(copy.gpr[Rcx] == 1 && copy.gpr[Rsi] == at && copy.gpr[Rdi] == data &&
              m.read<Va>(data) == sentinel,"REP MOVSQ advanced on fault");
        c.gpr[Rcx] = 0;
        h.probe({0xf3,0x48,0xa5},c);
        c.gpr[Rcx] = at;
        check(h.probe({0x48,0x8d,0x01},c).gpr[Rax] == at,"LEA checked a linear address");
    }

    Cpu c;
    c.gpr[Rcx] = limit-page_size-3;
    c.gpr[Rax] = sentinel;
    h.probe({0x48,0x89,0x01},c);
    c.gpr[Rax] = 0;
    check(h.probe({0x48,0x8b,0x01},c).gpr[Rax] == sentinel,"canonical cross-page load/store");
    c.gs_base = limit-16;
    c.gpr[Rcx] = 16;
    h.probe({0x65,0x48,0x8b,0x01},c,gp);
    c.gpr[Rcx] = limit+data;
    check(h.probe({0x67,0x48,0x8b,0x01},c).gpr[Rax] == sentinel,"address-size truncation");

    // VMASKMOVPS reads only enabled lanes. The first lane fits exactly.
    c.gpr[Rcx] = limit-4;
    c.xmm[0][3] = 0x80;
    const auto masked = h.probe({0xc4,0xe2,0x79,0x2c,0x01},c);
    check(masked.xmm[0][0] == 0x44 && masked.xmm[0][3] == 0x11 &&
          std::all_of(masked.xmm[0]+4,masked.xmm[0]+16,[](auto b){ return !b; }),"masked lane accessed");
    c.xmm[0][7] = 0x80;
    h.probe({0xc4,0xe2,0x79,0x2c,0x01},c,gp);

    const Bytes store{0xc4,0xe2,0x69,0x2e,0x01}; // VMASKMOVPS [RCX],XMM2,XMM0
    std::fill_n(c.xmm[0],16,0xab);
    c.xmm[2][3] = 0x80;
    h.probe(store,c);
    const auto generation = m.generation(limit-1);
    check(m.read<Va>(limit-8) == 0xabababab55667788,"masked store lost the last canonical lane");
    c.xmm[2][7] = 0x80;
    std::fill_n(c.xmm[0],16,0xcd);
    h.probe(store,c,gp);
    check(m.read<Va>(limit-8) == 0xabababab55667788 && m.generation(limit-1) == generation,
          "faulting masked store committed a partial write");
}

void lengths(Harness& h) {
    // Intel SDM Vol. 3, exception 13. Cover the opcode, ModR/M,
    // displacement and immediate individually crossing the length limit.
    for (const Bytes& tail : {Bytes{0x90},Bytes{0x89,0xc0},Bytes{0x48,0x8b,0x41,0x40},
                              Bytes{0x48,0xb8,1,2,3,4,5,6,7,8}}) {
        Bytes bytes(16-tail.size(),0x66);
        bytes.insert(bytes.end(),tail.begin(),tail.end());
        Cpu c;
        c.gpr[Rax] = sentinel;
        c.gpr[Rcx] = limit;
        const auto result = h.probe(bytes,c,gp);
        check(result.gpr[Rax] == sentinel,"overlong instruction committed output");
    }
    Bytes nop(14,0x66);
    nop.push_back(0x90);
    h.memory.write<std::uint8_t>(boundary,0x90);
    h.memory.protect(boundary,page_size,Read|Write|Execute|Guard);
    h.probe(nop,{},0,boundary-15);
    check(h.memory.rights(boundary) & Guard,"a valid 15-byte NOP touched byte 16");
    nop.pop_back();
    auto retry = h.probe(nop,{},0x80000001,boundary-14);
    check(!(h.memory.rights(boundary) & Guard),"required fetch did not consume guard");
    h.engine.step(retry,1);
    check(retry.rip == boundary+1,"cross-page decode did not resume");
}

void invalid_groups(Harness& h) {
    // Intel SDM Vol. 2, Table A-6. Invalid encodings never dereference
    // the ModR/M operand even when it names an inaccessible page.
    for (std::uint8_t mod : {0,0xc0}) {
        for (unsigned group = 2; group < 8; ++group)
            h.probe({0xfe,std::uint8_t(mod+group*8)},{},ud);
        h.probe({0xff,std::uint8_t(mod+0x38)},{},ud);
        for (unsigned group = 6; group < 8; ++group)
            h.probe({0x0f,0x00,std::uint8_t(mod+group*8)},{},ud);
        for (unsigned group = 0; group < 4; ++group)
            h.probe({0x0f,0xba,std::uint8_t(mod+group*8),0},{},ud);
        for (std::uint8_t op : {0xc6,0xc7}) for (unsigned group = 1; group < 7; ++group)
            h.probe({op,std::uint8_t(mod+group*8),0,0,0,0},{},ud);
    }
    h.probe({0xff,0xd8},{},ud); // Far CALL and JMP require memory.
    h.probe({0xff,0xe8},{},ud);
    // Keep diagnostic failures for valid instructions outside the
    // supported profile rather than confusing them with invalid encodings.
    for (const Bytes& bytes : {Bytes{0xff,0x18},Bytes{0xff,0x28},Bytes{0xc6,0xf8,0},Bytes{0xc7,0xf8,0,0,0,0}}) {
        h.memory.write(code,bytes.data(),bytes.size());
        bool unsupported{};
        try { decode(h.memory,code); }
        catch (const CpuFault&) { throw; }
        catch (const std::runtime_error& e) { unsupported = std::string_view(e.what()).starts_with("x64 unsupported"); }
        check(unsupported,"lost diagnostic for unsupported valid encodings");
    }
}

// Group 15 multiplexes fences, cache operations, extended state and
// feature-gated operations. Intel SDM Vol. 2, Table A-6 plus the NP/NFx
// and CPUID rules of the individual instructions.
void group15(Harness& h) {
    auto& m = h.memory;
    Cpu c;
    c.gpr[Rcx] = data;
    c.mxcsr = 0x7f80;
    m.protect(data,page_size,Read|Write|Guard);
    const auto generation = m.generation(data);
    auto test = [&](Bytes prefix, unsigned modrm, unsigned error) {
        prefix.insert(prefix.end(),{0x0f,0xae,static_cast<std::uint8_t>(modrm)});
        const auto result = h.probe(prefix,c,error);
        check(result.mxcsr == c.mxcsr && result.fs_base == c.fs_base && result.gs_base == c.gs_base &&
              result.gpr[Rcx] == data && m.generation(data) == generation && (m.rights(data)&Guard),
              "group 15 touched memory, MXCSR, a selector base or a GPR before #UD");
    };
    // An unsupported WAITPKG operation cannot silently act as MFENCE.
    test({0xf3},0xf1,ud); // UMONITOR ECX
    for (unsigned mod = 0xc0; mod < 0x100; ++mod) {
        // The r/m field is ignored for all three unprefixed fences.
        test({},mod,mod >= 0xe8 ? 0 : ud);
        for (std::uint8_t prefix : {0x66,0xf2,0xf3,0xf0})
            test({prefix},mod,ud);
    }
    for (unsigned group = 0; group < 8; ++group) {
        const auto mod = 8*group + 1; // [RCX]
        // FSGSBASE, PTWRITE, CET, WAITPKG and XSAVEOPT are disabled.
        for (std::uint8_t prefix : {0xf2,0xf3,0xf0}) test({prefix},mod,ud);
        if (group < 6) test({0x66},mod,ud);
        if (group == 6) test({},mod,ud);
        if (group >= 6) {
            test({0x66,0xf0},mod,ud);
            test({0x66,0xf3},mod,ud);
            test({0xf2,0x66},mod,ud);
        }
    }
    m.protect(data,page_size,Read|Write);
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    for (auto mode : {Mode::Interpreter,Mode::Jit}) {
        Harness h(mode);
        data_faults(h);
        lengths(h);
        invalid_groups(h);
        group15(h);
        const auto& stats = h.engine.counters();
        check(!stats.fallback && (mode == Mode::Interpreter || (!stats.interpreted && stats.jit_blocks >= h.probes)),
              "fault handling silently interpreted a block");
        if (mode == Mode::Jit)
            std::printf("fault probes=%u jit=%llu bytes=%llu fallback=0 %.3f ms\n",h.probes,
                        stats.jit_instructions,stats.code_bytes,
                        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"fault suite: %s\n",e.what());
    return 1;
}
