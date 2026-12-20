#include "win64/runtime/vm.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace transmute::win64;

namespace {

using Word = std::uint32_t;
using Byte = std::uint8_t;
constexpr Va output = 0x10000000;
constexpr Va current = ~Va{};
constexpr Word reserve = 0x2000, commit = 0x1000, decommit = 0x4000, release = 0x8000;
constexpr Word readonly = 2, rw = 4, rx = 0x20, rwx = 0x40;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Harness {
    Memory memory;
    VirtualMemory vm{memory};
    Word error{};
    Harness() { memory.map(output, 0x10000, Read | Write); }
    Va operator()(std::string_view name, std::initializer_list<Va> args) {
        Call call(memory, std::span(args.begin(), args.size()));
        check(VirtualMemory::supports(name), "API missing from GetProcAddress");
        auto result = vm.dispatch(name, call);
        check(result.has_value(), "advertised VM API missing");
        error = call.error();
        return *result;
    }
    void query(Va address, Va allocation, Va size, Word state, Word protection, Word type = 0x20000) {
        check((*this)("VirtualQuery", {address, output, 48}) == 48, "VirtualQuery length");
        // Public AMD64 MEMORY_BASIC_INFORMATION offsets.
        check(memory.read<Va>(output) == (address & ~Va{4095}) &&
              memory.read<Va>(output + 8) == allocation && memory.read<Va>(output + 24) == size &&
              memory.read<Word>(output + 32) == state && memory.read<Word>(output + 36) == protection &&
              memory.read<Word>(output + 40) == type, "MEMORY_BASIC_INFORMATION fields");
    }
};

void reservations() {
    Harness h;
    auto& m = h.memory;
    constexpr Va requested = 0x1234500123;
    constexpr Va base = 0x1234500000;
    check(h("VirtualAlloc", {requested, 0x3000, reserve, rw}) == base, "reserve rounding");
    h.query(base + 77, base, 0x4000, reserve, 0);
    check(m.rights(base) == None && h.memory.read<Word>(output + 16) == rw, "reservation protection");
    check(!h("VirtualAlloc", {base, 1, reserve | commit, rw}) && h.error == 487, "overlap");
    check(h("VirtualAlloc", {base + 4095, 2, commit, rw}) == base, "cross-page commit");
    h.query(base, base, 0x2000, commit, rw);
    h.query(base + 0x2000, base, 0x2000, reserve, 0);

    m.write(base + 4095, Word{0x55667788});
    check(h("VirtualAlloc", {base, 4096, commit, rw}) == base &&
          m.read<Word>(base + 4095) == 0x55667788, "repeated commit erased data");
    check(!h("VirtualProtect", {base + 0x1fff, 2, rx, output}) &&
          m.rights(base + 4096) == (Read | Write), "partial protection on reserved page");
    check(!h("VirtualProtect", {base, 1, rx, 0}) && m.rights(base) == (Read | Write),
          "changed protection with null output");
    check(h("VirtualProtect", {base + 4095, 2, rx, output}) && m.read<Word>(output) == rw,
          "unaligned protection");
    h.query(base + 31, base, 8192, commit, rx);
    check(h("VirtualProtect", {base, 1, 0x104, output}) && m.read<Word>(output) == rx, "guard rights");
    h.query(base, base, 4096, commit, 0x104);
    try {
        m.write(base, Word{1});
        throw std::runtime_error("guard write did not fault");
    } catch (const MemoryFault& fault) {
        check(fault.guard && fault.address == base && fault.access == Write, "guard fault metadata");
    }
    h.query(base, base, 4096, commit, rw);
    check(h("VirtualFree", {base + 4096, 4096, decommit}) &&
          h("VirtualFree", {base + 4096, 4096, decommit}), "repeat decommit");
    h.query(base + 4096, base, 0x3000, reserve, 0);
    check(h("VirtualAlloc", {base + 4096, 4096, commit, rw}) == base + 4096 &&
          m.read<Word>(base + 4095) == 0x88, "recommit must zero only the discarded page");
    check(h("VirtualProtect", {base, 8192, 1, output}), "PAGE_NOACCESS");
    h.query(base, base, 8192, commit, 1);
    check(h("VirtualFree", {base, 0, decommit}), "full decommit");
    h.query(base, base, 0x4000, reserve, 0);
    check(!h("VirtualFree", {base + 4096, 0, release}) && !h("VirtualFree", {base, 1, release}),
          "partial release");
    check(h("VirtualFree", {base, 0, release}) && !m.mapped(base), "release");
    check(!h("VirtualAlloc", {base, 4096, commit, rw}) && h.error == 487, "commit without reserve");
    check(!h("VirtualAlloc", {0, 0, reserve, rw}) &&
          !h("VirtualAlloc", {0, ~Va{}, reserve, rw}) &&
          !h("VirtualAlloc", {0, 1, commit | reserve, 3}), "invalid allocation arguments");
    check(!h("VirtualQuery", {base, output, 47}) &&
          !h("VirtualQuery", {~Va{}, output, 48}), "invalid query");
    check(!h("VirtualAllocEx", {44, 0, 1, reserve, rw}) && h.error == 6, "foreign process");
    const auto automatic = h("VirtualAllocEx", {current, 0, 1, commit, rw});
    check(automatic && !(automatic & 0xffff), "automatic commit");
    check(h("VirtualFreeEx", {current, automatic, 0, release}), "free ex");
}

void discard_and_reset() {
    Harness h;
    auto& m = h.memory;
    constexpr Word reset = 0x80000;
    const auto base = h("VirtualAlloc", {0, 0x10000, reserve | commit, rw});
    check(base != 0, "discard reservation");
    std::array<Va,16> generations;
    for (unsigned i = 0; i < 16; ++i) {
        const auto address = base + page_size * i;
        m.write(address, i + 1);
        m.write(address + page_size - 4, i + 1);
        generations[i] = m.generation(address);
    }
    const auto first = base + page_size;
    check(h("DiscardVirtualMemory", {first + 1, page_size}) == 87 &&
          h("DiscardVirtualMemory", {first, page_size - 1}) == 87 &&
          h("DiscardVirtualMemory", {first, 0}) == 87, "discard range alignment");
    check(h("DiscardVirtualMemory", {output, page_size}) == 487 &&
          h("DiscardVirtualMemory", {base + 0xf000, 8192}) == 487 &&
          h("DiscardVirtualMemory", {h.vm.allocate(8) & ~(page_size - 1), page_size}) == 487, "discard ownership");
    check(h("VirtualProtect", {first + 4096, 4096, rw | 0x100, output}) &&
          h("DiscardVirtualMemory", {first, 8192}) == 998 &&
          m.rights(first + 4096) == (Read | Write | Guard) &&
          m.generation(first) == generations[1] && m.read<Word>(first) == 2, "atomic guard failure");
    check(h("VirtualProtect", {first + 4096, 4096, rw, output}) &&
          h("DiscardVirtualMemory", {first, 14 * page_size}) == 0, "partial host-page discard");
    h.query(base, base, 0x10000, commit, rw);
    for (unsigned i = 0; i < 16; ++i) {
        const auto address = base + page_size * i;
        const bool discarded = i != 0 && i != 15;
        const auto expected = discarded ? 0u : i + 1;
        // The implementation eagerly replaces data with zeros. Applications
        // must never rely on this stronger-than-Windows implementation choice.
        check(m.read<Word>(address) == expected &&
              m.read<Word>(address+page_size-4) == expected &&
              (m.generation(address) != generations[i]) == discarded &&
              m.code_page(address).origin == MappingOrigin::GuestAllocation, "discard range or provenance");
    }
    check(h("VirtualProtect", {first, 8192, rx | 0x40000000u, output}), "reset RX pages");
    const auto tag = m.generation(first), tag2 = m.generation(first + 4096);
    check(!h("VirtualAlloc", {first, 8192, reset | commit, rw}) && h.error == 87 &&
          !h("VirtualAlloc", {first, 8192, reset, 3}) && h.error == 87 &&
          !h("VirtualAlloc", {output, 4096, reset, rw}) && h.error == 487 &&
          h("DiscardVirtualMemory", {first, 8192}) == 998 &&
          m.generation(first) == tag, "reset invalid parameters and permissions");
    check(h("VirtualAllocEx", {current, first+4095, 2, reset, 1}) == first &&
          m.generation(first) != tag && m.generation(first+4096) != tag2 &&
          m.rights(first) == (Read | Execute), "MEM_RESET cross-page invalidation and rights");
    check(h("VirtualFree", {first, page_size, decommit}) &&
          h("DiscardVirtualMemory", {base, 8192}) == 487 && m.read<Word>(base) == 1 &&
          !h("VirtualAlloc", {first, page_size, reset, rw}) && h.error == 487, "reset decommitted range");
    check(h("VirtualFree", {base, 0, release}), "free discarded reservation");
}

void decommit_protection() {
    Harness h;
    auto& m = h.memory;
    constexpr Va size = 8 * 1024 * 1024;
    const auto base = h("VirtualAlloc", {0, size + 2 * page_size, reserve | commit, rw});
    const auto first = base + page_size, last = first + size;
    check(base != 0, "decommit reservation");
    m.write(first - 4, 17u);
    m.write(last, 19u);
    m.write(first, 0x90909090u);
    m.write(last - 4, 0x90909090u);
    check(h("VirtualProtect", {first, size, rx, output}), "decommit RX setup");
    const auto before = m.generation(base), after = m.generation(last);
    std::atomic<bool> write_seen{}, bad_code{}, ready{};
    std::jthread observer([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            if (m.rights(first) & Write) write_seen = true;
            try {
                Word code;
                m.fetch(first, &code, sizeof code);
                if (code && code != 0x90909090u) bad_code = true;
            } catch (const MemoryFault& fault) {
                if (fault.address != first || fault.access != Execute) bad_code = true;
            }
            ready = true;
        }
    });
    while (!ready) std::this_thread::yield();
    for (unsigned i = 0; i < 8; ++i) {
        const auto tag = m.generation(first);
        check(h("VirtualFree", {first, size, decommit}) && m.rights(first) == None &&
              m.generation(first) != tag, "decommit not visible to guest code");
        check(h("VirtualAlloc", {first, size, commit, rx}) == first &&
              m.rights(first) == (Read | Execute) && !m.read<Word>(first) && !m.read<Word>(last - 4),
              "RX recommit must be demand-zero");
    }
    observer.request_stop();
    observer.join();
    check(!write_seen && !bad_code, "decommit exposed transient RW or mixed code");
    check(m.generation(base) == before && m.generation(last) == after &&
          m.read<Word>(first - 4) == 17 && m.read<Word>(last) == 19, "decommit changed neighbors");
    check(h("VirtualFree", {base, 0, release}), "free decommit range");
}

