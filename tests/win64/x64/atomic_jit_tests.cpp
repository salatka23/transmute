#include "win64/engine.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code = 0x10000, data = 0x20000, end = data + page_size;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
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

    void place(Va at, Va value) {
        reference.write(at,value);
        translated.write(at,value);
    }

    void compare(Cpu& cpu) {
        cpu.rip = code;
        Cpu other = cpu;
        const auto before = jit.counters().jit_instructions;
        interp.step(cpu,1);
        jit.step(other,1);
        if (jit.counters().fallback || jit.counters().jit_instructions != before + 1 ||
            cpu.rip != other.rip || cpu.rflags != other.rflags || cpu.tsc_aux != other.tsc_aux ||
            !std::equal(std::begin(cpu.gpr),std::end(cpu.gpr),std::begin(other.gpr)) ||
            reference.read<std::array<std::uint8_t,96>>(data) != translated.read<std::array<std::uint8_t,96>>(data)) {
            std::fprintf(stderr,"atomic bytes");
            for (auto v : current) std::fprintf(stderr," %02x",v);
            std::fprintf(stderr," flags %#llx/%#llx fallback=%llu\n",cpu.rflags,other.rflags,jit.counters().fallback);
            for (unsigned i = 0; i < 16; ++i) if (cpu.gpr[i] != other.gpr[i])
                std::fprintf(stderr,"gpr[%u] %#llx/%#llx\n",i,cpu.gpr[i],other.gpr[i]);
            throw std::runtime_error("atomic differential mismatch");
        }
    }
};

void known(Pair& p) {
    Cpu cpu;
    cpu.gpr[Rax] = UINT64_MAX;
    p.install({0x0f,0xba,0xf0,0x21}); // btr eax,33
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0xfffffffd && (cpu.rflags & 1), "BTR immediate masking and zero extension");
    cpu.gpr[Rcx] = data + 16;
    cpu.gpr[Rdx] = UINT64_MAX;
    p.install({0xf0,0x0f,0xab,0x11}); // lock bts [rcx],edx
    p.compare(cpu);
    check(p.translated.read<unsigned>(data + 12) == 0x80000000 && !(cpu.rflags & 1), "negative BT bit offset");
    p.install({0x0f,0xa3,0x11});
    p.compare(cpu);
    check(cpu.rflags & 1, "BT old bit");
    cpu.gpr[Rdx] = 65;
    p.install({0xf0,0x48,0x0f,0xbb,0x11}); // lock btc [rcx],rdx
    p.compare(cpu);
    check(p.translated.read<Va>(data + 24) == 2 && !(cpu.rflags & 1), "BTC next word");
    p.place(data + 16,0x777777777fffffff);
    cpu.gpr[Rdx] = 1;
    p.install({0xf0,0x0f,0xc1,0x11}); // lock xadd [rcx],edx
    p.compare(cpu);
    check(cpu.gpr[Rdx] == 0x7fffffff && cpu.rflags == 0x896 &&
          p.translated.read<Va>(data + 16) == 0x7777777780000000, "XADD data and flags");
    cpu.gpr[Rax] = 0;
    p.install({0xf0,0x0f,0xb1,0x11}); // lock cmpxchg [rcx],edx
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x80000000 && !(cpu.rflags & 64), "CMPXCHG mismatch");
    p.compare(cpu);
    check((cpu.rflags & 64) && p.translated.read<unsigned>(data + 16) == 0x7fffffff, "CMPXCHG match");
    cpu.gpr[Rax] = 0x1234;
    p.install({0x86,0xe0}); // xchg al,ah
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x3412, "XCHG AL with AH");
    p.install({0x0f,0xc0,0xc0}); // xadd al,al
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x3424, "XADD source aliases destination");
}

