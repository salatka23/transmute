#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace transmute::win64;

namespace {

using Image = std::array<std::uint8_t,832>;
enum Offset : unsigned {
    xgetbv = 0, xsaveopt = 3, xsaveopt64 = 6, xsave64 = 10, xrstor64 = 14, xsavec = 18, xsavec64 = 21
};
constexpr Va compact_bit = Va{1} << 63;
constexpr Va code = 0x10000, data = 0x20000, end = data + page_size;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    Engine engine;
    explicit Harness(Mode mode) : engine(memory,mode) {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(data,page_size,Read | Write);
        // XGETBV, XSAVEOPT [rcx], XSAVEOPT64 [rcx], XSAVE64 [rcx], XRSTOR64 [rcx].
        constexpr std::uint8_t ops[]{0x0f,0x01,0xd0, 0x0f,0xae,0x31, 0x48,0x0f,0xae,0x31,
                                     0x48,0x0f,0xae,0x21, 0x48,0x0f,0xae,0x29,
                                     // XSAVEC and XSAVEC64, then invalid register and prefix forms.
                                     0x0f,0xc7,0x21, 0x48,0x0f,0xc7,0x21, 0x0f,0xc7,0xe1,
                                     0x66,0x0f,0xc7,0x21, 0xf2,0x0f,0xc7,0x21,
                                     0xf3,0x0f,0xc7,0x21, 0xf0,0x0f,0xc7,0x21};
        memory.write(code,ops,sizeof(ops));
    }
    void run(Cpu& cpu, Offset offset) {
        cpu.rip = code + offset;
        engine.step(cpu,1);
        check(cpu.rip == code + offset + (offset < xsaveopt64 || offset == xsavec ? 3 : 4) && cpu.rflags == 0x8d7,
              "extended state operation changed flags or RIP");
    }
};

Cpu state(unsigned components) {
    Cpu c;
    c.rflags = 0x8d7;
    if (components & 1) {
        c.x87.control = 0x37e;
        c.x87.status = 0x8081; // pending #MF must not trap a non-waiting operation
        c.x87.ip = 0x1234'5678'89ab'cdef;
        c.x87.ip_selector = 0x33;
        c.x87.tags = 0xfffc;
        c.x87.regs[0] = {0x8000000000000000,0x3fff};
    }
    if (components & 2) c.xmm[15][15] = 0x5a;
    if (components & 4) c.ymm_hi[15][15] = 0x6a;
    if (components & 8) c.mxcsr = 0x5fa0;
    return c;
}