void target_policy() {
    Harness h;
    constexpr Word modifier = 0x40000000;
    const auto base = h("VirtualAlloc", {0,0x4000,reserve | commit,rx | modifier});
    check(base && !h.vm.valid_call_target(base) && !h.vm.valid_call_target(base+0x3fff),
          "PAGE_TARGETS_INVALID on initial commit");
    const auto page = base + 4096;
    check(h("VirtualProtect", {page,1,rx,output}) && h.vm.valid_call_target(page+16) &&
          !h.vm.valid_call_target(page-1) && !h.vm.valid_call_target(page+4096),
          "ordinary publish changed adjacent target maps");
    check(h("VirtualProtect", {page,4096,rw,output}) && !h.vm.valid_call_target(page),
          "nonexecutables cannot be call targets");
    h.memory.write<Word>(page,0xaabbccddu);
    check(h("VirtualAlloc", {page,1,commit,rx | modifier}) == page &&
          h.memory.read<Word>(page) == 0xaabbccddu && h.memory.rights(page) == (Read | Execute) &&
          !h.vm.valid_call_target(page), "RX recommit must preserve code and reset targets");
    check(h("VirtualProtect", {page,1,rw,output}) &&
          h("VirtualProtect", {page,1,rx | modifier,output}) && !h.vm.valid_call_target(page),
          "PAGE_TARGETS_NO_UPDATE lost earlier target state");
    check(!h("VirtualProtect", {page,1,rw | modifier,output}) && h.error == 87 &&
          !h("VirtualAlloc", {page,1,commit,readonly | modifier}) && h.error == 87 &&
          h.memory.rights(page) == (Read | Execute) && !h.vm.valid_call_target(page),
          "invalid modifier had side effects");
    check(h("VirtualFree", {page,1,decommit}) && h("VirtualAlloc", {page,1,commit,rx}) == page &&
          h.vm.valid_call_target(page) && !h.memory.read<Word>(page), "decommit retained target state");
    check(h("VirtualFree", {base,0,release}) && !h.vm.valid_call_target(page),
          "release retained target state");
}