void cpuid(Pair& p) {
    Cpu cpu;
    p.install({0x0f,0xa2});
    cpu.gpr[Rax] = 0xff00000000000000;
    cpu.rflags = 0x8d7;
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0xd && cpu.gpr[Rbx] == 0x756e6547 && cpu.gpr[Rdx] == 0x49656e69 &&
          cpu.gpr[Rcx] == 0x6c65746e && cpu.rflags == 0x8d7, "CPUID synthetic vendor leaf");
    cpu.gpr[Rax] = 1;
    p.compare(cpu);
    check(cpu.gpr[Rax] == 0x600 && cpu.gpr[Rbx] == 0x800 && cpu.gpr[Rcx] == 0x3cd83201 &&
          cpu.gpr[Rdx] == 0x07888111 && cpu.rflags == 0x8d7,
          "CPUID leaf 1 must expose x87, 64-byte CLFLUSH, XSAVE, OSXSAVE, AVX, FMA, F16C and MOVBE");
    for (unsigned subleaf : {0,1,2,3}) {
        cpu.gpr[Rax] = 7;
        cpu.gpr[Rcx] = 0xff00'0000'0000'0000 | subleaf;
        p.compare(cpu);
        check(!cpu.gpr[Rax] && cpu.gpr[Rbx] == (subleaf == 0 ? 0x01880128u : 0) &&
              cpu.gpr[Rcx] == (subleaf == 0 ? (1u << 22) | 4u : 0) && !cpu.gpr[Rdx] && cpu.rflags == 0x8d7,
              "CPUID BMI1/2, ADX, AVX2, RDPID, UMIP, CLFLUSHOPT, CLWB or structured subleaf selection");
    }
    cpu.gpr[Rax] = 8;
    p.compare(cpu);
    check(!(cpu.gpr[Rax] | cpu.gpr[Rbx] | cpu.gpr[Rcx] | cpu.gpr[Rdx]),
          "unknown feature leaf must be empty");
    for (unsigned subleaf : {0,1,2,3,7,63}) {
        cpu.gpr[Rax] = 0xd;
        cpu.gpr[Rcx] = 0xaa00'0000'0000'0000 | subleaf;
        p.compare(cpu);
        check(cpu.gpr[Rax] == (subleaf == 0 ? 7 : subleaf == 1 ? 5 : subleaf == 2 ? 256 : 0) &&
              cpu.gpr[Rbx] == (subleaf == 0 ? 832 : subleaf == 2 ? 576 : 0) &&
              cpu.gpr[Rcx] == (subleaf == 0 ? 832 : 0) && !cpu.gpr[Rdx] && cpu.rflags == 0x8d7,
              "CPUID XSTATE layout, XSAVEOPT, XGETBV1 or subleaf selection");
    }
    cpu.gpr[Rax] = 0x80000001;
    p.compare(cpu);
    check(cpu.gpr[Rdx] == ((1 << 29) | (1 << 27)) && cpu.gpr[Rcx] == 0x21, "long mode, RDTSCP, LAHF and ABM");
    p.install({0x0f,0x01,0xd0}); // XGETBV
    cpu.gpr[Rcx] = 0xffff'ffff'0000'0000;
    cpu.gpr[Rax] = cpu.gpr[Rdx] = UINT64_MAX;
    p.compare(cpu);
    check(cpu.gpr[Rax] == 7 && !cpu.gpr[Rdx] && cpu.gpr[Rcx] == 0xffff'ffff'0000'0000 &&
          cpu.rflags == 0x8d7,"XGETBV uses ECX and zero-extends EDX:EAX, preserving RFLAGS");
}

