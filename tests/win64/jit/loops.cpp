#include "win64/engine.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <random>
#include <vector>

using namespace transmute::win64;

using Bytes = std::vector<std::uint8_t>;

int main() try {
    constexpr Va code = 0x401000;
    Memory m;
    m.map(code, page_size, Read | Write | Execute);
    Engine jit(m, Mode::Jit), oracle(m, Mode::Interpreter);
    std::mt19937_64 random(0xf17e020);
    unsigned tested{};
    for (Bytes body : {
         Bytes{0x89,0xc1, 0xc1,0xe9,5, 0x31,0xc1, 0x6b,0xc1,0x33, 0x83,0xc0,7, 0xc1,0xc0,3},
         Bytes{0x48,0x01,0xc8}, Bytes{0x29,0xc8}, Bytes{0x31,0xc8},
         Bytes{0x48,0x89,0xc1, 0x48,0xc1,0xe9,7, 0x48,0x31,0xc1, 0x48,0x6b,0xc1,0xfd},
         Bytes{0x83,0xc0,3, 0xc1,0xe8,2}, Bytes{0xc1,0xc8,0x11}, Bytes{0x31,0xc0}, Bytes{0x90}}) {
        for (auto ending : {Bytes{0xff,0xca}, Bytes{0x83,0xea,1}, Bytes{0x48,0xff,0xca}}) {
            const auto pc = code + 128 * tested++;
            auto bytes = body;
            bytes.insert(bytes.end(),ending.begin(),ending.end());
            bytes.push_back(0x75);
            bytes.push_back(static_cast<std::uint8_t>(-bytes.size()-1));
            m.write(pc,bytes.data(),bytes.size());
            for (Va n : {1,2,3,31,255,8193}) {
                Cpu a;
                a.rip = pc;
                a.rflags |= random() & 0x8d5;
                for (auto& r : a.gpr) r = random();
                a.gpr[Rdx] = n;
                auto b = a;
                auto before = jit.counters().instructions();
                jit.step(b, n == 31 ? 23 : 100'000);
                auto delta = jit.counters().instructions() - before;
                for (Va i=0; i<delta; ++i) oracle.step(a,1);
                if (a.rip != b.rip || a.rflags != b.rflags ||
                    !std::equal(std::begin(a.gpr),std::end(a.gpr),std::begin(b.gpr))) {
                    std::fprintf(stderr, "body=%u n=%llu delta=%llu flags=%llx/%llx pc=%llx/%llx\n",
                        tested, n, delta, a.rflags,b.rflags,a.rip,b.rip);
                    throw std::runtime_error("linked loop state mismatch");
                }
                if (n == 31 && delta > 23) throw std::runtime_error("instruction budget overrun");
                if (n == 255 && b.rip == pc) throw std::runtime_error("loop link missing");
            }
        }
    }
    const auto& c = jit.counters();
    std::printf("loops=%u executions=%llu instructions=%llu fallback=%llu\n",
        tested,c.jit_blocks,c.jit_instructions,c.fallback);
    return c.fallback ? 1 : 0;
} catch(const std::exception& e) {
    std::fprintf(stderr, "loop test: %s\n", e.what());
    return 1;
}