void external_mappings() {
    Harness h;
    constexpr Va image = 0x140000000;
    h.memory.map(image, 0x5000, Read);
    h.memory.protect(image + 4096, 8192, Read | Execute);
    h.vm.register_image(image, 0x5000);
    h.query(image + 4097, image, 8192, commit, rx, 0x1000000);
    check(h("VirtualProtect", {image + 4096, 4096, readonly, output}), "protect image text");
    h.query(image + 4097, image, 4096, commit, readonly, 0x1000000);
    h.query(output + 8192, output, 0xe000, commit, rw);
    check(!h("VirtualFree", {image, 0, release}), "direct release of PE mapping");
    h.vm.unregister_image(image);
    h.memory.unmap(image, 0x5000);
    h.memory.map(image + 0x8000, 4096, Read);
    h.query(image + 0x5010, 0, 0x3000, 0x10000, 0, 0);
    h.memory.map(image + 0x9000, 4096, Read);
    check(!h("VirtualProtect", {image + 0x8fff, 2, rw, output}), "spanning adjacent allocations");
}

void smc() {
    Harness h;
    GuestThread t(h.memory, Mode::Jit, 5000);
    t.cpu.gpr[Rsp] = output + 0x10000;
    const auto address = h("VirtualAlloc", {0, 0x4000, reserve | commit, rw});
    check(address && !(address & 0xffff), "JIT allocation");
    auto patch = [&](Word value) {
        const std::array<Byte, 6> code{0xb8, static_cast<Byte>(value), static_cast<Byte>(value >> 8), 0, 0, 0xc3};
        h.memory.write(address, code);
    };
    patch(11);
    check(h("VirtualProtect", {address, 4096, rx, output}), "publish code");
    check(t.call(address, {}) == 11 && t.call(address, {}) == 11, "first code");
    check(h("VirtualProtect", {address, 4096, rw, output}), "unpublish code");
    patch(22);
    check(h("VirtualProtect", {address, 4096, rx, output}), "republish code");
    const auto before = h.memory.generation(address);
    check(h("FlushInstructionCache", {current, address, 6}) && h.memory.generation(address) != before,
          "flush generation");
    check(t.call(address, {}) == 22 && h.memory.rights(address + 4096) == (Read | Write), "patched code");
    check(h("VirtualFree", {address, 0, release}) &&
          h("VirtualAlloc", {address, 0x4000, reserve | commit, rwx}) == address, "fixed reallocation");
    patch(4321);
    check(t.call(address, {}) == 4321, "stale code across unmap");
    patch(1234);
    check(t.call(address, {}) == 1234, "stale code after RWX write");
    const auto& c = t.engine.counters();
    check(c.jit_blocks >= 5 && c.cache_hits && c.invalidations >= 3 && !c.interpreted && !c.fallback,
          "SMC did not execute entirely in translated blocks");
    std::cout << "SMC blocks=" << c.jit_blocks << " invalidations=" << c.invalidations
              << " fallback=" << c.fallback << '\n';
}

