#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
using Vector = std::array<Byte,32>;
constexpr Va code = 0x10000, data = 0x40000, guard = data + page_size;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

void lane(Vector& v, unsigned i, unsigned width, Va value) {
    std::memcpy(&v[width*i],&value,width);
}

void put(Cpu& cpu, unsigned reg, const Vector& v) {
    std::memcpy(cpu.xmm[reg],v.data(),16);
    std::memcpy(cpu.ymm_hi[reg],v.data()+16,16);
}

Vector get(const Cpu& cpu, unsigned reg) {
    Vector v;
    std::memcpy(v.data(),cpu.xmm[reg],16);
    std::memcpy(v.data()+16,cpu.ymm_hi[reg],16);
    return v;
}

struct Fixture {
    Mode mode;
    Memory memory;
    Engine engine;
    std::array<Byte,page_size> page;
    explicit Fixture(Mode selected) : mode(selected), engine(memory,mode) {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(data,2*page_size,Read | Write);
        for (unsigned i = 0; i < page_size; ++i) page[i] = (i*37 + i/7) & 255;
        memory.write(data,page);
        memory.write(guard,page);
        memory.protect(guard,page_size,Read | Write | Guard);
    }

    void install(const Bytes& bytes) { memory.write(code,bytes.data(),bytes.size()); }

    void run_to_fault(Cpu& cpu) {
        if (mode == Mode::Interpreter) engine.step(cpu,1);
        engine.step(cpu,3);
    }
};

// Intel SDM Vol. 2 VPGATHERDD/QD/DQ/QQ and VGATHERDPS/QPS/DPD/QPD.
// W selects data width. Opcode bit 0 selects VSIB index width. VEX.L
// describes the larger of the two operands, including mixed widths.
struct Form {
    Byte op;
    unsigned width, index, length;

    unsigned count() const { return length/std::max(width,index); }
    Byte control(unsigned mask) const {
        return Byte((width == 8 ? 128 : 0) | ((15-mask) << 3) | (length == 32 ? 4 : 0) | 1);
    }
};

void selections(Fixture& f, Form form) {
    constexpr int indices[]{-19,13,-3,5,16,-12,0,13};
    for (unsigned shift = 0; shift < 4; ++shift) {
        // V[P]GATHER* -11(r9,vector4/12,scale), destination 14, mask 11.
        // SIB index 4 is a real vector register even without VEX.X.
        const unsigned reg = shift & 1 ? 12 : 4;
        const Bytes bytes{0xc4,Byte(reg == 12 ? 2 : 0x42),form.control(11),form.op,
                          0x74,Byte(0x21 | (shift << 6)),0xf5};
        f.install(bytes);
        for (unsigned bits = 0; bits < (1u << form.count()); ++bits) {
            Cpu cpu;
            cpu.rip = code;
            cpu.rflags = 0x8d7;
            cpu.gpr[R9] = data + 257;
            Vector dest, index{}, mask{}, expected{};
            dest.fill(0xb5);
            for (unsigned i = 0; i < form.count(); ++i) {
                const bool active = bits >> i & 1u;
                lane(mask,i,form.width,(Va(active) << (form.width*8-1)) + i+37);
                // Every inactive address points inside the guard page.
                lane(index,i,form.index,active ? Va(indices[i]) : page_size >> shift);
                const auto offset = 246 + indices[i] * int(1u << shift);
                std::memcpy(&expected[i*form.width],active ? f.page.data()+offset :
                            dest.data()+i*form.width,form.width);
            }
            put(cpu,reg,index);
            put(cpu,11,mask);
            put(cpu,14,dest);
            f.engine.step(cpu,1);
            check(cpu.rip == code + bytes.size() && cpu.rflags == 0x8d7 &&
                  cpu.gpr[R9] == data+257 && get(cpu,reg) == index &&
                  get(cpu,11) == Vector{} && get(cpu,14) == expected &&
                  (f.memory.rights(guard) & Guard),"gather aliasing, lane width, mask, scale or address");
        }
    }
}

