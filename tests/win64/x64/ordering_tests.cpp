#include "win64/engine.hpp"

#include <array>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace transmute::win64;

namespace {

// Intel SDM Vol. 3A §§9.1.1 and 9.2.3. All accesses target ordinary
// write-back memory, with distinct cache lines for x, y and the lock.
// Round barriers synchronize the harness only. There are no host fences
// between instructions in any participant's guest program.
constexpr Va code = 0x10000, x = 0x20000, y = x+128, lock_cell = x+256;
constexpr Va first = 0x1122334455667788, second = 0xeeddccbbaa998877;
constexpr unsigned rounds = 512;

struct Program {
    std::vector<std::uint8_t> bytes;
    unsigned instructions;
    bool reverse{};
};
struct Observation { Va ax, bx; };
using Results = std::array<Observation,4>;
enum class Stores { BothWords, FirstWord, Qword };

void litmus(Mode mode, Counters& total, const char* name, const std::vector<Program>& programs,
            bool (*forbidden)(const Results&), Stores stores = Stores::BothWords, unsigned displacement = 0) {
    Memory memory;
    memory.map(code,page_size,Read | Write | Execute);
    memory.map(x,page_size,Read | Write);
    const auto count = programs.size();
    std::array<std::unique_ptr<Engine>,4> engines;
    std::array<std::thread,4> workers;
    std::array<std::exception_ptr,4> errors;
    Results results{};
    std::barrier phase(count+1);
    for (unsigned i = 0; i < count; ++i) {
        const auto& p = programs[i];
        memory.write(code+64*i,p.bytes.data(),p.bytes.size());
        engines[i] = std::make_unique<Engine>(memory,mode);
    }
    for (unsigned i = 0; i < count; ++i) workers[i] = std::thread([&,i] {
        auto& engine = *engines[i];
        const auto& p = programs[i];
        for (unsigned round = 0; round < rounds; ++round) {
            Cpu cpu;
            cpu.rip = code+64*i;
            cpu.gpr[Rax] = cpu.gpr[Rbx] = 1;
            cpu.gpr[Rcx] = p.reverse ? y : x + displacement;
            cpu.gpr[Rdx] = p.reverse ? x + displacement : y;
            cpu.gpr[R8] = lock_cell;
            cpu.gpr[Rdi] = first;
            cpu.gpr[Rsi] = second;
            const auto stop = engine.counters().instructions() + p.instructions;
            phase.arrive_and_wait();
            if (!errors[i]) try {
                for (unsigned n = 0; n < p.instructions && engine.counters().instructions() < stop; ++n)
                    engine.step(cpu,stop-engine.counters().instructions());
                if (cpu.rip != code+64*i+p.bytes.size() || engine.counters().instructions() != stop)
                    throw std::runtime_error("incorrect guest instruction boundary");
                results[i] = {cpu.gpr[Rax],cpu.gpr[Rbx]};
            } catch (...) {
                // Keep participating so a failed assertion cannot deadlock the other threads.
                errors[i] = std::current_exception();
            }
            phase.arrive_and_wait();
        }
    });
    unsigned failures = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        memory.write<Va>(x+displacement,0);
        memory.write<Va>(y,0);
        memory.write<Va>(lock_cell,0);
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        // A missing producer store can otherwise make an ordering test
        // pass vacuously (for example if a reader always sees y == 0).
        const auto final_x = memory.read<Va>(x+displacement), final_y = memory.read<Va>(y);
        const auto valid_x = stores == Stores::Qword ? (final_x == first || final_x == second) : final_x == 1;
        failures += !valid_x || final_y != (stores == Stores::BothWords) || forbidden(results);
    }
    for (unsigned i = 0; i < count; ++i) workers[i].join();
    for (unsigned i = 0; i < count; ++i) {
        if (errors[i]) std::rethrow_exception(errors[i]);
        auto c = engines[i]->counters();
        if (c.fallback || c.instructions() != rounds * programs[i].instructions ||
            (mode == Mode::Jit ? c.interpreted : c.jit_instructions))
            throw std::runtime_error("unexpected fallback or retirement count");
        total.jit_instructions += c.jit_instructions;
        total.interpreted += c.interpreted;
        total.code_bytes += c.code_bytes;
    }
    if (failures) {
        std::fprintf(stderr,"%s: %u/%u forbidden observations\n",name,failures,rounds);
        throw std::runtime_error("x64 memory ordering violation");
    }
}

