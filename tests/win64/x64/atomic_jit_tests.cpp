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
            cpu.rip != other.rip || cpu.rflags != other.rflags ||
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
    check(cpu.gpr[Rax] == 1 && cpu.gpr[Rbx] == 0x756e6547 && cpu.gpr[Rdx] == 0x49656e69 &&
          cpu.gpr[Rcx] == 0x6c65746e && cpu.rflags == 0x8d7, "CPUID synthetic vendor leaf");
    cpu.gpr[Rax] = 1;
    p.compare(cpu);
    check(cpu.gpr[Rcx] == (1 << 23) && cpu.gpr[Rdx] == ((1 << 4) | (1 << 15)),
          "CPUID must not advertise incomplete ISA extensions");
    cpu.gpr[Rax] = 7;
    p.compare(cpu);
    check(!(cpu.gpr[Rax] | cpu.gpr[Rbx] | cpu.gpr[Rcx] | cpu.gpr[Rdx]),
          "unknown feature leaf must be empty");
    cpu.gpr[Rax] = 0x80000001;
    p.compare(cpu);
    check(cpu.gpr[Rdx] == (1 << 29) && cpu.gpr[Rcx] == 0x21, "long mode, LAHF and ABM");
}

void randomized(Pair& p) {
    std::mt19937_64 random(0xb17'5eed);
    std::vector<Bytes> forms{{0x0f,0xc0,0xe0},{0x0f,0xb0,0xe3},{0x86,0xc4},{0x49,0x90},
                             {0xf0,0x00,0x21},{0xf0,0x0f,0xc0,0x21},{0xf0,0x0f,0xb0,0x21}};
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
        for (int i = 0; i < 256; ++i) {
            Cpu cpu;
            for (auto& r : cpu.gpr) r = random();
            cpu.rflags |= random() & 0x8d5;
            cpu.gpr[Rcx] = data + 41;
            cpu.gpr[Rdx] = i - 128;
            p.place(cpu.gpr[Rcx],i % 3 ? random() : cpu.gpr[Rax]);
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
    p.install({0x83,0xc3,1,0xf0,0x0f,0xc1,0x11,0x31,0xdb});
    bool caught = false;
    const auto before = p.jit.counters().jit_instructions;
    try { p.jit.step(cpu,3); }
    catch (const MemoryFault& e) { caught = e.address == end && e.access == Write; }
    check(caught && cpu.rip == code + 3 && cpu.rflags == 0x896 && cpu.gpr[Rdx] == 1 &&
          !p.translated.read<std::uint16_t>(end - 2) && p.jit.counters().jit_instructions == before + 1,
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
    cpuid(pair);
    randomized(pair);
    fault_and_concurrency(pair);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"atomic JIT: %s\n",e.what());
    return 1;
}