void address_size(Fixture& f) {
    // GS:[disp32 + ymm4*4], no GPR base. The signed disp32 is -16.
    // 32-bit address arithmetic wraps independently of the 64-bit GS base.
    constexpr auto segment = 0x1'0004'0000ull;
    f.memory.map(segment,page_size,Read | Write);
    f.memory.write(segment,f.page);
    const Bytes bytes{0x65,0x67,0xc4,0xe2,0x75,0x93,0x04,0xa5,0xf0,0xff,0xff,0xff};
    f.install(bytes);
    Cpu cpu;
    cpu.gs_base = segment;
    cpu.rip = code;
    Vector dest, index{}, mask, expected{};
    dest.fill(0x55);
    mask.fill(0xff);
    for (unsigned i = 0; i < 4; ++i) lane(index,i,8,0x1'0000'0004ull+i);
    std::copy_n(f.page.data(),16,expected.data());
    put(cpu,0,dest);
    put(cpu,1,mask);
    put(cpu,4,index);
    f.engine.step(cpu,1);
    check(get(cpu,0) == expected && get(cpu,1) == Vector{} && get(cpu,4) == index,
          "VSIB address-size override, disp32 or GS base");

    // In 64-bit addressing the high 32 bits of each qword index do matter.
    constexpr Va stride = Va{1} << 32;
    f.memory.map(segment+stride,page_size,Read | Write);
    f.memory.write<std::uint32_t>(segment-stride,21);
    f.memory.write<std::uint32_t>(segment,34);
    f.memory.write<std::uint32_t>(segment+stride,55);
    f.memory.write<std::uint32_t>(segment+4,89);
    f.install({0xc4,0xe2,0x75,0x91,0x04,0x21}); // vpgatherqd xmm0,[rcx+ymm4],xmm1
    cpu.rip = code;
    cpu.gpr[Rcx] = segment;
    lane(index,0,8,-stride);
    lane(index,1,8,0);
    lane(index,2,8,stride);
    lane(index,3,8,4);
    put(cpu,1,mask);
    put(cpu,4,index);
    f.engine.step(cpu,1);
    lane(expected,0,4,21);
    lane(expected,1,4,34);
    lane(expected,2,4,55);
    lane(expected,3,4,89);
    check(get(cpu,0) == expected && get(cpu,1) == Vector{} && get(cpu,4) == index,
          "qword VSIB index was truncated to dword");
}

// Faults retire from low to high lanes. A handled fault restarts only
// outstanding loads. Overwriting completed input locations detects replay.
void restart(Fixture& f, Form form) {
    const Bytes bytes{0x83,0xc3,1,0xc4,0xe2,form.control(1),form.op,0x04,0x21,0x31,0xc0};
    f.install(bytes);
    for (unsigned bad = 0; bad < form.count(); ++bad) {
        f.memory.write(data,f.page);
        f.memory.protect(guard,page_size,Read | Write | Guard);
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rcx] = data;
        cpu.gpr[Rbx] = 0x7fffffff;
        Vector index{}, mask, partial_mask{}, before, partial, expected{};
        before.fill(0xb7);
        partial = before;
        mask.fill(0x41);
        for (unsigned i = 0; i < form.count(); ++i) {
            const bool active = i == bad || (i % 3 != 1);
            lane(index,i,form.index,i == bad ? page_size-3 : i*16);
            lane(mask,i,form.width,(Va(active) << (form.width*8-1))+7);
            if (i >= bad && active) lane(partial_mask,i,form.width,UINT64_MAX);
            if (i < bad && active)
                std::memcpy(&partial[i*form.width],f.page.data()+i*16,form.width);
            if (i == bad) {
                std::memcpy(&expected[i*form.width],f.page.data()+page_size-3,3);
                std::memcpy(&expected[i*form.width+3],f.page.data(),form.width-3);
            } else {
                std::memcpy(&expected[i*form.width],active ? f.page.data()+i*16 :
                            before.data()+i*form.width,form.width);
            }
        }
        put(cpu,0,before);
        put(cpu,1,mask);
        put(cpu,4,index);
        bool caught = false;
        try { f.run_to_fault(cpu); }
        catch (const MemoryFault& e) { caught = e.address == guard && e.access == Read && e.guard; }
        check(caught && !(f.memory.rights(guard) & Guard) && cpu.rip == code+3 &&
              cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 && get(cpu,4) == index &&
              get(cpu,0) == partial && get(cpu,1) == partial_mask,
              "gather fault did not retain the precise mask, prior flags and completed low lanes");
        for (unsigned i = 0; i < bad; ++i) f.memory.write<Va>(data+16*i,0xdeadbeefdeadbeef);
        f.engine.step(cpu,1);
        check(cpu.rip == code+9 && get(cpu,1) == Vector{} && get(cpu,0) == expected &&
              get(cpu,4) == index && cpu.rflags == 0x896,"restarted gather reloaded a completed lane");
    }
}