void run(Mode mode) {
    const auto start = std::chrono::steady_clock::now();
    Counters total;
    // Message passing: x=1; y=1 vs. read y; read x. Seeing y publishes x.
    const auto stale = [](const Results& r) { return r[1].ax == 1 && r[1].bx == 0; };
    litmus(mode,total,"MP",{{{0x89,0x01,0x89,0x02},2},{{0x8b,0x02,0x8b,0x19},2}},stale);
    litmus(mode,total,"MP SFENCE/LFENCE",{
        {{0x89,0x01,0x0f,0xae,0xf8,0x89,0x02},3},
        {{0x8b,0x02,0x0f,0xae,0xe8,0x8b,0x19},3}},stale);
    // Store buffering: both reads can see zero unless an ordering point
    // separates the store and load in each participant.
    const auto both_zero = [](const Results& r) { return !r[0].ax && !r[1].ax; };
    const auto symmetric = [&](const char* name, Program p, bool (*forbidden)(const Results&)) {
        auto reverse = p;
        reverse.reverse = true;
        litmus(mode,total,name,{p,reverse},forbidden);
    };
    symmetric("SB",{{0x89,0x01,0x8b,0x02},2},[](const Results& r) {
        return r[0].ax > 1 || r[1].ax > 1;
    });
    symmetric("SB MFENCE",{{0x89,0x01,0x0f,0xae,0xf0,0x8b,0x02},3},both_zero);
    symmetric("SB LOCK ADD",{{0x89,0x01,0xf0,0x41,0x83,0x00,0,0x8b,0x02},3},both_zero);
    symmetric("SB XCHG",{{0x89,0x01,0x41,0x87,0x18,0x8b,0x02},3},both_zero);
    // Load buffering: a pair of earlier loads cannot both observe later stores.
    symmetric("LB",{{0x8b,0x01,0x89,0x1a},2},[](const Results& r) {
        return r[0].ax == 1 && r[1].ax == 1;
    });
    litmus(mode,total,"same-address coherence",{
        {{0x89,0x01},1},{{0x8b,0x01,0x8b,0x19},2}},stale,Stores::FirstWord);
    // Independent readers cannot observe independent writes in opposite orders.
    litmus(mode,total,"IRIW",{
        {{0x89,0x01},1},{{0x89,0x02},1},
        {{0x8b,0x01,0x8b,0x1a},2},{{0x8b,0x02,0x8b,0x19},2}},[](const Results& r) {
        return r[2].ax == 1 && !r[2].bx && r[3].ax == 1 && !r[3].bx;
    });
    // The aligned and unaligned qwords stay inside a single cache line.
    for (unsigned displacement : {0,3}) litmus(mode,total,"untorn qword",{
        {{0x48,0x89,0x39},1},{{0x48,0x89,0x31},1},{{0x48,0x8b,0x01},1}},[](const Results& r) {
        return r[2].ax && r[2].ax != first && r[2].ax != second;
    },Stores::Qword,displacement);
    const auto elapsed = std::chrono::steady_clock::now()-start;
    std::printf("ordering rounds=%u jit=%llu interpreted=%llu bytes=%llu fallback=%llu %.3f ms\n",
                rounds,total.jit_instructions,total.interpreted,total.code_bytes,total.fallback,
                std::chrono::duration<double,std::milli>(elapsed).count());
}

} // namespace

int main() try {
    run(Mode::Interpreter);
    run(Mode::Jit);
} catch (const std::exception& e) {
    std::fprintf(stderr,"ordering: %s\n",e.what());
    return 1;
}
