#include "win64/engine.hpp"
#include "win64/jit/cache.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {
constexpr Va code = 0x20000, stack = 0x30000;
using Bytes = std::vector<std::uint8_t>;

void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}
void equal(const Cpu& a, const Cpu& b, const Bytes& bytes) {
    if (std::equal(std::begin(a.gpr), std::end(a.gpr), std::begin(b.gpr)) &&
        a.rip == b.rip && a.rflags == b.rflags && a.gs_base == b.gs_base &&
        a.mxcsr == b.mxcsr && !std::memcmp(a.xmm, b.xmm, sizeof(a.xmm)) &&
        !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)) && a.x87 == b.x87) return;
    std::fprintf(stderr, "block");
    for (auto v : bytes) std::fprintf(stderr, " %02x", v);
    std::fprintf(stderr, " oracle vs jit RIP %llx/%llx flags %llx/%llx\n", a.rip,b.rip,a.rflags,b.rflags);
    for (unsigned i = 0; i < 16; ++i) if (a.gpr[i] != b.gpr[i])
        std::fprintf(stderr, "gpr[%u] %llx/%llx\n", i, a.gpr[i], b.gpr[i]);
    throw std::runtime_error("differential mismatch");
}

void differential() {
    // All byte operations have an exhaustive independent truth table in
    // oracle_tests. Sweep extra widths, partial registers and flag consumers
    // here, including values overflowing at the 64-bit sign boundary.
    Memory memory;
    memory.map(code, page_size, Read | Write | Execute);
    Engine jit(memory, Mode::Jit), oracle(memory, Mode::Interpreter);
    std::mt19937_64 random(0xb10c'2026u);
    std::vector<Bytes> instructions;
    for (auto prefix : {Bytes{}, Bytes{0x66}, Bytes{0x48}}) {
        for (auto op : {1, 9, 0x11, 0x19, 0x21, 0x29, 0x31, 0x39, 0x85, 0x89}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(), {static_cast<std::uint8_t>(op), 0xc8});
            instructions.push_back(bytes);
        }
        for (Bytes suffix : {Bytes{0x0f,0xaf,0xc1}, Bytes{0x6b,0xc1,0x80}, Bytes{0xf7,0xd0},
                             Bytes{0xf7,0xd8}, Bytes{0xff,0xc0}, Bytes{0xff,0xc8},
                             Bytes{0xd3,0xe0}, Bytes{0xd3,0xe8}, Bytes{0xd3,0xf8},
                             Bytes{0x8d,0x44,0x89,0xe0}}) {
            auto bytes = prefix;
            bytes.insert(bytes.end(),suffix.begin(),suffix.end());
            instructions.push_back(bytes);
        }
    }
    for (Bytes bytes : {Bytes{0x00,0xcc}, Bytes{0x02,0xc4}, Bytes{0x88,0xe0}, Bytes{0x40,0x88,0xc4},
         Bytes{0x41,0x89,0xc1}, Bytes{0x48,0x0f,0xbe,0xc8}, Bytes{0x4c,0x63,0xc8},
         Bytes{0x48,0xd3,0xc0}, Bytes{0xd3,0xc8}, Bytes{0xd2,0xf8}, Bytes{0xd2,0xe0}})
        instructions.push_back(bytes);
    for (unsigned cc=0; cc<16; ++cc) {
        instructions.push_back({static_cast<std::uint8_t>(0x70+cc),0x40});
        instructions.push_back({0x0f,static_cast<std::uint8_t>(0x90+cc),0xc4});
        instructions.push_back({0x0f,static_cast<std::uint8_t>(0x40+cc),0xc1});
    }
    const auto start = std::chrono::steady_clock::now();
    for (const auto& bytes : instructions) {
        memory.write(code, bytes.data(), bytes.size());
        for (int i = 0; i < 256; ++i) {
            Cpu a;
            a.rip = code;
            for (auto& r : a.gpr) r = random();
            a.rflags |= random() & 0x8d5;
            if (i < 128) a.gpr[Rcx] = i;
            if (i < 8) a.gpr[Rax] = (Va{1} << (8 * (i+1) - 1)) - (i & 1);
            auto b = a;
            oracle.step(a, 1);
            jit.step(b, 1);
            equal(a,b,bytes);
        }
    }
    const auto& c = jit.counters();
    check(c.jit_blocks == instructions.size() * 256 && !c.fallback, "unexpected fallback");
    std::printf("seed=0xb10c2026 blocks=%llu cases=%zu code=%llu time_ms=%.2f\n", c.jit_blocks,
        instructions.size(), c.code_bytes,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

// Inject guest patching at exact stages of translation. Each hook runs
// after the translator has taken a page generation. No sleeps or races
// between test threads are needed to reproduce a stale translation.
class PatchingCache final : public jit::CodeCache {
    Memory& memory;
    mutable unsigned during_lookup;
    bool during_publish;
    void patch(unsigned value) const {
        memory.protect(code,page_size,Read|Write);
        memory.write<unsigned>(code+1,value);
        memory.protect(code,page_size,Read|Execute);
    }
public:
    PatchingCache(Memory& m,unsigned count,bool late)
        : memory(m), during_lookup(count), during_publish(late) {}
    const jit::CachedBlock* lookup(Va) const override {
        if (during_lookup) patch(42 + --during_lookup);
        return nullptr;
    }
    bool remember(Va, unsigned, std::span<const std::uint8_t>,
                  std::span<const std::uint32_t>) override {
        if (during_publish) {
            during_publish=false;
            patch(73);
        }
        return false;
    }
};

// Reusing a translation after a protection change is an in-process hit.
// Only a record read from the previous process counts as a disk restore.
void cache_origin() {
    struct Single : jit::CodeCache {
        jit::CachedBlock block{};
        const jit::CachedBlock* lookup(Va pc) const override {
            return pc==code && block.length ? &block : nullptr;
        }
        bool remember(Va, unsigned count, std::span<const std::uint8_t> bytes,
                      std::span<const std::uint32_t> words) override {
            block = {count,{bytes.begin(),bytes.end()},{words.begin(),words.end()}};
            return true;
        }
    } store;
    Memory m;
    m.map(code,page_size,Read|Write);
    const Bytes bytes{0xb8,73,0,0,0,0xeb,0};
    m.write(code,bytes.data(),bytes.size());
    m.protect(code,page_size,Read|Execute);
    Engine jit(m,Mode::Jit);
    jit.attach(store);
    auto run = [&] {
        Cpu c;
        c.rip=code;
        jit.step(c,2);
        check(c.gpr[Rax]==73 && c.rip==code+7,"cache origin state");
    };
    run();
    m.flush(code,bytes.size());
    run();
    const auto& stats=jit.counters();
    check(stats.cache_hits==1 && !stats.persistent_hits && stats.translations==1,
          "local reuse counted as cold disk restore");
    store.block.from_disk=true;
    m.flush(code,bytes.size());
    run();
    check(stats.cache_hits==1 && stats.persistent_hits==1 && stats.jit_instructions==6 &&
          !stats.fallback && !stats.interpreted,"disk restore counted as local reuse");
}

void translation_race() {
    for (const bool late : {false,true}) {
        Memory m;
        m.map(code,page_size,Read|Write);
        const Bytes bytes{0xb8,1,0,0,0,0xeb,0}; // mov eax,1 / jmp next
        m.write(code,bytes.data(),bytes.size());
        m.protect(code,page_size,Read|Execute);
        PatchingCache injection(m,late ? 0 : 7,late);
        Engine engine(m,Mode::Jit);
        engine.attach(injection);
        Cpu cpu;
        cpu.rip=code;
        engine.step(cpu,2);
        const auto& stats=engine.counters();
        check(!stats.interpreted && !stats.fallback,"guest patch became interpreter fallback");
        check(stats.translation_retries==(late ? 1 : 7),"incorrect number of invalidation retries");
        check(cpu.gpr[Rax]==(late ? 73 : 42) && cpu.rip==code+7,"published stale guest bytes");
        check(stats.jit_instructions==2 && stats.jit_blocks==1,"retry double-counted guest operations");
    }
}

void bounded_fallback() {
    // Continuously replace the source until the translator exhausts its
    // retry budget. Only the single instruction actually interpreted
    // counts as a fallback. Once the source stabilizes the JIT must resume.
    Memory m;
    m.map(code,page_size,Read|Write);
    const Bytes bytes{0xb8,1,0,0,0,0xeb,0};
    m.write(code,bytes.data(),bytes.size());
    m.protect(code,page_size,Read|Execute);
    PatchingCache injection(m,64,false);
    Engine engine(m,Mode::Jit);
    engine.attach(injection);
    Cpu cpu;
    cpu.rip = code;
    engine.step(cpu,2);
    const auto& c = engine.counters();
    check(cpu.gpr[Rax] == 42 && cpu.rip == code+5 && c.translation_retries == 64 &&
          c.interpreted == 1 && c.fallback == 1 && !c.jit_instructions && !c.jit_blocks,
          "hidden interpreter fallback during repeated invalidation");
    engine.step(cpu,1);
    check(cpu.rip == code+7 && c.jit_instructions == 1 && c.jit_blocks == 1 &&
          c.interpreted == 1 && c.fallback == 1, "JIT did not recover after patching stopped");
}

void private_stores() {
    // An ordinary private RX function has several consecutive stores.
    // push rbx / push rax / mov [rcx],eax / add eax,1 / jmp next
    const Bytes bytes{0x53,0x50,0x89,0x01,0x83,0xc0,1,0xeb,0};
    Memory m;
    m.map(code,page_size,Read|Write);
    m.map(stack,page_size,Read|Write);
    m.write(code,bytes.data(),bytes.size());
    m.protect(code,page_size,Read|Execute);
    Engine jit(m,Mode::Jit);
    auto start = [] {
        Cpu c;
        c.rip=code;
        c.gpr[Rsp]=stack+64;
        c.gpr[Rax]=0x7fffffffu;
        c.gpr[Rbx]=0x1234567887654321ull;
        c.gpr[Rcx]=stack+3;
        return c;
    };
    auto c=start();
    jit.step(c,100);
    check(c.rip==code+9 && c.gpr[Rsp]==stack+48 && c.gpr[Rax]==0x80000000u &&
          c.rflags==0x896 && m.read<Va>(stack+56)==c.gpr[Rbx] &&
          m.read<Va>(stack+48)==0x7fffffff && m.read<unsigned>(stack+3)==0x7fffffff &&
          jit.counters().jit_instructions==5 && jit.counters().jit_blocks==1,
          "store to data ended private RX block");
    for (unsigned budget : {2,1,3,4,5,8,1,5}) {
        auto expected=start();
        Engine reference(m,Mode::Interpreter);
        for (unsigned i=0;i<std::min(5u,budget);++i) reference.step(expected,1);
        c=start();
        const auto before=jit.counters().jit_instructions;
        jit.step(c,budget);
        equal(expected,c,bytes);
        check(jit.counters().jit_instructions==before+std::min(5u,budget),"store prefix budget");
    }
    // A precise fault must not undo the preceding pushes or corrupt the
    // next invocation's frame. The RX store cannot silently patch code.
    for (Va dst : {code+4,stack+page_size-1}) {
        c=start();
        c.gpr[Rcx]=dst;
        const auto before=jit.counters().jit_instructions;
        bool caught=false;
        try { jit.step(c,5); }
        catch (const MemoryFault& e) { caught=e.access==Write &&
            e.address==(dst<stack ? dst : stack+page_size); }
        check(caught && c.rip==code+2 && c.gpr[Rsp]==stack+48 && c.gpr[Rax]==0x7fffffffu &&
              jit.counters().jit_instructions==before+2,"fault after two pushes was imprecise");
        c=start();
        jit.step(c,5);
        check(c.rip==code+9 && c.gpr[Rax]==0x80000000u,"stale error in reused execution frame");
    }
    // Changing only permissions must revoke the entire longer block.
    m.protect(code,page_size,Read|Write|Execute);
    c=start();
    jit.step(c,5);
    check(c.rip==code+1 && c.gpr[Rsp]==stack+56 && !jit.counters().fallback,
          "private RX block survived transition to RWX");
}

void fault_and_smc() {
    Memory m;
    Engine jit(m, Mode::Jit);
    m.map(code, 2 * page_size, Read | Write | Execute);
    m.map(stack, page_size, Read | Write);
    // mov eax,0x7fffffff ; add eax,1 ; mov [rcx],eax
    Bytes bytes{0xb8,255,255,255,0x7f, 0x83,0xc0,1, 0x89,0x01};
    m.write(code, bytes.data(), bytes.size());
    Cpu cpu;
    cpu.rip = code;
    cpu.gpr[Rcx] = stack + page_size - 1;
    bool caught = false;
    try { jit.step(cpu, 100); }
    catch (const MemoryFault& f) { caught = f.access == Write && f.address == stack + page_size; }
    check(caught && cpu.rip == code + 8 && cpu.gpr[Rax] == 0x80000000 && cpu.rflags == 0x896 &&
        !m.read<std::uint8_t>(cpu.gpr[Rcx]) && jit.counters().jit_instructions == 2, "imprecise JIT fault");
    const auto at = code + page_size - 2;
    const Bytes imm{0xb8,0x2a,0,0,0};
    m.write(at, imm.data(), imm.size());
    cpu.rip = at;
    jit.step(cpu,1);
    check(cpu.gpr[Rax] == 42, "page-crossing MOV");
    m.write<std::uint8_t>(at+2,1);
    cpu.rip = at;
    jit.step(cpu,1);
    check(cpu.gpr[Rax] == 298 && jit.counters().invalidations == 1, "stale second page");
    m.unmap(code + page_size,page_size);
    m.map(code + page_size,page_size,Read | Write | Execute);
    cpu.rip = at;
    jit.step(cpu,1);
    check(cpu.gpr[Rax] == 42 && jit.counters().invalidations == 2, "stale remapped page");
    // MOV byte [RIP+1],0x34 modifies the very next MOV's immediate.
    const Bytes patch{0xc6,0x05,1,0,0,0,0x34, 0xb8,0,0,0,0};
    m.write(code,patch.data(),patch.size());
    cpu.rip = code;
    jit.step(cpu,2);
    check(cpu.rip == code+7, "store must end translation before SMC");
    jit.step(cpu,1);
    check(cpu.gpr[Rax] == 0x34, "in-block SMC patch");
    // STC sets only CF, including when it was already set.
    m.write<std::uint8_t>(code,0xf9);
    const auto before = jit.counters().jit_instructions;
    for (unsigned flags = 0; flags < 4096; ++flags) {
        cpu.rip = code;
        cpu.rflags = flags | 2;
        jit.step(cpu,1);
        check(cpu.rflags == (flags | 3) && cpu.rip == code+1, "STC changed unrelated status bits");
    }
    check(jit.counters().jit_instructions == before+4096 && !jit.counters().fallback &&
          !jit.counters().interpreted, "STC was not translated");
}
} // namespace

int main() try {
    differential();
    bounded_fallback();
    fault_and_smc();
    translation_race();
    cache_origin();
    private_stores();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "JIT: %s\n",e.what());
    return 1;
}
