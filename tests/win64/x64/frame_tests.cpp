#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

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

    // Intel SDM Vol. 2, MOV 8C /r and PUSH FS/GS. Encoded segment
    // order is ES,CS,SS,DS,FS,GS, unlike the AMD64 CONTEXT layout.
    void selectors() {
        constexpr Va expected[]{0x2b,0x33,0x2b,0x2b,0x53,0x2b};
        for (unsigned s = 0; s < 6; ++s) {
            for (unsigned dst = 0; dst < 16; ++dst) for (unsigned width : {16,32,64}) {
                Bytes bytes;
                if (width == 16) bytes.push_back(0x66);
                if (width == 64 || dst >= 8) bytes.push_back(0x40 | (width == 64 ? 8 : 0) | (dst >= 8));
                bytes.insert(bytes.end(),{0x8c,Byte(0xc0 | (s << 3) | (dst & 7))});
                install(bytes);
                Cpu c;
                c.rip = code;
                c.rflags = 0xcd7;
                c.gpr[dst] = initial;
                step(c);
                const Va answer = (width == 16 ? initial & ~Va{0xffff} : 0) | expected[s];
                check(c.rip == code+bytes.size() && c.gpr[dst] == answer && c.rflags == 0xcd7,
                      "MOV selector destination width or selector index");
            }
            // Even REX.W stores exactly two bytes to a memory operand.
            constexpr Va edge = region+0x30000;
            for (Byte rex : {0x40,0x48}) {
                install({rex,0x8c,Byte(0x01 | (s << 3))});
                memory.write<Va>(edge-8,initial);
                Cpu c;
                c.rip = code;
                c.gpr[Rcx] = edge-2;
                step(c);
                check(memory.read<Va>(edge-8) == ((initial & 0x0000ffffffffffff) | (expected[s] << 48)),
                      "MOV selector store exceeded m16");
            }
        }
        for (unsigned seg : {4,5}) for (const auto& prefix : {Bytes{},Bytes{0x66},Bytes{0x67},
                                                              Bytes{0x66,0x48},Bytes{0x48,0x66}}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(),{0x0f,Byte(seg == 4 ? 0xa0 : 0xa8)});
            install(bytes);
            const bool narrow = !prefix.empty() && prefix.back() == 0x66;
            memory.write<Va>(stack-8,initial);
            Cpu c;
            c.rip = code;
            c.gpr[Rsp] = stack;
            c.rflags = 0x8d7;
            step(c);
            const auto answer = narrow ? (initial & 0x0000ffffffffffff) | (expected[seg] << 48) : expected[seg];
            check(c.rip == code+bytes.size() && c.gpr[Rsp] == stack-(narrow ? 2 : 8) &&
                  c.rflags == 0x8d7 && memory.read<Va>(stack-8) == answer,
                  "PUSH selector failed to use a zero-extended value or full RSP");
        }
    }

    void segments() {
        static_assert(offsetof(Cpu,gs_base) == 144 && offsetof(Cpu,fs_base) == 152 &&
                      offsetof(Cpu,xmm) == 160 && offsetof(Cpu,x87) == 688 && sizeof(Cpu) == 848);
        Cpu c;
        check(!c.gs_base && !c.fs_base,"guest inherited a host TLS pointer");
        constexpr Va fs = region+0x1000, gs = region+0x2000;
        c.fs_base = fs;
        c.gs_base = gs;
        c.rflags = 0x8d7;
        c.gpr[Rcx] = UINT64_MAX-7;
        c.gpr[Rax] = 0x100000002;
        memory.write(fs+8,initial);
        memory.write(gs+8,~initial);
        const auto run = [&](const Bytes& bytes) {
            install(bytes);
            c.rip = code;
            step(c);
            check(c.rip == code+bytes.size() && c.fs_base == fs && c.gs_base == gs,
                  "segment prefix consumed wrong length or changed a base");
        };
        // Offset wraps to 8, then and only then is the 64-bit base added.
        for (Byte prefix : {0x64,0x65}) {
            run({0x67,prefix,0x48,0x8b,0x14,0xc1}); // mov rdx,seg:[ecx+eax*8]
            check(c.gpr[Rdx] == (prefix == 0x64 ? initial : ~initial) && c.rflags == 0x8d7,
                  "wrong segment base for SIB or address-size override");
            run({prefix,0x67,0x48,0x8d,0x14,0xc1});
            check(c.gpr[Rdx] == 8,"LEA included a segment base");
        }
        run({0x64,0x48,0xa1,8,0,0,0,0,0,0,0});
        check(c.gpr[Rax] == initial,"FS moffs64");
        // REX before a legacy prefix is not effective.
        c.gpr[Rdx] = initial;
        c.gpr[R10] = initial;
        run({0x41,0x64,0x8c,0xe2});
        check(c.gpr[Rdx] == 0x53 && c.gpr[R10] == initial,"legacy prefix failed to invalidate REX.B");
        run({0x64,0x41,0x8c,0xea});
        check(c.gpr[R10] == 0x2b,"adjacent REX.B did not extend the GPR");
        run({0x44,0x8c,0xca});
        check(c.gpr[Rdx] == 0x33,"REX.R incorrectly extended the segment index");
        run({0x64,0x8c,0x0c,0x25,0x10,0,0,0}); // mov fs:[16],cs
        check(memory.read<std::uint16_t>(fs+16) == 0x33,"FS absolute selector store");

        // Segment overrides are honored on ordinary x87 and vector
        // memory forms, including page-aligned and unaligned inputs.
        memory.write(fs+24,3.0);
        run({0x64,0xdd,0x04,0x25,24,0,0,0});
        check(c.x87.regs[7] == Binary80{0xc000000000000000,0x4000} && c.x87.dp == fs+24,
              "FS x87 source");
        run({0x64,0xf3,0x0f,0x6f,0x04,0x25,9,0,0,0});
        const auto unaligned = memory.read<std::array<Byte,16>>(fs+9);
        check(!std::memcmp(c.xmm[0],unaligned.data(),16),"FS MOVDQU source");

        // A signed bit index adjusts the offset before segmentation.
        c.gpr[Rax] = UINT64_MAX-3;
        c.gpr[Rcx] = 32;
        memory.write<unsigned>(fs,0);
        run({0x64,0x67,0xf0,0x0f,0xab,0x08});
        check(memory.read<unsigned>(fs) == 1 && !(c.rflags & 1),"LOCK BTS FS wrapped the linear address");
        c.gpr[Rax] = 4;
        c.gpr[Rcx] = UINT64_MAX-31;
        run({0x64,0x67,0x0f,0xa3,0x08});
        check((c.rflags & 1) && memory.read<unsigned>(fs) == 1,"BT FS lost signed bit index");

        // MOVS overrides its source only. The destination remains ES.
        c.gpr[Rsi] = 0x100000008;
        c.gpr[Rdi] = 0x100000000+table;
        c.gpr[Rcx] = 8;
        memory.write<Va>(table,0);
        install({0x64,0x67,0xf3,0xa4});
        c.rip = code;
        for (int i = 0; i < 8; ++i) step(c);
        check(c.rip == code+4 && !c.gpr[Rcx] && c.gpr[Rsi] == 16 && c.gpr[Rdi] == table+8 &&
              memory.read<Va>(table) == initial,"FS REP MOVSB source or destination segment");

        // A VSIB gather uses the same ordering for *each* lane offset.
        c.gpr[Rcx] = UINT64_MAX-7;
        for (unsigned i = 0; i < 8; ++i) {
            auto* index = i < 4 ? c.xmm[4] : c.ymm_hi[4];
            auto* mask = i < 4 ? c.xmm[1] : c.ymm_hi[1];
            index[4*(i & 3)] = 16+i;
            mask[4*(i & 3)+3] = 0x80;
        }
        run({0x64,0x67,0xc4,0xe2,0x75,0x90,0x04,0x21});
        for (unsigned i = 0; i < 8; ++i) {
            unsigned word;
            std::memcpy(&word,(i < 4 ? c.xmm[0] : c.ymm_hi[0]) + 4*(i & 3),4);
            check(word == memory.read<unsigned>(fs+8+i),"FS gather applied the wrong base");
        }

        // A guarded host read window may cover the flat GPR value, but
        // it must never be selected for an FS/GS-relative load.
        install({0x83,0xe1,3,0x64,0x03,0x04,0x8b,0xff,0xca,0x75,0xf5});
        c.rip = code;
        c.fs_base = fs-table;
        c.gpr[Rax] = 0;
        c.gpr[Rbx] = table;
        c.gpr[Rcx] = 15;
        c.gpr[Rdx] = 10;
        memory.write<unsigned>(table+12,1);
        memory.write<unsigned>(fs+12,7);
        const auto indexed = engine.counters().indexed_blocks;
        for (unsigned i = 0; i < 40 && c.rip != code+11; ++i) engine.step(c,40);
        check(c.rip == code+11 && c.gpr[Rax] == 70 && !c.gpr[Rdx] &&
              engine.counters().indexed_blocks == indexed,"indexed loop bypassed FS");
    }

    void segment_faults() {
        constexpr Va edge = region+0x30000;
        const auto first = initial & 0x7fffffff;
        for (const auto& instruction : {Bytes{0x8c,0x30},Bytes{0x8c,0xf9},Bytes{0x8e,0x08},
                                        Bytes{0xf0,0x8c,0x20},Bytes{0xf0,0x0f,0xa8},
                                        Bytes{0x64,0x48,0x8b,0x00},Bytes{0x48,0x8c,0x28},
                                        Bytes{0x0f,0xa0},Bytes{0x66,0x0f,0xa8}}) {
            const bool read = instruction[0] == 0x64;
            const bool store = instruction[0] == 0x48;
            const bool push = instruction[0] == 0x0f || instruction[0] == 0x66;
            Bytes bytes{0x83,0xc3,1};
            bytes.insert(bytes.end(),instruction.begin(),instruction.end());
            bytes.insert(bytes.end(),{0x31,0xc0});
            install(bytes);
            Cpu c;
            c.rip = code;
            c.gpr[Rbx] = 0x7fffffff;
            c.gpr[Rax] = read ? first : edge-1;
            c.fs_base = edge-first-1;
            c.gs_base = table;
            const auto prior_rsp = edge+(instruction[0] == 0x66 ? 1 : 7);
            c.gpr[Rsp] = prior_rsp;
            memory.write(edge-8,initial);
            const auto generation = memory.generation(edge-8);
            bool fault = false;
            try {
                if (mode == Mode::Interpreter) step(c);
                engine.step(c,3);
            } catch (const MemoryFault& e) {
                fault = (read || store || push) && e.address == edge && e.access == (read ? Read : Write);
            } catch (const CpuFault& e) {
                fault = !read && !store && !push && e.code == 0xc000001d && e.address == code+3;
            }
            check(fault && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                  c.gpr[Rsp] == prior_rsp && c.fs_base == edge-first-1 && c.gs_base == table &&
                  memory.read<Va>(edge-8) == initial && generation == memory.generation(edge-8),
                  "segment #UD or fault exposed partial selector, RIP, stack or flags");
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
    t.selectors();
    t.segments();
    t.segment_faults();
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
