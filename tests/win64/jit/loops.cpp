#include "win64/engine.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace transmute::win64;

using Bytes = std::vector<std::uint8_t>;

int main() try {
    constexpr Va code = 0x401000;
    Memory m;
    m.map(code, 4 * page_size, Read | Write | Execute);
    Engine jit(m, Mode::Jit), oracle(m, Mode::Interpreter);
    std::mt19937_64 random(0xf17e020);
    unsigned tested{};
    for (Bytes body : {
         Bytes{0x89,0xc1, 0xc1,0xe9,5, 0x31,0xc1, 0x6b,0xc1,0x33, 0x83,0xc0,7, 0xc1,0xc0,3},
         Bytes{0x48,0x01,0xc8}, Bytes{0x29,0xc8}, Bytes{0x31,0xc8},
         Bytes{0x48,0x89,0xc1, 0x48,0xc1,0xe9,7, 0x48,0x31,0xc1, 0x48,0x6b,0xc1,0xfd},
         Bytes{0x83,0xc0,3, 0xc1,0xe8,2}, Bytes{0xc1,0xc8,0x11}, Bytes{0x31,0xc0}, Bytes{0x90},
         // movdqa + shift + xor, with two distinct visible destinations.
         Bytes{0x66,0x0f,0x6f,0xc8, 0x66,0x0f,0x72,0xf1,13, 0x66,0x0f,0xef,0xc8,
               0x66,0x0f,0x6f,0xc1, 0x66,0x0f,0x72,0xd0,17, 0x66,0x0f,0xef,0xc1},
         Bytes{0x66,0x45,0x0f,0x6f,0xf7, 0x66,0x41,0x0f,0x71,0xe6,255, 0x66,0x41,0x0f,0xfd,0xc6},
         Bytes{0x66,0x0f,0x73,0xd0,64, 0x66,0x0f,0xeb,0xc8},
         Bytes{0x66,0x0f,0x71,0xf2,0, 0x66,0x0f,0xfa,0xd3, 0x66,0x0f,0xdb,0xe4},
         Bytes{0x66,0x0f,0x6f,0xc2, 0x66,0x0f,0x73,0xf0,32, 0x66,0x0f,0xd4,0xc2},
         Bytes{0x66,0x0f,0x72,0xe3,31, 0x66,0x0f,0xef,0xcb, 0x31,0xc8, 0x66,0x0f,0xfc,0xc0},
         Bytes{0xf3,0x0f,0x7f,0xca, 0x66,0x0f,0x71,0xf2,3, 0x66,0x0f,0xf9,0xc2}}) {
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
                for (auto& xmm : a.xmm) for (auto& byte : xmm) byte = random();
                for (auto& upper : a.ymm_hi) for (auto& byte : upper) byte = random();
                a.gpr[Rdx] = n;
                auto b = a;
                auto before = jit.counters().instructions();
                jit.step(b, n == 31 ? 23 : 100'000, pc + bytes.size());
                auto delta = jit.counters().instructions() - before;
                for (Va i=0; i<delta; ++i) oracle.step(a,1);
                if (a.rip != b.rip || a.rflags != b.rflags || a.mxcsr != b.mxcsr ||
                    std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) ||
                    std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)) ||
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