void crc32c(Pair& p) {
    // The x86 instruction uses Castagnoli CRC32C. Starting with all ones,
    // the published check value for "123456789" is 0xe3069283 after inversion.
    // These are the non-inverted remainders for each prefix of that string.
    constexpr unsigned prefixes[]{0x6f0a661c,0x8caa3b9f,0xef84d04d,0x09c50b11,0xe72edcca,
                                  0xbeca8e79,0xedbd6815,0x9f787f65,0x1cf96d7c};
    Cpu c;
    c.gpr[Rax] = UINT64_MAX;
    c.rflags = 0x8d7;
    p.install({0xf2,0x0f,0x38,0xf0,0xc1}); // CRC32 eax,cl
    for (unsigned i = 0; i < 9; ++i) {
        c.gpr[Rcx] = '1'+i;
        p.compare(c);
        check(c.gpr[Rax] == prefixes[i] && c.rflags == 0x8d7,"CRC32C byte stream");
    }
    check((c.gpr[Rax] ^ UINT32_MAX) == 0xe3069283,"CRC32C final check value");

    // Independent long division by 0x11edc6f41 after reversing operand
    // bits, using initial remainder 0x12345678. Both GPR and unaligned
    // memory sources consume exactly their encoded number of bytes.
    constexpr Va seed = 0xabba'feed'1234'5678, input = 0xfedc'ba98'7654'3210;
    p.place(data+3,input);
    struct Form { Bytes prefix; unsigned expected; };
    for (const auto& test : {
        Form{{0xf2,0x0f,0x38,0xf0},0xeb0dfffb},
        Form{{0xf2,0x48,0x0f,0x38,0xf0},0xeb0dfffb},
        Form{{0x66,0xf2,0x0f,0x38,0xf1},0xbbd4f0f7},
        Form{{0xf2,0x66,0x0f,0x38,0xf1},0xbbd4f0f7},
        Form{{0xf2,0x0f,0x38,0xf1},0x14f8d626},
        Form{{0xf2,0x48,0x0f,0x38,0xf1},0x679dfef3}}) {
        for (auto modrm : {0xc1,0x01}) {
            Bytes bytes = test.prefix;
            bytes.push_back(modrm);
            p.install(bytes);
            c.gpr[Rax] = seed;
            c.gpr[Rcx] = modrm == 0xc1 ? input : data+3;
            p.compare(c);
            check(c.gpr[Rax] == test.expected && c.rflags == 0x8d7,"CRC32C widths and zero extension");
        }
    }
    c.gpr[Rax] = seed;
    p.install({0xf2,0x0f,0x38,0xf0,0xc4}); // CRC32 eax,ah
    p.compare(c);
    check(c.gpr[Rax] == 0x8cd705af,"CRC32C high-byte alias");
    c.gpr[R10] = seed;
    c.gpr[R11] = input;
    p.install({0xf2,0x4d,0x0f,0x38,0xf1,0xd3});
    p.compare(c);
    check(c.gpr[R10] == 0x679dfef3 && c.gpr[R11] == input,"CRC32C extended registers");
}

