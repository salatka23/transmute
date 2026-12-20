#include "win64/engine.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
constexpr Va code = 0x10000, table = 0x50800, region = 0x123400000, stack = region+0x2f800;
constexpr Va frame = stack-0x700, initial = 0xdeddbadcafefaced;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Tests {
    Memory memory;
    Mode mode;
    Engine engine;
    explicit Tests(Mode mode) : mode(mode), engine(memory,mode) {
        memory.map(code,page_size,Read | Write | Execute);
        memory.map(table-0x800,page_size,Read | Write);
        memory.map(region,0x30000,Read | Write);
    }

    void install(const Bytes& bytes) { memory.write(code,bytes.data(),bytes.size()); }

    void step(Cpu& cpu) {
        const auto before = engine.counters().instructions();
        engine.step(cpu,1);
        check(engine.counters().instructions() == before+1, "wrong retired instruction count");
    }

    // Intel SDM Vol. 2, ENTER and LEAVE. Use a stack above 4 GiB so an
    // address override incorrectly truncating RSP cannot pass unnoticed.
    void nested() {
        for (unsigned bytes : {2,8}) {
            const Va mask = bytes == 2 ? 0xffff : UINT64_MAX;
            for (unsigned j = 1; j < 31; ++j) {
                const Va sentinel = initial+j;
                memory.write(frame-j*bytes,&sentinel,bytes);
            }
            for (unsigned encoded = 0; encoded < 256; ++encoded) {
                const auto n = encoded & 31;
                constexpr unsigned sizes[]{0,1,7,0x7fff,0x8001,0xffff};
                const unsigned alloc = sizes[encoded%6];
                Bytes prefix;
                if (encoded & 32) prefix.push_back(0x67);
                if (bytes == 2) prefix.push_back(0x66);
                auto program = prefix;
                program.insert(program.end(),{0xc8,Byte(alloc),Byte(alloc >> 8),Byte(encoded)});
                const auto leave = code+program.size();
                program.insert(program.end(),prefix.begin(),prefix.end());
                program.push_back(0xc9);
                install(program);
                Cpu cpu;
                cpu.rip = code;
                cpu.gpr[Rsp] = stack;
                cpu.gpr[Rbp] = frame;
                cpu.rflags = 0xcd7;
                const auto display = stack - (n+1)*bytes;
                memory.write<Va>(display-8,initial);
                step(cpu);
                check(cpu.rip == leave && cpu.gpr[Rsp] == display-alloc &&
                      cpu.gpr[Rbp] == stack-bytes && cpu.rflags == 0xcd7, "ENTER stack frame");
                check(memory.read<Va>(display-8) == initial, "ENTER wrote into local storage");
                for (unsigned i = 0; i <= n; ++i) {
                    const auto value = !i ? frame : i == n ? stack-bytes : initial+i;
                    Va slot{};
                    memory.read(stack-(i+1)*bytes,&slot,bytes);
                    check(slot == (value & mask), "ENTER display order or size");
                }
                step(cpu);
                check(cpu.rip == code+program.size() && cpu.gpr[Rsp] == stack &&
                      cpu.gpr[Rbp] == frame && cpu.rflags == 0xcd7, "LEAVE failed to restore frame");
            }
        }
        // A 16-bit ENTER replaces only BP even if the caller supplied
        // a frame pointer from a different stack region.
        install({0x66,0xc8,0,0,0});
        Cpu narrow;
        narrow.rip = code;
        narrow.gpr[Rsp] = stack;
        narrow.gpr[Rbp] = initial;
        step(narrow);
        check(narrow.gpr[Rbp] == ((initial & ~Va{0xffff}) | ((stack-2) & 0xffff)) &&
              memory.read<std::uint16_t>(stack-2) == (initial & 0xffff), "ENTER clobbered upper RBP");
        // When RBP == RSP the display reads each preceding push.
        install({0xc8,0,0,5});
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rsp] = cpu.gpr[Rbp] = stack;
        step(cpu);
        for (unsigned i = 1; i <= 5; ++i)
            check(memory.read<Va>(stack-8*i) == stack, "ENTER ignored overlapping display");
        check(memory.read<Va>(stack-48) == stack-8, "ENTER final frame pointer");
    }

    void fault(const Bytes& bytes, Va sp, Va bp, Va address, unsigned access, bool guard = false) {
        Bytes block{0x83,0xc3,1}; // ADD EBX,1 sets OF, SF, PF and AF.
        block.insert(block.end(),bytes.begin(),bytes.end());
        block.insert(block.end(),{0x31,0xc0});
        install(block);
        Cpu cpu;
        cpu.rip = code;
        cpu.gpr[Rbx] = 0x7fffffff;
        cpu.gpr[Rax] = initial;
        cpu.gpr[Rsp] = sp;
        cpu.gpr[Rbp] = bp;
        const auto before = engine.counters().instructions();
        bool caught = false;
        try {
            if (mode == Mode::Interpreter) step(cpu);
            engine.step(cpu,3);
        } catch (const MemoryFault& e) {
            caught = e.address == address && e.access == access && e.guard == guard;
        }
        check(caught && cpu.rip == code+3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
              cpu.gpr[Rax] == initial && cpu.gpr[Rsp] == sp && cpu.gpr[Rbp] == bp &&
              engine.counters().instructions() == before+1, "imprecise frame or table fault");
        if (guard) {
            const auto generation = memory.generation(address);
            step(cpu);
            check(cpu.gpr[Rsp] == address && cpu.gpr[Rbp] == sp-8 && cpu.rflags == 0x896 &&
                  memory.read<Va>(address) == initial && memory.generation(address) == generation,
                  "ENTER retry changed the final probe page");
        }
    }

    void faults() {
        // A single crossing push must not tear at a protected page.
        constexpr Va edge = region+0x20000;
        memory.write<Va>(edge-4,initial);
        memory.protect(edge,page_size,Read);
        const auto before = memory.generation(edge-4);
        fault({0xc8,0,0,0},edge+4,frame,edge,Write);
        check(memory.read<Va>(edge-4) == initial && memory.generation(edge-4) == before,
              "ENTER partially committed a crossing push");
        memory.protect(edge,page_size,Read | Write);
        // Earlier completed pushes remain visible if a later read faults.
        fault({0xc8,0,0,2},stack,region,region-8,Read);
        check(memory.read<Va>(stack-8) == region, "ENTER skipped first push");
        fault({0xc8,0,0,0},4,frame,UINT64_MAX-3,Write);
        fault({0xc9},stack,region-8,region-8,Read);
        fault({0x66,0xc9},stack,region-1,region-1,Read);
        // A successful display copy still probes the final stack pointer.
        // Consume one guard, retry and prove the probe itself never stores.
        constexpr Va final_sp = edge-32;
        memory.write<Va>(final_sp,initial);
        memory.protect(edge-page_size,page_size,Read | Write | Guard);
        fault({0xc8,40,0,2},edge+32,frame,final_sp,Write,true);
        fault({0xd7},stack,frame,0x80000000+(initial & 255),Read);
    }

    void modify_code() {
        // The implicit ENTER push replaces the following cached MOV EAX,7.
        install({0xc8,0,0,0,0xb8,7,0,0,0,0,0,0});
        Cpu cpu;
        cpu.rip = code+4;
        step(cpu);
        check(cpu.gpr[Rax] == 7, "warm frame SMC target");
        cpu.rip = code;
        cpu.gpr[Rsp] = code+12;
        cpu.gpr[Rbp] = 0x2ab8; // B8 2A 00 00 00
        const auto generation = memory.generation(code);
        engine.step(cpu,2);
        check(cpu.rip == code+4 && memory.generation(code) != generation, "ENTER failed to end a writing block");
        step(cpu);
        check(cpu.gpr[Rax] == 42, "ENTER stale SMC target");
    }

    // Intel SDM Vol. 1 Table 3-4. REX.W overrides 66h only when
    // immediately adjacent to the opcode. Verify both stack and length.
    void prefix_width() {
        for (const auto& prefix : {Bytes{0x66},Bytes{0x66,0x48},Bytes{0x48,0x66},Bytes{0x66,0x40}}) {
            const bool wide = prefix.back() == 0x48;
            const auto size = wide ? 8u : 2u;
            auto bytes = prefix;
            bytes.insert(bytes.end(),{0x68,0x34,0x12});
            if (wide) bytes.insert(bytes.end(),{0x00,0x80});
            const auto after_push = code+bytes.size();
            bytes.insert(bytes.end(),prefix.begin(),prefix.end());
            bytes.push_back(0x58);
            install(bytes);
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rsp] = stack;
            cpu.gpr[Rax] = initial;
            step(cpu);
            check(cpu.gpr[Rsp] == stack-size && cpu.rip == after_push, "66/REX.W PUSH width");
            step(cpu);
            const auto expected = wide ? Va{0xffffffff80001234} : ((initial & ~Va{0xffff}) | 0x1234);
            check(cpu.gpr[Rsp] == stack && cpu.gpr[Rax] == expected && cpu.rip == code+bytes.size(),
                  "66/REX.W POP width or sign extension");
        }
    }

    void xlat() {
        std::array<Byte,256> entries;
        for (unsigned i = 0; i < entries.size(); ++i) entries[i] = Byte(i*31+73);
        memory.write(table,entries);
        for (unsigned variant = 0; variant < 8; ++variant) {
            Bytes bytes;
            if (variant & 1) bytes.push_back(0x65);
            if (variant & 2) bytes.push_back(0x67);
            if (variant & 4) bytes.insert(bytes.end(),{0x66,0x4f});
            bytes.push_back(0xd7);
            install(bytes);
            for (unsigned i = 0; i < entries.size(); ++i) {
                Cpu cpu;
                cpu.rip = code;
                cpu.rflags = 0xcd7;
                cpu.gs_base = (variant & 1) ? table-0x100 : 0;
                cpu.gpr[Rbx] = (variant & 2 ? 0x8000000000 : 0) + table-cpu.gs_base;
                cpu.gpr[Rax] = (initial & ~Va{255}) | i;
                step(cpu);
                check(cpu.rip == code+bytes.size() && cpu.rflags == 0xcd7 &&
                      cpu.gpr[Rax] == ((initial & ~Va{255}) | entries[i]), "XLAT index or partial AL write");
            }
        }
        install({0x65,0x67,0xd7});
        Cpu cpu;
        cpu.rip = code;
        cpu.gs_base = table;
        cpu.gpr[Rbx] = UINT64_MAX-31;
        cpu.gpr[Rax] = 37;
        step(cpu);
        check(cpu.gpr[Rax] == entries[5], "XLAT must truncate the offset before adding GS.base");
    }
};

void run(Mode mode) {
    const auto start = std::chrono::steady_clock::now();
    Tests t(mode);
    t.prefix_width();
    t.nested();
    t.xlat();
    t.faults();
    t.modify_code();
    const auto c = t.engine.counters();
    check(!c.fallback && (mode == Mode::Interpreter ? !c.jit_instructions : !c.interpreted),
          "unexpected frame interpreter fallback");
    std::printf("frames jit=%llu interpreted=%llu bytes=%llu fallback=%llu ms=%.3f\n",
                c.jit_instructions,c.interpreted,c.code_bytes,c.fallback,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
}

} // namespace

int main() try {
    run(Mode::Interpreter);
    run(Mode::Jit);
} catch (const std::exception& e) {
    std::fprintf(stderr,"frame instructions: %s\n",e.what());
    return 1;
}
