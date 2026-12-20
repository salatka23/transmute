// Optional sanitizer run from an arm64 checkout, independent of the JIT.
// mkdir -p build-sanitize
// clang++ -std=c++20 -O1 -g -Isrc -fsanitize=address,undefined -fno-sanitize-recover=all \
//   src/win64/x64/*.cpp src/win64/host/darwin/memory.cpp tests/win64/x64/decoder_stress.cpp \
//   -o build-sanitize/decoder_stress && build-sanitize/decoder_stress
#include "win64/x64/x64.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string_view>

using namespace transmute::win64;

int main() {
    constexpr Va seed = 0xbadc0ffee, code = 0x10000, data = 0x20000;
    const auto start = std::chrono::steady_clock::now();
    std::mt19937_64 random(seed);
    Memory memory;
    memory.map(code,page_size,Read | Write | Execute);
    memory.map(data,2 * page_size,Read | Write);
    std::array<std::uint8_t,16> bytes;
    unsigned decoded{}, executed{}, vectors{}, stack_ops{}, memory_faults{}, traps{}, unsupported{};
    for (unsigned n = 0; n < 200000; ++n) {
        Cpu cpu;
        cpu.rip = code;
        for (auto& r : cpu.gpr) r = random() & 1 ? random() : data + 64 + (random() & 4095);
        cpu.rflags |= random() & 0xcd5;
        for (auto& v : cpu.xmm) for (auto& b : v) b = random();
        for (auto& v : cpu.ymm_hi) for (auto& b : v) b = random();
        for (auto& b : bytes) b = random();
        // Keep some unmodified inputs and bias the rest toward real
        // multibyte instructions, including memory operands and VEX forms.
        switch (n % 9) {
        case 0: bytes[0] = 0x66; bytes[1] = 0x0f; break;
        case 1: bytes[0] = 0xc4; bytes[1] = 0xe2; bytes[2] = 0x6d; break;
        case 2: bytes[0] = 0xf2; bytes[1] = 0x0f; break;
        case 3: bytes[0] = 0xc5; break;
        case 4: bytes[0] = 0x0f; break;
        case 5: bytes[0] = 0x48; break;
        case 6: bytes[0] = 0xd8 | (bytes[0] & 7); break;
        case 7:
            bytes[0] = 0xc4;
            bytes[1] = (bytes[1] & 0xe0) | 2;
            bytes[2] &= 0xfb;
            bytes[3] = 0xf2 + bytes[3] % 6; // BMI controls, including oversize shifts
            break;
        }
        memory.write(code,bytes);
        try {
            try {
                const auto d = decode(memory,code);
                ++decoded;
                if (d.next > code + 15 || d.next <= code) throw std::logic_error("invalid decoded length");
                if (d.op == Op::Simd) ++vectors;
                if (d.op == Op::X87) {
                    ++stack_ops;
                    cpu.x87.control = (random() & 0x1f3f) | 0x40;
                    cpu.x87.tags = random();
                    cpu.x87.status = random() & 0x7f00;
                    for (auto& r : cpu.x87.regs) r = {random(),static_cast<std::uint16_t>(random())};
                }
                interpret(cpu,memory,d);
                ++executed;
                continue;
            } catch (const MemoryFault&) {
                ++memory_faults;
            } catch (const CpuFault&) {
                ++traps;
            } catch (const std::runtime_error& e) {
                if (!std::string_view(e.what()).starts_with("x64 ")) throw;
                ++unsupported;
            }
            if (cpu.rip != code) throw std::logic_error("instruction fault advanced RIP");
        } catch (const std::exception& e) {
            std::fprintf(stderr,"seed=%#llx case=%u %s bytes",seed,n,e.what());
            for (auto b : bytes) std::fprintf(stderr," %02x",b);
            std::fprintf(stderr,"\n");
            return 1;
        }
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    std::printf("seed=%#llx decoded=%u SIMD=%u x87=%u executed=%u memory_faults=%u traps=%u unsupported=%u seconds=%.3f\n",
                seed,decoded,vectors,stack_ops,executed,memory_faults,traps,unsupported,seconds);
    return decoded && executed && vectors && stack_ops && memory_faults && traps && unsupported ? 0 : 1;
}