void heaps() {
    Harness h;
    const auto process = h("GetProcessHeap", {});
    check(process == VirtualMemory::process_heap, "default process heap");
    const auto heap = h("HeapCreate", {0, 0, 0});
    check(heap && heap != process, "private heap");
    const auto p = h("HeapAlloc", {heap, 8, 24});
    check(p && !(p & 15) && !h.memory.read<Va>(p), "zeroed and aligned");
    h.memory.write(p + 16, Va{0xabcd});
    check(h("HeapSize", {heap, 0, p}) == 24 && h("HeapSize", {process, 0, p}) == ~Va{}, "heap ownership");
    check(!h("HeapReAlloc", {heap, 16, p, 0x20000}) && h.memory.read<Va>(p + 16) == 0xabcd,
          "in-place-only realloc");
    const auto q = h("HeapReAlloc", {heap, 8, p, 0x20000});
    check(q && h.memory.read<Va>(q + 16) == 0xabcd && !h.memory.read<Va>(q + 24) &&
          !h.memory.read<Va>(q + 0x1fff8), "resizing zeroed heap");
    check(h("HeapValidate", {heap, 0, q}) && !h("HeapFree", {process, 0, q}) &&
          h("HeapFree", {heap, 0, q}) && !h("HeapFree", {heap, 0, q}), "heap ownership and double free");
    check(h("HeapDestroy", {heap}) && !h("HeapDestroy", {process}), "destroy");
    const auto crt = h("malloc", {1000});
    h.memory.write(crt, Word{42});
    check(h("_msize", {crt}) == 1000 && !h("realloc", {crt, ~Va{}}) &&
          h.memory.read<Word>(crt) == 42, "failed realloc must preserve original");
    check(!h("realloc", {crt, 0}) && !h("calloc", {Va{1} << 63, 2}), "zero-size or overflow");
    for (Va alignment = 8; alignment <= 65536; alignment *= 2) {
        const auto block = h("_aligned_malloc", {alignment + 3, alignment});
        check(block && !(block % alignment), "aligned allocation");
        h.memory.write(block, Word{123});
        const auto larger = h("_aligned_realloc", {block, alignment * 2, alignment});
        check(larger && !(larger % alignment) && h.memory.read<Word>(larger) == 123, "aligned realloc");
        h("_aligned_free", {larger});
    }
    const auto local = h("LocalAlloc", {0x40, 16});
    check(local && !h.memory.read<Va>(local) && !h("LocalFree", {local}), "local allocation");
}