// Intel SDM Vol. 1 sec. 13.6. We track init state from register contents.
// MXCSR alone forces XGETBV(1).EAX[1], independently of XMM's init state.
void selectors(Harness& h) {
    for (unsigned mask = 0; mask < 16; ++mask) {
        for (unsigned selector : {0,1}) {
            auto c = state(mask);
            const auto idx = Va{0xffff'ffff'0000'0000} | selector;
            c.gpr[Rcx] = idx;
            c.gpr[Rax] = c.gpr[Rdx] = UINT64_MAX;
            h.run(c,xgetbv);
            const unsigned active = (mask & 7) | (mask & 8 ? 2 : 0);
            check(c.gpr[Rax] == (selector ? active : 7) && !c.gpr[Rdx] && c.gpr[Rcx] == idx,
                  "XGETBV selector, XINUSE or EDX:EAX extension");
        }
    }
    for (unsigned idx : {2u,0x80000000u,0xffffffffu}) {
        auto c = state(15);
        c.gpr[Rcx] = idx;
        c.gpr[Rax] = c.gpr[Rdx] = UINT64_MAX;
        bool fault = false;
        try { h.run(c,xgetbv); }
        catch (const CpuFault& e) { fault = e.address == code && e.code == 0xc0000005; }
        check(fault && c.rip == code && c.gpr[Rax] == UINT64_MAX && c.gpr[Rdx] == UINT64_MAX &&
              c.gpr[Rcx] == idx && c.rflags == 0x8d7,"invalid XGETBV selector did not #GP precisely");
    }
}

// Intel SDM Vol. 2, XSAVEOPT and XSAVEC. Build the expected standard-format image
// directly from fixture bytes, including stale data that must be skipped.
void sparse(Harness& h, bool compact) {
    for (unsigned mask = 0; mask < 16; ++mask) for (unsigned requested = 0; requested < 8; ++requested) {
        for (bool wide : {false,true}) {
            auto c = state(mask);
            c.gpr[Rax] = 0xfffffff8u | requested;
            c.gpr[Rdx] = UINT64_MAX;
            c.gpr[Rcx] = data;
            Image expected;
            expected.fill(0xa5);
            expected[512] = 0xff;
            h.memory.write(data,expected);
            h.run(c,compact ? wide ? xsavec64 : xsavec : wide ? xsaveopt64 : xsaveopt);
            const auto stored = requested & (mask | (compact && (mask & 8) ? 2 : 0));
            if (compact) {
                const Va present = stored, layout = compact_bit | requested;
                std::memcpy(expected.data()+512,&present,8);
                std::memcpy(expected.data()+520,&layout,8);
            } else expected[512] = (0xff & ~requested) | stored;
            if (stored & 1) {
                std::memset(expected.data(),0,24);
                std::memset(expected.data()+32,0,128);
                expected[0] = 0x7e; expected[1] = 3; expected[2] = 0x81; expected[3] = 0x80;
                expected[4] = 1;
                const Va ip = wide ? 0x1234'5678'89ab'cdef : 0x33'89ab'cdef;
                std::memcpy(expected.data()+8,&ip,8);
                expected[39] = 0x80; expected[40] = 0xff; expected[41] = 0x3f;
            }
            if (compact ? stored & 2 : requested & 6) {
                const Va mxcsr = mask & 8 ? 0xffff'0000'5fa0 : 0xffff'0000'1f80;
                std::memcpy(expected.data()+24,&mxcsr,8);
            }
            if (stored & 2) {
                std::memset(expected.data()+160,0,256);
                if (mask & 2) expected[415] = 0x5a;
            }
            if (stored & 4) {
                std::memset(expected.data()+576,0,256);
                expected[831] = 0x6a;
            }
            check(h.memory.read<Image>(data) == expected && c.gpr[Rax] == (0xfffffff8u | requested) &&
                  c.gpr[Rdx] == UINT64_MAX && c.gpr[Rcx] == data,"XSAVEOPT/XSAVEC sparse image, XCOMP_BV or XSTATE_BV");
        }
    }
}

void modifications(Harness& h) {
    auto c = state(15);
    c.gpr[Rax] = 7;
    c.gpr[Rcx] = data;
    h.memory.write(data,Image{});
    h.run(c,xsaveopt64);
    h.run(c,xrstor64);
    c.ymm_hi[15][15] = 0x7a; // modify just one byte after restoring this area
    h.run(c,xsaveopt64);
    check(h.memory.read<std::uint8_t>(data+831) == 0x7a,"XSAVEOPT skipped modified YMM state");
    c.gpr[Rcx] += 1024;
    h.memory.write(data+1024,Image{});
    h.run(c,xsaveopt64);
    check(h.memory.read<Image>(data+1024) == h.memory.read<Image>(data),
          "XSAVEOPT reused modification state at a different address");

    c = state(0);
    c.gpr[Rax] = 7;
    c.gpr[Rcx] = data;
    h.run(c,xsaveopt64);
    check(!h.memory.read<Va>(data+512) && h.memory.read<std::uint8_t>(data+831) == 0x7a,
          "XSAVEOPT overwrote initial-state payload or retained stale XSTATE_BV");
    c.ymm_hi[15][15] = 1;
    h.run(c,xrstor64);
    check(!c.ymm_hi[15][15],"XRSTOR read stale bytes from an absent component");
    h.run(c,xsave64);
    check(!h.memory.read<std::uint8_t>(data+831),"ordinary XSAVE incorrectly skipped initial state");
}

void faults(Harness& h) {
    auto& m = h.memory;
    m.map(end,page_size,Read | Write | Guard);
    auto c = state(10);
    c.gpr[Rax] = 7;
    c.gpr[Rcx] = end-576; // the entire YMM component is on the guard page
    h.run(c,xsaveopt64);
    check((m.rights(end)&Guard) && m.read<Va>(end-64) == 2 && m.read<std::uint32_t>(end-552) == 0x5fa0,
          "XSAVEOPT probed inactive YMM state or skipped MXCSR");
    c.ymm_hi[15][15] = 1;
    c.xmm[15][15] = 1;
    const auto old = m.read<std::array<std::uint8_t,576>>(end-576);
    const auto generation = m.generation(data);
    for (bool misaligned : {true,false}) {
        c.gpr[Rcx] = end-576 + misaligned;
        bool fault = false;
        try { h.run(c,xsaveopt64); }
        catch (const CpuFault& e) {
            fault = misaligned && e.address == code+xsaveopt64 && e.code == 0xc0000005 && (m.rights(end)&Guard);
        } catch (const MemoryFault& e) {
            fault = !misaligned && e.address == end && e.access == Write && e.guard && !(m.rights(end)&Guard);
        }
        check(fault && c.rip == code+xsaveopt64 && c.rflags == 0x8d7 && c.ymm_hi[15][15] == 1 &&
              m.read<std::array<std::uint8_t,576>>(end-576) == old && m.generation(data) == generation,
              "XSAVEOPT fault ordering or partial commit");
    }
    h.run(c,xsaveopt64);
    check(m.read<Va>(end-64) == 6 && m.read<std::uint8_t>(end+255) == 1,
          "XSAVEOPT retry lost newly active component");
}

// Vol. 1 sec. 13.8.2. A compacted XRSTOR initializes an absent requested
// component even if its layout bit is clear. Only SSE updates MXCSR.
void compact_restore(Harness& h) {
    auto& m = h.memory;
    m.write(data,Image{});
    m.write(data,std::uint16_t{0x37f});
    m.write(data+8,Va{0x1234'5678'89ab'cdef});
    m.write(data+415,std::uint8_t{0x5a});
    m.write(data+831,std::uint8_t{0x6a});
    for (unsigned layout = 0; layout < 8; ++layout) for (unsigned present = 0; present < 8; ++present) {
        if (present & ~layout) continue;
        m.write(data+512,Va{present});
        m.write(data+520,compact_bit | layout);
        for (unsigned requested = 0; requested < 8; ++requested) {
            // Poison MXCSR unless it must actually be loaded.
            m.write(data+24,std::uint32_t{present & requested & 2 ? 0x5fa0u : 0xffffffffu});
            auto c = state(0);
            c.gpr[Rax] = requested;
            c.gpr[Rcx] = data;
            c.x87.ip = 0x100;
            c.mxcsr = 0x3f80;
            c.xmm[15][15] = c.ymm_hi[15][15] = 0xff;
            h.run(c,xrstor64);
            check(c.x87.ip == (requested & 1 ? present & 1 ? 0x1234'5678'89ab'cdef : 0 : 0x100) &&
                  c.mxcsr == (requested & 2 ? present & 2 ? 0x5fa0 : 0x1f80 : 0x3f80) &&
                  c.xmm[15][15] == (requested & 2 ? present & 2 ? 0x5a : 0 : 0xff) &&
                  c.ymm_hi[15][15] == (requested & 4 ? present & 4 ? 0x6a : 0 : 0xff),
                  "compacted XRSTOR layout, initialization or MXCSR");
        }
    }
}

void compact_faults(Harness& h) {
    auto& m = h.memory;
    for (unsigned i = 0; i < 6; ++i) {
        m.write(data,Image{});
        m.write(data+512,Va{7});
        m.write(data+520,compact_bit | (i == 0 ? 15 : i == 1 ? 3 : 7));
        if (i == 2) m.write(data+528,std::uint8_t{1});
        if (i == 3) m.write(data+575,std::uint8_t{1});
        if (i == 4) m.write(data+24,std::uint32_t{0x10000});
        if (i == 5) m.write(data+520,Va{7}); // standard format with nonzero layout
        auto c = state(15);
        c.gpr[Rax] = i == 4 ? 7 : 0; // validate headers even on an empty request
        c.gpr[Rcx] = data;
        bool fault = false;
        try { h.run(c,xrstor64); }
        catch (const CpuFault& e) { fault = e.address == code+xrstor64 && e.code == 0xc0000005; }
        check(fault && c.rip == code+xrstor64 && c.rflags == 0x8d7 && c.mxcsr == 0x5fa0 &&
              c.x87 == state(15).x87 && c.xmm[15][15] == 0x5a && c.ymm_hi[15][15] == 0x6a,
              "compacted XRSTOR ignored bad header/MXCSR or partially committed");
    }

    m.protect(end,page_size,Read | Write | Guard);
    for (unsigned offset : {25,28,32,36,40}) {
        auto c = state(0);
        c.gpr[Rcx] = end;
        c.gpr[Rax] = 7;
        c.rip = code + offset;
        bool fault = false;
        try { h.engine.step(c,1); }
        catch (const CpuFault& e) { fault = e.address == c.rip && e.code == 0xc000001d; }
        check(fault && c.rip == code + offset && (m.rights(end)&Guard),
              "reserved XSAVEC encoding did not #UD before accessing operand");
    }
    auto c = state(2);
    c.gpr[Rcx] = end-576;
    c.gpr[Rax] = 7;
    h.run(c,xsavec64);
    check((m.rights(end)&Guard) && m.read<Va>(end-64) == 2 && m.read<Va>(end-56) == (compact_bit | 7),
          "XSAVEC touched absent YMM area or lost compacted layout");
    c.ymm_hi[15][15] = 0x80;
    const auto generation = m.generation(data);
    bool fault = false;
    try { h.run(c,xsavec64); }
    catch (const MemoryFault& e) { fault = e.address == end && e.access == Write && e.guard; }
    check(fault && c.rip == code+xsavec64 && m.read<Va>(end-64) == 2 && generation == m.generation(data),
          "XSAVEC guard fault committed header");

    // With only AVX requested, both compact forms must skip the legacy
    // region completely. The standard form still has to write MXCSR.
    c.gpr[Rcx] = end-512;
    c.gpr[Rax] = 4;
    m.protect(data,page_size,Read | Write | Guard);
    h.run(c,xsavec64);
    c.ymm_hi[15][15] = 0;
    c.mxcsr = 0x5fa0;
    h.run(c,xrstor64);
    check((m.rights(data)&Guard) && c.ymm_hi[15][15] == 0x80 && c.mxcsr == 0x5fa0 &&
          m.read<Va>(end) == 4 && m.read<Va>(end+8) == (compact_bit | 4),
          "AVX-only compact operation touched legacy page or changed MXCSR");
    fault = false;
    try { h.run(c,xsaveopt64); }
    catch (const MemoryFault& e) { fault = e.address == end-512+24 && e.access == Write && e.guard; }
    check(fault && c.rip == code+xsaveopt64 && !(m.rights(data)&Guard),
          "AVX-only XSAVEOPT did not write MXCSR");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    for (auto mode : {Mode::Interpreter,Mode::Jit}) {
        Harness h(mode);
        selectors(h);
        sparse(h,false);
        sparse(h,true);
        modifications(h);
        faults(h);
        compact_restore(h);
        compact_faults(h);
        const auto& s = h.engine.counters();
        check(!s.fallback && (mode == Mode::Jit ? s.jit_instructions : s.interpreted) == 772,
              "extended state retirement count or fallback");
        if (mode == Mode::Jit)
            std::printf("xstate jit=%llu faults=18 fallback=%llu bytes=%llu dual_ms=%.3f\n",
                        s.jit_instructions,s.fallback,s.code_bytes,
                        std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"xstate: %s\n",e.what());
    return 1;
}