// Intel SDM Vol. 2, RDPID/RDTSCP. The synthetic IA32_TSC_AUX travels
// with Cpu and remains separate from guest GPRs, flags and Darwin TLS.
void identity(Pair& p) {
    const auto start = std::chrono::steady_clock::now();
    const auto before = p.jit.counters();
    const auto now = []() -> Va {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    for (unsigned reg = 0; reg < 16; ++reg) for (unsigned prefix = 0; prefix < 4; ++prefix) {
        Bytes bytes{0xf3};
        if (prefix & 1) bytes.push_back(0x66);
        if (reg >= 8 || (prefix & 2)) bytes.push_back(0x40 | (reg >> 3) | ((prefix & 2) << 2));
        bytes.insert(bytes.end(),{0x0f,0xc7,std::uint8_t(0xf8 | (reg & 7))});
        p.install(bytes);
        for (auto id : {0u,1u,7u,0xa5cc0023u,UINT32_MAX}) {
            Cpu cpu;
            cpu.tsc_aux = id;
            cpu.rflags = 0xcd7;
            for (auto& r : cpu.gpr) r = UINT64_MAX;
            p.compare(cpu);
            for (unsigned r = 0; r < 16; ++r)
                check(cpu.gpr[r] == (r == reg ? Va{id} : UINT64_MAX), "RDPID result or register selection");
            check(cpu.tsc_aux == id && cpu.rflags == 0xcd7 && cpu.rip == code+bytes.size(),
                  "RDPID changed auxiliary state, flags or RIP");
        }
    }

    p.install({0x0f,0x01,0xf9});
    Va previous{};
    for (unsigned i = 0; i < 256; ++i) {
        const auto id = (i << 24) | (i & 7);
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.tsc_aux = id;
            cpu.rflags = 0xcd7;
            cpu.gpr[Rax] = cpu.gpr[Rcx] = cpu.gpr[Rdx] = cpu.gpr[Rbx] = UINT64_MAX;
            const auto low = now();
            engine->step(cpu,1);
            const auto high = now();
            const auto ticks = (cpu.gpr[Rdx] << 32) | cpu.gpr[Rax];
            check(cpu.gpr[Rdx] <= UINT32_MAX && cpu.gpr[Rax] <= UINT32_MAX &&
                  ticks >= low && ticks <= high && ticks >= previous &&
                  cpu.gpr[Rcx] == id && cpu.tsc_aux == id && cpu.gpr[Rbx] == UINT64_MAX &&
                  cpu.rflags == 0xcd7 && cpu.rip == code+3, "RDTSCP counter, TSC_AUX or state");
            previous = ticks;
        }
    }
    const auto c = p.jit.counters();
    check(c.jit_instructions == before.jit_instructions+576 && !c.fallback,
          "processor identity instruction did not run natively");
    std::printf("identity jit=%llu bytes=%llu fallback=%llu %.3f ms\n",c.jit_instructions-before.jit_instructions,
                c.code_bytes-before.code_bytes,c.fallback,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
}

void timestamps_and_flush(Pair& p) {
    const auto now = []() -> Va {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    p.install({0x0f,0x31}); // RDTSC, synthetic 1 GHz monotonic counter
    Va previous{};
    for (int i = 0; i < 128; ++i) {
        for (auto engine : {&p.interp,&p.jit}) {
            Cpu cpu;
            cpu.rip = code;
            cpu.rflags = 0x8d7;
            cpu.gpr[Rax] = cpu.gpr[Rcx] = cpu.gpr[Rdx] = UINT64_MAX;
            const auto before = now();
            engine->step(cpu,1);
            const auto after = now();
            const auto ticks = (cpu.gpr[Rdx] << 32) | cpu.gpr[Rax];
            check(cpu.gpr[Rdx] <= UINT32_MAX && cpu.gpr[Rax] <= UINT32_MAX &&
                  ticks >= before && ticks <= after && ticks >= previous &&
                  cpu.gpr[Rcx] == UINT64_MAX && cpu.rflags == 0x8d7 && cpu.rip == code + 2,
                  "RDTSC must return the monotonically sampled clock in EDX:EAX");
            previous = ticks;
        }
    }
    check(p.jit.counters().fallback == 0, "RDTSC interpreted in a translated block");
    // CLFLUSH, CLFLUSHOPT and CLWB [R10] all require only byte-load
    // permission in the guest's flat data segment. No dirty bit or
    // architected register may change.
    for (auto op : {Bytes{0x41,0x0f,0xae,0x3a},Bytes{0x66,0x41,0x0f,0xae,0x3a},
                    Bytes{0x66,0x41,0x0f,0xae,0x32}}) {
        p.install(op);
        p.place(end-8,0x1122334455667788);
        for (auto m : {&p.reference,&p.translated}) m->protect(data,page_size,Read);
        const auto guest = p.reference.generation(data), native = p.translated.generation(data);
        const auto code_tag = p.translated.generation(code);
        Cpu cpu;
        cpu.gpr[R10] = end-1;
        cpu.rflags = 0x8d7;
        p.compare(cpu);
        check(cpu.gpr[R10] == end-1 && cpu.rflags == 0x8d7 &&
              p.reference.generation(data) != guest && p.translated.generation(data) != native &&
              p.translated.generation(code) == code_tag,"cache operation invalidated an unrelated page");
        for (auto engine : {&p.interp,&p.jit}) {
            auto& m = engine == &p.interp ? p.reference : p.translated;
            check(m.read<Va>(end-8) == 0x1122334455667788,"cache operation changed memory");
            for (auto rights : {unsigned(None),unsigned(Read|Guard)}) {
                m.protect(data,page_size,rights);
                const auto before = engine->counters().instructions();
                cpu.rip = code;
                bool caught{};
                try { engine->step(cpu,1); }
                catch (const MemoryFault& fault) {
                    caught = fault.address == end-1 && fault.access == Read && fault.guard == bool(rights&Guard);
                }
                check(caught && cpu.rip == code && cpu.rflags == 0x8d7 && !(m.rights(data)&Guard) &&
                      engine->counters().instructions() == before,"cache operation lost read fault or retired early");
                if (rights&Guard) {
                    engine->step(cpu,1);
                    check(cpu.rip == code+op.size(),"cache operation did not retry after guard");
                }
            }
            m.protect(data,page_size,Read|Write);
        }
        // A guest may target its own code. Prime an instruction in
        // the same page, then require the JIT to discard that entry.
        for (auto engine : {&p.interp,&p.jit}) {
            auto& m = engine == &p.interp ? p.reference : p.translated;
            constexpr Va target = code+128;
            m.write(target,std::array<std::uint8_t,5>{0xb8,42,0,0,0});
            cpu.rip = target;
            engine->step(cpu,1);
            cpu.gpr[Rax] = 0;
            cpu.gpr[R10] = target;
            cpu.rip = code;
            engine->step(cpu,1);
            const auto prior = engine->counters().invalidations;
            cpu.rip = target;
            engine->step(cpu,1);
            check(cpu.gpr[Rax] == 42 && cpu.rip == target+5 &&
                  engine->counters().invalidations == prior + (engine == &p.jit),
                  "cache operation retained a translated code page");
        }
    }
}

void wide_compare_exchange(Pair& p) {
    for (unsigned bytes : {0,4,12,17}) {
        const auto generation = p.translated.generation(data);
        bool rejected = false;
        try { p.translated.compare_exchange_pair(data,bytes,{},{1,2}); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected && generation == p.translated.generation(data), "invalid compare-exchange width");
    }
    // Intel SDM Vol. 2A, CMPXCHG8B/CMPXCHG16B. Both outcomes write to
    // memory, and ZF is the only flag modified. EDX:EAX is low-half first.
    for (auto lock : {Bytes{},Bytes{0xf0}}) {
        auto op = lock;
        op.insert(op.end(),{0x0f,0xc7,0x0f});
        p.install(op);
        Cpu cpu;
        cpu.gpr[Rdi] = data + 7;
        cpu.gpr[Rax] = cpu.gpr[Rdx] = UINT64_MAX;
        cpu.gpr[Rbx] = 0xabababab76543210;
        cpu.gpr[Rcx] = 0xcdcdcdcdaabbccdd;
        cpu.rflags = 0x8d7;
        p.place(data + 7,0x1234567887654321);
        const auto old_tag = p.translated.generation(data);
        p.compare(cpu);
        check(cpu.gpr[Rax] == 0x87654321 && cpu.gpr[Rdx] == 0x12345678 &&
              p.translated.read<Va>(data+7) == 0x1234567887654321 && cpu.rflags == 0x897 &&
              p.translated.generation(data) != old_tag, "CMPXCHG8B mismatch and write-back");
        p.compare(cpu);
        check(cpu.gpr[Rax] == 0x87654321 && cpu.gpr[Rdx] == 0x12345678 &&
              p.translated.read<Va>(data+7) == 0xaabbccdd76543210 && cpu.rflags == 0x8d7,
              "CMPXCHG8B unaligned success");
        op.insert(op.begin()+lock.size(),0x48);
        p.install(op);
        cpu.gpr[Rdi] = data + 32;
        p.place(data+32,0x1234567887654321);
        p.place(data+40,0xffffffff77777777);
        p.compare(cpu);
        check(cpu.gpr[Rax] == 0x1234567887654321 && cpu.gpr[Rdx] == 0xffffffff77777777 &&
              cpu.rflags == 0x897, "CMPXCHG16B mismatch must return a coherent pair");
        p.compare(cpu);
        check(p.translated.read<Va>(data+32) == 0xabababab76543210 &&
              p.translated.read<Va>(data+40) == 0xcdcdcdcdaabbccdd && cpu.rflags == 0x8d7,
              "CMPXCHG16B stores RCX:RBX on success");
    }
}

void read_modify_write_faults(Pair& p) {
    // A modifying destination needs write permission even on failing
    // CMPXCHG or a masked shift count of zero. CMP/TEST/BT and the source
    // of an untaken CMOV instead require only read access.
    struct AccessCase { Bytes op; bool update; };
    const AccessCase cases[]{
        {{0x01,0x17},true}, {{0x11,0x17},true}, {{0x19,0x17},true}, {{0x29,0x17},true},
        {{0x09,0x17},true}, {{0x21,0x17},true}, {{0x31,0x17},true}, {{0xf7,0x17},true},
        {{0xf7,0x1f},true}, {{0xff,0x07},true}, {{0xff,0x0f},true},
        {{0x0f,0xab,0x17},true}, {{0x0f,0xb3,0x17},true}, {{0x0f,0xbb,0x17},true},
        {{0x0f,0xc1,0x17},true}, {{0x0f,0xb1,0x17},true}, {{0x87,0x17},true},
        {{0xc1,0x27,32},true}, {{0xd1,0x2f},true}, {{0xd1,0x3f},true},
        {{0xd1,0x07},true}, {{0xd1,0x0f},true}, {{0xd1,0x17},true}, {{0xd1,0x1f},true},
        {{0x0f,0xa4,0x17,1},true}, {{0x0f,0xac,0x17,1},true},
        {{0xf0,0x01,0x17},true}, {{0xf0,0x0f,0xb1,0x17},true},
        {{0x39,0x17},false}, {{0x85,0x17},false}, {{0x0f,0xa3,0x17},false},
        {{0x0f,0x44,0x17},false}, {{0x6b,0x17,3},false}, {{0x03,0x17},false}
    };
    struct Page { unsigned rights; Va offset; };
    unsigned caught{};
    const auto start = std::chrono::steady_clock::now();
    for (const auto& test : cases) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),test.op.begin(),test.op.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        for (const auto scenario : {Page{None,0},Page{Write,0},Page{Read,0},
                                    Page{Read | Write | Guard,0},Page{Read | Write,page_size-2}}) {
            if (!test.update && scenario.rights == Read) continue;
            for (auto engine : {&p.interp,&p.jit}) {
                auto& memory = engine == &p.interp ? p.reference : p.translated;
                const auto snapshot = memory.read<std::array<std::uint8_t,page_size>>(data);
                memory.protect(data,page_size,scenario.rights);
                const auto generation = memory.generation(data);
                const auto expected = test.update && scenario.rights != Write ? Write : Read;
                const bool guard = scenario.rights & Guard;
                Cpu c;
                c.rip = code;
                c.gpr[Rax] = 0x1122334455667788;
                c.gpr[Rdx] = 1;
                c.gpr[Rbx] = 0x7fffffff;
                c.gpr[Rdi] = data + scenario.offset;
                const auto before = engine->counters().instructions();
                bool fault = false;
                try {
                    if (engine == &p.interp) engine->step(c,1);
                    engine->step(c,3);
                } catch (const MemoryFault& e) {
                    fault = e.address == (scenario.offset ? end : data) && e.access == expected && e.guard == guard;
                }
                check(fault && c.rip == code+3 && c.rflags == 0x896 && c.gpr[Rbx] == 0x80000000 &&
                      c.gpr[Rax] == 0x1122334455667788 && c.gpr[Rdx] == 1 &&
                      engine->counters().instructions() == before+1 && !engine->counters().fallback &&
                      (memory.generation(data) != generation) == guard &&
                      memory.rights(data) == (scenario.rights & ~Guard),"RMW access or retirement on fault");
                memory.protect(data,page_size,Read | Write);
                check(memory.read<std::array<std::uint8_t,page_size>>(data) == snapshot,"partial RMW on fault");
                ++caught;
            }
        }
    }
    const auto elapsed = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start);
    std::printf("RMW/reader forms=%zu faults=%u fallback=0 time_ms=%.3f\n",std::size(cases),caught,elapsed.count());
}