// Same deterministic choices and byte checksum as tests/fx/corpus/src/heap_stress.c.
// The expected result comes from the existing Windows corpus, independently of
// both guest engines. Bulk guest transfers keep this native regression short.
void corpus_heap() {
    Harness h;
    Va seed = 0x9e3779b97f4a7c15;
    auto random = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return static_cast<Word>(seed >> 16);
    };
    auto size = [&] {
        const auto r = random();
        const auto n = r >> 8;
        switch (r & 15) {
        case 0: return 0u;
        case 1: return n % 8 + 1;
        case 2: case 3: case 4: case 5: return n % 128;
        case 6: case 7: case 8: return n % 1024;
        case 9: case 10: return n % 16384;
        case 11: return (r & 0x30) ? n % 2048 : 65536 + n % 200000;
        default: return n % 4096;
        }
    };
    struct Block {
        Va address{};
        Word length{}, pattern{};
    };
    std::array<Block, 2048> slots{};
    std::vector<Byte> bytes;
    Va checksum = 0;
    for (unsigned i = 0; i < 150000; ++i) {
        const auto r = random();
        auto& block = slots[r % slots.size()];
        const auto operation = (r >> 12) % 5;
        if (block.address) {
            bytes.resize(block.length);
            if (block.length) h.memory.read(block.address, bytes.data(), bytes.size());
            for (Word j = 0; j < block.length; ++j)
                check(bytes[j] == static_cast<Byte>(block.pattern + 31 * j), "heap corpus pattern");
            if (operation == 4) {
                for (Word j = 0; j < block.length; j += 61) checksum = checksum * 131 + bytes[j];
            }
            if (operation != 3) {
                check(h.vm.release(block.address), "heap corpus release");
                block.address = 0;
            }
        }
        Word keep = 0;
        if (operation <= 2) {
            const bool zero = operation == 2;
            block.length = size() / (zero ? 4 : 1);
            block.address = h.vm.allocate(block.length, zero);
            block.pattern = zero ? r >> 3 : r;
            check(block.address, "heap corpus allocation");
            if (zero && block.length) {
                bytes.resize(block.length);
                h.memory.read(block.address, bytes.data(), bytes.size());
                for (const auto value : bytes) check(!value, "heap corpus calloc");
            }
        } else if (operation == 3 && block.address) {
            const auto length = size() + 1;
            keep = std::min(length, block.length);
            block.address = h.vm.resize(block.address, length);
            block.length = length;
            check(block.address, "heap corpus resize");
        } else {
            continue;
        }
        bytes.resize(block.length);
        for (Word j = keep; j < block.length; ++j) bytes[j] = static_cast<Byte>(block.pattern + j * 31);
        if (block.length > keep)
            h.memory.write(block.address + keep, bytes.data() + keep, block.length - keep);
    }
    for (const auto& block : slots) {
        if (block.address) check(h.vm.release(block.address), "heap corpus final release");
    }
    check(checksum == 0x3256c1e916cd744d, "heap corpus checksum");
}

void concurrent_heap() {
    Harness h;
    std::atomic<unsigned> failures{};
    std::vector<std::thread> threads;
    for (unsigned worker = 1; worker <= 4; ++worker) {
        threads.emplace_back([&, worker] {
            for (Va i = 0; i < 1000; ++i) {
                const auto n = (i * 131 + worker * 11) % 4096 + 8;
                const auto p = h.vm.allocate(n, true);
                const auto marker = i | (Va{worker} << 48);
                if (!p || (p & 15) || h.memory.read<Va>(p)) { ++failures; continue; }
                h.memory.write(p, marker);
                const auto q = h.vm.resize(p, n + 333, true);
                if (!q || h.vm.allocation_size(q) != n + 333 || h.memory.read<Va>(q) != marker ||
                    h.memory.read<Va>(q + n) || !h.vm.release(q)) ++failures;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    check(!failures, "concurrent heap damage");
}

} // namespace

int main() try {
    const auto start = std::chrono::steady_clock::now();
    reservations();
    discard_and_reset();
    decommit_protection();
    target_policy();
    external_mappings();
    smc();
    heaps();
    concurrent_heap();
    corpus_heap();
    std::cout << "virtual memory and heap tests passed in "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
              << " ms\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "VM tests failed: " << e.what() << '\n';
    return 1;
}
