#include "win64/abi/guest.hpp"
#include "win64/loader/pe.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace transmute::win64;

using Float4 = float __attribute__((vector_size(16)));
extern "C" unsigned fp(unsigned, unsigned, unsigned, const Float4*);
extern "C" unsigned entry(unsigned, unsigned);
extern "C" unsigned suite(unsigned, unsigned, unsigned, const unsigned*);

namespace {

using Clock = std::chrono::steady_clock;
constexpr unsigned seed = 0x12345678;
constexpr Va data_address = 0x200000;
struct Kernel {
    std::string_view name;
    unsigned rounds, checksum;
};
// Independent scalar arithmetic in reference.py. These values also guard
// the standalone benchmark when run without the Python regression.
constexpr Kernel kernels[]{
    {"register",262144,0xbe5145d0}, {"indexed",131072,0x6af6af9f},
    {"calls",131072,0xc05dca6d}, {"vector",131072,0x041b9dfe},
    {"add_reg",131071,0x019df033}, {"fma_reg",131071,0x745e5bd5},
    {"add_mem",131071,0xead1333b}, {"fma_mem",131071,0x4566c28e},
    {"int_mem",131071,0x07c9075a},
};

template<class F> double sample(F&& run, unsigned expected) {
    auto begin = Clock::now();
    const auto value = run();
    auto end = Clock::now();
    if (value != expected) {
        std::fprintf(stderr,"checksum %08x, expected %08x\n",static_cast<unsigned>(value),expected);
        throw std::runtime_error("kernel checksum mismatch");
    }
    return std::chrono::duration<double, std::micro>(end - begin).count();
}

double median(std::vector<double> values) {
    std::sort(values.begin(),values.end());
    return values[values.size()/2];
}

} // namespace

int main(int argc, char** argv) try {
    if ((argc != 3 && argc != 4) || (std::string_view(argv[2]) != "interp" && std::string_view(argv[2]) != "jit"))
        throw std::runtime_error("usage: win64_bench file.exe jit|interp [register|indexed|calls|vector|add_reg|fma_reg|add_mem|fma_mem|int_mem]");
    const std::string_view name = argc == 4 ? argv[3] : "register";
    unsigned kind = 0;
    while (kind != std::size(kernels) && name != kernels[kind].name) ++kind;
    if (kind == std::size(kernels)) throw std::runtime_error("unknown benchmark");
    const auto rounds = kernels[kind].rounds;
    const auto expected = kernels[kind].checksum;
    const auto mode = std::string_view(argv[2]) == "jit" ? Mode::Jit : Mode::Interpreter;
    Memory memory;
    const auto pe = PeImage::load(argv[1]);
    pe.map(memory, pe.preferred_base());
    memory.map(0x100000, 65536, Read | Write);
    GuestThread thread(memory, mode, 100000000);
    alignas(4096) std::array<unsigned,1024> data;
    for (unsigned i = 0; i < data.size(); ++i)
        data[i] = (i+1) * 0x9e3779b1u ^ i * 0x6a09e667u;
    alignas(4096) std::array<Float4,256> vectors;
    static_assert(sizeof(vectors) == sizeof(data));
    const bool fp_kernel = kind >= 4;
    const auto operation = fp_kernel ? kind-4 : kind;
    memory.map(data_address,sizeof(data),Read | Write);
    if (fp_kernel) {
        for (unsigned i=0; i<data.size(); ++i)
            vectors[i/4][i%4] = int((i*17+5)%23)-11;
        memory.write(data_address,vectors);
    } else memory.write(data_address,data);
    memory.protect(data_address,sizeof(data),Read);
    const std::array<Va,4> args{seed, rounds, operation, data_address};
    const auto native = [&] {
        if (fp_kernel) return fp(seed,rounds,operation,vectors.data());
        return kind ? suite(seed, rounds, kind, data.data()) : entry(seed, rounds);
    };
    const auto guest = [&] {
        thread.cpu = {};
        thread.cpu.gpr[Rsp] = 0x110000;
        return thread.call(pe.preferred_base() + pe.entry_rva(), args, false);
    };
    const auto cold_native = sample(native,expected);
    const auto cold_guest = sample(guest,expected);
    const auto cold = thread.engine.counters();
    std::vector<double> times_native, times_guest, ratios;
    for (unsigned i = 0; i < 9; ++i) {
        double a,b;
        if (i % 2) {
            b = sample(guest,expected);
            a = sample(native,expected);
        } else {
            a = sample(native,expected);
            b = sample(guest,expected);
        }
        times_native.push_back(a);
        times_guest.push_back(b);
        ratios.push_back(100 * a / b);
        std::printf("pair=%u order=%s arm_us=%.3f guest_us=%.3f native_pct=%.5f\n",
                    i+1, i%2 ? "BA" : "AB", a,b,ratios.back());
    }
    const auto& c = thread.engine.counters();
    if (mode == Mode::Jit && (!c.jit_instructions || c.fallback || c.interpreted || !c.cache_hits))
        throw std::runtime_error("JIT did not fully translate the benchmark");
    if (mode == Mode::Interpreter && (c.jit_instructions || !c.interpreted))
        throw std::runtime_error("invalid interpreter counts");
    rusage usage{};
    if (getrusage(RUSAGE_SELF,&usage)) throw std::runtime_error("getrusage");
    auto [low,high] = std::minmax_element(ratios.begin(), ratios.end());
    std::printf("engine=%s kernel=%s rounds=%u checksum=%08x samples=%zu cold_arm_us=%.3f cold_guest_us=%.3f "
                "arm_us=%.3f guest_us=%.3f native_pct=%.5f range=[%.5f,%.5f] "
                "peak_rss_bytes=%ld cold_translations=%llu warm_translations=%llu code_bytes=%llu "
                "indexed_blocks=%llu indexed_misses=%llu fp_loops=%llu fp_misses=%llu call_regions=%llu call_misses=%llu jit_blocks=%llu jit_instructions=%llu interpreted=%llu fallback=%llu\n",
                argv[2], name.data(), rounds, expected, ratios.size(), cold_native,cold_guest,median(times_native),
                median(times_guest),median(ratios),*low,*high,usage.ru_maxrss,cold.translations,
                c.translations-cold.translations,c.code_bytes,c.indexed_blocks,c.indexed_misses,
                c.fp_loops,c.fp_misses,c.call_regions,c.call_misses,c.jit_blocks,c.jit_instructions,c.interpreted,c.fallback);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "benchmark: %s\n", e.what());
    return 1;
}