void wide_faults(Pair& p) {
    struct FaultCase { Bytes op; Va at; unsigned rights, reason; };
    for (const auto& test : {
        FaultCase{{0xf0,0x0f,0xc7,0x0f},end-4,Read | Write,Write},
        FaultCase{{0xf0,0x48,0x0f,0xc7,0x0f},data+1,Read | Write,0xc0000005},
        FaultCase{{0x48,0x0f,0xc7,0x0f},data,Read,Write},
        FaultCase{{0x48,0x0f,0xc7,0x0f},data,Write,Read},
        FaultCase{{0x48,0x0f,0xc7,0x0f},data,Read | Write | Guard,Write},
        FaultCase{{0x0f,0xae,0x3f},end,Read | Write,Read},
        FaultCase{{0x0f,0xae,0x3f},data,Write,Read},
        FaultCase{{0xf2,0x48,0x0f,0x38,0xf1,0x07},end-4,Read | Write,Read},
        FaultCase{{0xf2,0x0f,0x38,0xf0,0x07},data,Write,Read},
        FaultCase{{0xf0,0xf2,0x0f,0x38,0xf0,0x07},data,Read | Write,0xc000001d},
        FaultCase{{0x0f,0xc7,0xcf},data,Read | Write,0xc000001d}}) {
        Bytes block{0x83,0xc3,1};
        block.insert(block.end(),test.op.begin(),test.op.end());
        block.insert(block.end(),{0x31,0xc0});
        p.install(block);
        for (auto engine : {&p.interp,&p.jit}) {
            auto& memory = engine == &p.interp ? p.reference : p.translated;
            const auto snapshot = memory.read<std::array<std::uint8_t,page_size>>(data);
            memory.protect(data,page_size,test.rights);
            Cpu cpu;
            cpu.rip = code;
            cpu.gpr[Rax] = 0x9876543210;
            cpu.gpr[Rdx] = 0x7070707070707070;
            cpu.gpr[Rbx] = 0x7fffffff;
            cpu.gpr[Rdi] = test.at;
            const auto before = engine->counters().instructions();
            bool caught = false;
            try {
                if (engine == &p.interp) engine->step(cpu,1);
                engine->step(cpu,3);
            } catch (const MemoryFault& e) {
                caught = e.address == (test.at >= end-4 ? end : test.at) && e.access == test.reason &&
                         e.guard == bool(test.rights & Guard);
            } catch (const CpuFault& e) {
                caught = e.address == code + 3 && e.code == test.reason;
            }
            memory.protect(data,page_size,Read | Write);
            check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rbx] == 0x80000000 &&
                  cpu.gpr[Rax] == 0x9876543210 && cpu.gpr[Rdx] == 0x7070707070707070 &&
                  engine->counters().instructions() == before + 1 &&
                  memory.read<std::array<std::uint8_t,page_size>>(data) == snapshot,
                  "imprecise compare-exchange, CRC32C or cache flush fault");
        }
    }
}