void invalid(Fixture& f) {
    f.memory.protect(guard,page_size,Read | Write | Guard);
    const Bytes invalid_forms[]{
        {0xc4,0xe2,0x75,0x90,0x01},      // no SIB
        {0xc4,0xe2,0x75,0x90,0xc4},      // no memory
        {0xc4,0xe2,0x75,0x90,0x04,0x01}, // destination = index
        {0xc4,0xe2,0x75,0x91,0x04,0x09}, // mask = index
        {0xc4,0xe2,0x7d,0x92,0x04,0x21}, // destination = mask
        {0xc4,0xe2,0xfd,0x93,0x04,0x01}  // all three equal
    };
    for (const auto& instruction : invalid_forms) {
        Bytes bytes{0x83,0xc3,1};
        bytes.insert(bytes.end(),instruction.begin(),instruction.end());
        bytes.insert(bytes.end(),{0x31,0xc0});
        f.install(bytes);
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rcx] = guard;
        cpu.gpr[Rbx] = 0x7fffffff;
        std::memset(cpu.xmm,0x81,sizeof(cpu.xmm));
        std::memset(cpu.ymm_hi,0x83,sizeof(cpu.ymm_hi));
        const auto initial = cpu;
        bool caught = false;
        try { f.run_to_fault(cpu); }
        catch (const CpuFault& e) { caught = e.code == 0xc000001d && e.address == code+3; }
        check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
              !std::memcmp(cpu.xmm,initial.xmm,sizeof(cpu.xmm)) &&
              !std::memcmp(cpu.ymm_hi,initial.ymm_hi,sizeof(cpu.ymm_hi)) &&
              (f.memory.rights(guard) & Guard),"invalid VSIB form failed to raise precise #UD");
    }
}

} // namespace

int main() try {
    for (auto mode : {Mode::Interpreter,Mode::Jit}) {
        Fixture f(mode);
        const auto start = std::chrono::steady_clock::now();
        for (Byte op : {0x90,0x91,0x92,0x93}) for (unsigned width : {4,8}) for (unsigned length : {16,32}) {
            const Form form{op,width,op & 1 ? 8u : 4u,length};
            selections(f,form);
            restart(f,form);
            f.memory.write(data,f.page);
            f.memory.protect(guard,page_size,Read | Write | Guard);
        }
        address_size(f);
        invalid(f);
        const auto elapsed = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start);
        const auto& c = f.engine.counters();
        check(!c.fallback && (mode == Mode::Jit ? c.jit_instructions && !c.interpreted : c.interpreted != 0),
              "unexpected gather fallback or execution mode");
        std::printf("gather forms=16 jit=%llu interp=%llu fallback=%llu code_bytes=%llu time_ms=%.3f\n",
                    c.jit_instructions,c.interpreted,c.fallback,c.code_bytes,elapsed.count());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"gather: %s\n",e.what());
    return 1;
}