void wide_concurrency(Pair& p) {
    p.install({0xf0,0x48,0x0f,0xc7,0x0f}); // LOCK CMPXCHG16B [rdi]
    p.place(data,0);
    p.place(data + 8,UINT64_MAX);
    // Each successful writer increments a 64-bit sequence and stores its
    // complement in the same operation. Even failed comparisons must never
    // observe halves belonging to two different writes.
    std::array<bool,2> ok{};
    auto worker = [&](unsigned id) {
        Engine engine(p.translated,Mode::Jit);
        Cpu cpu;
        cpu.gpr[Rdi] = data;
        cpu.gpr[Rdx] = UINT64_MAX;
        unsigned successes{};
        for (unsigned attempt = 0; attempt < 8192 && successes < 2048; ++attempt) {
            cpu.gpr[Rbx] = cpu.gpr[Rax] + 1;
            cpu.gpr[Rcx] = ~cpu.gpr[Rbx];
            cpu.rip = code;
            engine.step(cpu,1);
            if (cpu.gpr[Rax] != ~cpu.gpr[Rdx]) return;
            if (cpu.rflags & 64) {
                ++successes;
                cpu.gpr[Rax] = cpu.gpr[Rbx];
                cpu.gpr[Rdx] = cpu.gpr[Rcx];
            }
        }
        ok[id] = successes == 2048 && !engine.counters().fallback;
    };
    std::thread thread(worker,1);
    worker(0);
    thread.join();
    check(ok[0] && ok[1] && p.translated.read<Va>(data) == 4096 &&
          p.translated.read<Va>(data+8) == ~Va{4096}, "concurrent paired compare-exchange");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0xb17'5eed);
    std::vector<Bytes> forms{{0x0f,0xc0,0xe0},{0x0f,0xb0,0xe3},{0x86,0xc4},{0x49,0x90},
                             {0xf0,0x00,0x21},{0xf0,0x0f,0xc0,0x21},{0xf0,0x0f,0xb0,0x21},
                             {0x0f,0xc7,0x0f},{0xf0,0x0f,0xc7,0x0f},{0x48,0x0f,0xc7,0x0f},
                             {0xf0,0x48,0x0f,0xc7,0x0f},
                             {0xf2,0x0f,0x38,0xf0,0xe3},{0xf2,0x0f,0x38,0xf0,0xc4},
                             {0xf2,0x0f,0x38,0xf0,0x01},{0x66,0xf2,0x0f,0x38,0xf1,0x01},
                             {0xf2,0x0f,0x38,0xf1,0x01},{0xf2,0x48,0x0f,0x38,0xf1,0x01},
                             {0xf2,0x4d,0x0f,0x38,0xf1,0xd3},{0xf2,0x48,0x0f,0x38,0xf1,0xc0}};
    for (auto prefix : {Bytes{},Bytes{0x66},Bytes{0x48}}) {
        for (Bytes suffix : {Bytes{0x87,0x11},Bytes{0x0f,0xb1,0xd3},Bytes{0x0f,0xc1,0xd3},
                             Bytes{0x0f,0xa3,0x11},Bytes{0x0f,0xab,0xd3},Bytes{0x0f,0xb3,0xd3},
                             Bytes{0x0f,0xbb,0xd3},Bytes{0x0f,0xba,0xeb,0xff},Bytes{0x0f,0xba,0x31,0x67}}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(),suffix.begin(),suffix.end());
            forms.push_back(bytes);
        }
        for (Bytes suffix : {Bytes{0x01,0x11},Bytes{0x09,0x11},Bytes{0x11,0x11},Bytes{0x19,0x11},
                             Bytes{0x21,0x11},Bytes{0x29,0x11},Bytes{0x31,0x11},Bytes{0x83,0x01,0x81},
                             Bytes{0xf7,0x11},Bytes{0xf7,0x19},Bytes{0xff,0x01},Bytes{0xff,0x09},
                             Bytes{0x0f,0xab,0x11},Bytes{0x0f,0xb3,0x11},Bytes{0x0f,0xbb,0x11},
                             Bytes{0x0f,0xc1,0x11},Bytes{0x0f,0xb1,0x11}}) {
            auto bytes = prefix;
            bytes.insert(bytes.begin(),0xf0);
            bytes.insert(bytes.end(),suffix.begin(),suffix.end());
            forms.push_back(bytes);
        }
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : forms) {
        p.install(bytes);
        const auto instruction = decode(p.reference,code);
        for (int i = 0; i < 256; ++i) {
            Cpu cpu;
            for (auto& r : cpu.gpr) r = random();
            cpu.rflags |= random() & 0x8d5;
            if (instruction.op == Op::CmpxchgPair) {
                const bool wide = instruction.dst.width == 128;
                cpu.gpr[Rdi] = data + 64;
                const auto lo = wide ? cpu.gpr[Rax] :
                    std::uint32_t(cpu.gpr[Rax]) | (cpu.gpr[Rdx] << 32);
                p.place(data + 64,i % 3 == 1 ? random() : lo);
                p.place(data + 72,i % 3 == 2 ? random() : cpu.gpr[Rdx]);
            } else {
                cpu.gpr[Rcx] = data + 41;
                cpu.gpr[Rdx] = i - 128;
                p.place(cpu.gpr[Rcx],i % 3 ? random() : cpu.gpr[Rax]);
            }
            p.compare(cpu);
        }
    }
    const auto& c = p.jit.counters();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::printf("seed=0xb175eed forms=%zu jit=%llu code_bytes=%llu fallback=%llu time_ms=%.3f\n",
        forms.size(),c.jit_instructions,c.code_bytes,c.fallback,std::chrono::duration<double,std::milli>(elapsed).count());
}

void fault_and_concurrency(Pair& p) {
    Cpu cpu;
    cpu.rip = code;
    cpu.gpr[Rcx] = end - 2;
    cpu.gpr[Rdx] = 1;
    cpu.gpr[Rbx] = 0x7fffffff;
    p.place(end-8,0xa5bc000000000000);
    p.install({0x83,0xc3,1,0xf0,0x0f,0xc1,0x11,0x31,0xdb});
    bool caught = false;
    const auto before = p.jit.counters().jit_instructions;
    try { p.jit.step(cpu,3); }
    catch (const MemoryFault& e) { caught = e.address == end && e.access == Write; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rdx] == 1 &&
          p.translated.read<std::uint16_t>(end - 2) == 0xa5bc && p.jit.counters().jit_instructions == before + 1,
          "faulting LOCK XADD left partial effects");
    p.install({0xf0,0x0f,0xc1,0x11});
    p.place(data,0);
    std::array<Va,2> sums{}, retired{}, fallback{};
    auto worker = [&](unsigned id) {
        Engine engine(p.translated,Mode::Jit);
        Cpu state;
        state.gpr[Rcx] = data;
        for (unsigned i = 0; i < 4096; ++i) {
            state.rip = code;
            state.gpr[Rdx] = 1;
            engine.step(state,1);
            sums[id] += state.gpr[Rdx];
        }
        retired[id] = engine.counters().jit_instructions;
        fallback[id] = engine.counters().fallback;
    };
    std::thread thread(worker,1);
    worker(0);
    thread.join();
    check(p.translated.read<unsigned>(data) == 8192 && sums[0] + sums[1] == 8192 * 8191 / 2 &&
          retired[0] + retired[1] == 8192 && !fallback[0] && !fallback[1], "concurrent LOCK XADD");
}

} // namespace

int main() try {
    Pair pair;
    known(pair);
    identity(pair);
    cpuid(pair);
    crc32c(pair);
    timestamps_and_flush(pair);
    wide_compare_exchange(pair);
    wide_faults(pair);
    read_modify_write_faults(pair);
    randomized(pair);
    fault_and_concurrency(pair);
    wide_concurrency(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"atomic JIT: %s\n",e.what());
    return 1;
}
