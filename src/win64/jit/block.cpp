#include "win64/jit/integer.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/neon.hpp"
#include "win64/jit/loop.hpp"
#include "win64/x64/x87.hpp"
#include "win64/x64/simd.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace transmute::win64::jit {
namespace {

template<std::size_t Index>
void x87_entry(Frame* frame, Cpu* cpu, Va at, unsigned controls) noexcept {
    try {
        x87::primitives[Index](*cpu,frame->ordinary(),at,controls);
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
    }
}

template<std::size_t... I>
constexpr auto make_x87_entries(std::index_sequence<I...>) {
    return std::array<X87Entry,x87::count>{x87_entry<I>...};
}

bool trap(Op op) {
    return op == Op::Int3 || op == Op::Ud2 || op == Op::Privileged || op == Op::FastFail;
}

bool branch(Op op) {
    return op == Op::Jmp || op == Op::Jcc || op == Op::Call || op == Op::Ret ||
           op == Op::Jcxz || op == Op::Loop || trap(op) ||
           op == Op::Movs || op == Op::Lods || op == Op::Stos || op == Op::Cmps || op == Op::Scas;
}

bool may_fault(const Decoded& d) {
    if (d.op == Op::Jmp || d.op == Op::Jcc || d.op == Op::Loop || d.op == Op::Jcxz)
        return d.dst.kind != Kind::Imm || !canonical_address(d.dst.imm);
    return d.dst.kind == Kind::Mem || (d.src.kind == Kind::Mem && d.op != Op::Lea)
        || d.op == Op::X87 || d.mmx() || (d.op == Op::Simd && neon_fp(d))
        || d.op == Op::Div || d.op == Op::Idiv
        || d.op == Op::Call || d.op == Op::Ret || d.op == Op::Push || d.op == Op::Pop
        || d.op == Op::Enter || d.op == Op::Leave || d.op == Op::Pushf || d.op == Op::Popf
        || trap(d.op);
}

bool defines_status(Op op) {
    switch (op) {
    case Op::Add: case Op::Sub: case Op::Cmp: case Op::Neg:
    case Op::Test: case Op::And: case Op::Xor: case Op::Or: return true;
    default: return false;
    }
}

bool inline_status_op(Op op) {
    return defines_status(op) || op == Op::Inc || op == Op::Dec;
}

enum class Nzcv : std::uint8_t { None, Sub, Add, Logic, IncDec };

Nzcv nzcv_for(Op op) {
    switch (op) {
    case Op::Sub: case Op::Cmp: case Op::Neg: return Nzcv::Sub;
    case Op::Add: return Nzcv::Add;
    case Op::Test: case Op::And: case Op::Or: case Op::Xor: return Nzcv::Logic;
    case Op::Inc: case Op::Dec: return Nzcv::IncDec;
    default: return Nzcv::None;
    }
}

// Map an x64 condition code (0..15) directly onto an A64 condition code when
// NZCV still reflects the preceding producer. Returns -1 if cpu.rflags is needed.
int map_nzcv_cc(Nzcv kind, unsigned cc) {
    if (kind == Nzcv::None || cc == 10 || cc == 11) return -1; // P / NP not in NZCV
    if (kind == Nzcv::Sub) {
        // SUBS: N=SF, Z=ZF, V=OF, C=!CF (borrow is C==0).
        static constexpr std::array<int, 16> kSub{
            6, 7, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12
        };
        return kSub[cc];
    }
    if (kind == Nzcv::Add) {
        // ADDS: N=SF, Z=ZF, V=OF, C=CF. BE (CF||ZF) and A (!CF&&!ZF) have no single A64 cc.
        static constexpr std::array<int, 16> kAdd{
            6, 7, 2, 3, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12
        };
        return kAdd[cc];
    }
    if (kind == Nzcv::Logic) {
        // ANDS/CMN(0,val): N=SF, Z=ZF, C=0 (CF=0), V=0 (OF=0).
        static constexpr std::array<int, 16> kLogic{
            6, 7, 2, 3, 0, 1, 0, 1, 4, 5, -1, -1, 4, 5, 13, 12
        };
        return kLogic[cc];
    }
    // IncDec: preserves CF; only non-CF, non-PF conditions map directly.
    static constexpr std::array<int, 16> kIncDec{
        6, 7, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12
    };
    return kIncDec[cc];
}

// Stop at any observable flags use or potential fault. Partial flag writes
// (INC/DEC, shifts, IMUL) cannot by themselves kill the preceding status.
bool need_flags(std::span<const Decoded> tail) {
    for (const auto& d : tail) {
        if (may_fault(d)) break;
        if (defines_status(d.op)) return false;
        switch (d.op) {
        case Op::Adcx: case Op::Adox:
        case Op::Adc: case Op::Sbb: case Op::Rcl: case Op::Rcr:
        case Op::Cmc: case Op::Lahf: case Op::Loop:
        case Op::Setcc: case Op::Cmov: case Op::Jcc: return true;
        default: break;
        }
    }
    return true;
}

bool preserves_nzcv_and_no_call(const Decoded& d) {
    if (may_fault(d) || d.lock) return false;
    switch (d.op) {
    case Op::Nop: case Op::Mov: case Op::Movzx: case Op::Movsx:
    case Op::Cbw: case Op::Cwd: case Op::Lea: case Op::Not:
    case Op::Bswap: case Op::Jmp:
        return true;
    default: return false;
    }
}

bool reads_no_flags_pure(const Decoded& d) {
    if (d.op == Op::Simd) return !simd_touches_flags(d);
    switch (d.op) {
    case Op::Nop: case Op::Mov: case Op::Movzx: case Op::Movsx:
    case Op::Cbw: case Op::Cwd: case Op::Xlat: case Op::Lea:
    case Op::Not: case Op::Movbe: case Op::Bswap: case Op::Crc32:
    case Op::Rorx: case Op::Shlx: case Op::Shrx: case Op::Sarx:
    case Op::Mulx: case Op::Pdep: case Op::Pext:
    case Op::Push: case Op::Pop: case Op::Enter: case Op::Leave:
    case Op::Call: case Op::Ret: case Op::Jmp: case Op::Jcxz:
    case Op::Xchg: case Op::Fence: case Op::Clflush:
    case Op::Rdtsc: case Op::Rdtscp: case Op::Rdpid: case Op::Cpuid:
        return true;
    default: return false;
    }
}

bool dead_partial_writer(Op op) {
    switch (op) {
    case Op::Inc: case Op::Dec: case Op::Shl: case Op::Shr: case Op::Sar:
    case Op::Rol: case Op::Ror: case Op::Imul:
        return true;
    default: return false;
    }
}

// Conservative check: returns true if the block may observe incoming RFLAGS
// status bits before overwriting all six status bits.
bool block_needs_rflags(std::span<const Decoded> block) {
    for (std::size_t i = 0; i < block.size(); ++i) {
        const auto& d = block[i];
        if (reads_no_flags_pure(d)) continue;
        if (defines_status(d.op)) return false;
        if (dead_partial_writer(d.op) && !d.lock && d.dst.kind != Kind::None &&
            !need_flags(block.subspan(i + 1)))
            continue;
        return true;
    }
    return false;
}

enum class FlagsMode : std::uint8_t { Dead, NzcvOnly, Defer, Materialize };

bool can_call_helper(const Decoded& d, FlagsMode fmode) {
    if (may_fault(d) || d.lock) return true;
    if (d.op == Op::Simd || d.op == Op::X87 || d.op == Op::Rdtsc || d.op == Op::Rdtscp ||
        d.op == Op::Clflush || d.op == Op::CmpxchgPair || d.op == Op::Movs ||
        d.op == Op::Lods || d.op == Op::Stos || d.op == Op::Cmps || d.op == Op::Scas)
        return true;
    if (fmode == FlagsMode::Materialize && !inline_status_op(d.op)) {
        switch (d.op) {
        case Op::Adc: case Op::Sbb: case Op::Imul:
        case Op::Shl: case Op::Shr: case Op::Sar:
        case Op::Rol: case Op::Ror: case Op::Shld: case Op::Shrd:
            return true;
        default: break;
        }
    }
    return false;
}

// Guest register indices never identify host registers.
// Chain ABI:
//   x19 = Cpu*, x20 = Frame*, x21..24 = lhs/rhs/result/aux,
//   x25 = saved x30 (non-leaf) or extra GPR cache slot (leaf),
//   x26..27 = callee-saved GPR cache slots (survive load/store BLRs),
//   x28 = ChainState* (deferred status flags),
//   x4..7 = transient caller-saved GPR cache slots between BLR calls.
// Apple's reserved x18 and the caller's platform TLS remain untouched.
class Emitter : public IntegerCode {
    static constexpr U chain_state = 28;
    static constexpr U saved_lr = 25;

    struct Slot {
        U host{};
        bool callee_saved{};
        int guest{-1};
        bool dirty{};
        std::uint32_t tick{};
    };

    struct SavedDirty {
        int count{};
        std::array<U, 7> host{};
        std::array<U, 7> guest{};
        bool operator==(const SavedDirty& o) const {
            if (count != o.count) return false;
            for (int i = 0; i < count; ++i)
                if (host[i] != o.host[i] || guest[i] != o.guest[i]) return false;
            return true;
        }
    };

    struct FaultSite {
        std::size_t branch_at{};
        Va rip{};
        std::size_t retired{};
        SavedDirty dirty{};
    };

    struct EmittedStub {
        Va rip{};
        std::size_t retired{};
        SavedDirty dirty{};
        std::size_t target{};
        std::size_t epilogue_branch{};
    };

    std::vector<FaultSite> fault_sites;
    std::vector<EmittedStub> emitted_stubs;
    std::vector<FlagsMode> planned_modes;

    // An inline flat access branches to a cold stub that calls the shared
    // checked trampoline, then rejoins at back or exits at a fault site.
    struct SlowSite {
        std::array<std::size_t, 3> b14{};
        unsigned n14{};
        std::array<std::size_t, 2> b19{};
        unsigned n19{};
        std::size_t b19_unaligned{};
        std::size_t back{};
        std::size_t island{};
        unsigned kind{};
        U reg{};
        Va rip{};
        std::size_t retired{};
        SavedDirty dirty{};
    };
    std::vector<SlowSite> slow_sites;

    struct VecSlowSite {
        std::size_t b14{};
        std::size_t b19{};
        std::size_t back{};
        std::size_t island{};
        unsigned access{};
        U bytes{};
        bool is_store{};
        bool pure_move{};
        bool vex_zero_hi{};
        U vreg{};
        Va rip{};
        std::size_t retired{};
        SavedDirty dirty{};
    };
    std::vector<VecSlowSite> vec_slow_sites;
    std::vector<std::size_t> vec_bl_sites;

    // The final branch of a linked block may leave without the dispatcher.
    bool direct_exit{}, site_exit{};
    bool guest_code{};
    std::vector<DirectExit> exits;
    std::size_t direct_miss{};

    bool islands{};
    // LDAPR/STLR keep x86 TSO between guest threads (see Memory::ordered).
    bool ordered_memory{};
    std::uint16_t ymm_hi_zero{};

    template<class Vec>
    static void clear_bounded(Vec& v, std::size_t cap_limit) {
        v.clear();
        if (v.capacity() > cap_limit) Vec{}.swap(v);
    }

    void reset(bool ordered) {
        reset_code();
        clear_bounded(fault_sites, 256);
        clear_bounded(emitted_stubs, 256);
        clear_bounded(planned_modes, 512);
        clear_bounded(slow_sites, 256);
        clear_bounded(vec_slow_sites, 256);
        clear_bounded(vec_bl_sites, 256);
        direct_exit = site_exit = false;
        exits.clear();
        direct_miss = 0;
        islands = false;
        ordered_memory = ordered;
        retired = 0;
        current_rip = 0;
        is_leaf = false;
        needs_rflags = false;
        nzcv = Nzcv::None;
        slots = {};
        slot_count = 0;
        pinned_guest = {-1, -1};
        ref_count = {};
        lru_clock = 0;
        has_deferred_final = false;
        deferred_op = {};
        deferred_bits = 0;
        ymm_hi_zero = 0;
    }
private:

    std::size_t retired{};
    Va current_rip{};
    bool is_leaf{};
    bool needs_rflags{};
    Nzcv nzcv{Nzcv::None};

    std::array<Slot, 7> slots{};
    unsigned slot_count{};
    std::array<int, 2> pinned_guest{-1, -1};
    std::array<unsigned, 16> ref_count{};
    std::uint32_t lru_clock{};

    bool has_deferred_final{};
    Op deferred_op{};
    U deferred_bits{};

    void init_reg_cache(std::span<const Decoded> block) {
        std::array<unsigned, 16> cross_mem{};
        bool saw_mem = false;
        auto touch = [&](unsigned g, bool across_mem) {
            if (g < 16) {
                ++ref_count[g];
                if (across_mem) ++cross_mem[g];
            }
        };
        auto scan_op = [&](const Operand& o, bool across_mem) {
            if (o.kind == Kind::Reg) touch(o.reg, across_mem);
            else if (o.kind == Kind::Mem) {
                if (o.mem.base != no_reg) touch(o.mem.base, across_mem);
                if (o.mem.index != no_reg) touch(o.mem.index, across_mem);
            }
        };
        for (const auto& d : block) {
            const bool mem_op = may_fault(d);
            scan_op(d.dst, saw_mem || mem_op);
            scan_op(d.src, saw_mem || mem_op);
            scan_op(d.aux, saw_mem || mem_op);
            if (d.op == Op::Push || d.op == Op::Pop || d.op == Op::Call || d.op == Op::Ret ||
                d.op == Op::Pushf || d.op == Op::Popf || d.op == Op::Enter || d.op == Op::Leave)
                touch(Rsp, true);
            if (d.op == Op::Leave || d.op == Op::Enter) touch(Rbp, true);
            if (mem_op) saw_mem = true;
        }
        // Pick the two hottest guest GPRs for callee-saved x26, x27.
        std::array<unsigned, 16> order{};
        for (unsigned i = 0; i < 16; ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) {
            const unsigned sa = ref_count[a] + cross_mem[a] * 2;
            const unsigned sb = ref_count[b] + cross_mem[b] * 2;
            return sa != sb ? sa > sb : a < b;
        });
        for (unsigned k = 0; k < 2; ++k) {
            if (ref_count[order[k]] >= 2) pinned_guest[k] = static_cast<int>(order[k]);
        }
        slots[0] = {26, true, -1, false, 0};
        slots[1] = {27, true, -1, false, 0};
        slot_count = 2;
        if (is_leaf) slots[slot_count++] = {25, true, -1, false, 0};
        for (U r : {4u, 5u, 6u, 7u}) slots[slot_count++] = {r, false, -1, false, 0};
    }

    int find_slot(U g) const {
        for (unsigned i = 0; i < slot_count; ++i)
            if (slots[i].guest == static_cast<int>(g)) return static_cast<int>(i);
        return -1;
    }

    int alloc_slot(U g, bool load_if_missing) {
        if (int i = find_slot(g); i >= 0) {
            slots[i].tick = ++lru_clock;
            return i;
        }
        int chosen = -1;
        for (int k = 0; k < 2; ++k) {
            if (pinned_guest[k] == static_cast<int>(g)) { chosen = k; break; }
        }
        if (chosen < 0) {
            std::uint32_t oldest = UINT32_MAX;
            for (unsigned i = 2; i < slot_count; ++i) {
                if (slots[i].guest < 0) { chosen = static_cast<int>(i); break; }
                if (slots[i].tick < oldest) { oldest = slots[i].tick; chosen = static_cast<int>(i); }
            }
        }
        auto& s = slots[chosen];
        if (s.guest >= 0 && s.dirty) {
            store(s.host, cpu, reg(static_cast<U>(s.guest)));
            s.dirty = false;
        }
        if (load_if_missing) load(s.host, cpu, reg(g));
        s.guest = static_cast<int>(g);
        s.dirty = false;
        s.tick = ++lru_clock;
        return chosen;
    }

    U read_gpr_reg(U g, U fallback) {
        if (int i = find_slot(g); i >= 0) {
            slots[i].tick = ++lru_clock;
            return slots[i].host;
        }
        if (ref_count[g] >= 2) {
            int i = alloc_slot(g, true);
            return slots[i].host;
        }
        load(fallback, cpu, reg(g));
        return fallback;
    }

    void read_gpr(U g, U dest) {
        const U r = read_gpr_reg(g, dest);
        if (r != dest) mov(dest, r);
    }

    void write_gpr(U g, U width, bool high, U val) {
        int i = find_slot(g);
        if (i < 0 && ref_count[g] >= 2) i = alloc_slot(g, width < 32);
        if (i >= 0) {
            auto& s = slots[i];
            s.tick = ++lru_clock;
            if (width == 64) mov(s.host, val);
            else if (width == 32) mov(s.host, val, false);
            else insert(s.host, val, width, high ? 8 : 0);
            s.dirty = true;
            return;
        }
        if (width < 32) {
            load(9, cpu, reg(g));
            insert(9, val, width, high ? 8 : 0);
            store(9, cpu, reg(g));
        } else {
            if (width == 32) mov(9, val, false);
            store(width == 32 ? 9 : val, cpu, reg(g));
        }
    }

    void before_mem_call() {
        for (unsigned i = 2; i < slot_count; ++i) {
            if (slots[i].guest >= 0) {
                if (slots[i].dirty) store(slots[i].host, cpu, reg(static_cast<U>(slots[i].guest)));
                slots[i].guest = -1;
                slots[i].dirty = false;
            }
        }
        nzcv = Nzcv::None;
    }

    void flush_gpr(U g, bool invalidate) {
        if (int i = find_slot(g); i >= 0) {
            if (slots[i].dirty) {
                store(slots[i].host, cpu, reg(g));
                slots[i].dirty = false;
            }
            if (invalidate) slots[i].guest = -1;
        }
    }

    void invalidate_gpr(U g) {
        if (int i = find_slot(g); i >= 0) {
            slots[i].guest = -1;
            slots[i].dirty = false;
        }
    }

    void emit_dirty_stores(const SavedDirty& dirty) {
        for (int k = 0; k < dirty.count; ++k) {
            if (k + 1 < dirty.count && dirty.guest[k + 1] == dirty.guest[k] + 1 &&
                reg(dirty.guest[k]) <= 504) {
                stp(dirty.host[k], dirty.host[k + 1], cpu, static_cast<int>(reg(dirty.guest[k])));
                ++k;
            } else {
                store(dirty.host[k], cpu, reg(dirty.guest[k]));
            }
        }
    }

    void flush_all_gprs(bool invalidate) {
        const SavedDirty dirty = capture_saved_dirty(true);
        emit_dirty_stores(dirty);
        for (unsigned i = 0; i < slot_count; ++i) {
            if (slots[i].guest >= 0) {
                slots[i].dirty = false;
                if (invalidate) slots[i].guest = -1;
            }
        }
    }

    // Dirty cache slots a fault exit must write back. After a C helper call
    // only callee-saved x26/x27 still hold guest values: x4..x7 are either
    // spilled already or clobbered (cold trap paths store them before the
    // call). The flat slow trampoline preserves x1..x15, so an inline flat
    // site keeps every slot live and passes `every`.
    SavedDirty capture_saved_dirty(bool every = false) const {
        SavedDirty d{};
        for (unsigned i = 0; i < (every ? slot_count : 2u); ++i) {
            if (slots[i].guest >= 0 && slots[i].dirty) {
                const U g = static_cast<U>(slots[i].guest);
                const U h = slots[i].host;
                int pos = d.count;
                while (pos > 0 && d.guest[pos - 1] > g) {
                    d.guest[pos] = d.guest[pos - 1];
                    d.host[pos] = d.host[pos - 1];
                    --pos;
                }
                d.guest[pos] = g;
                d.host[pos] = h;
                ++d.count;
            }
        }
        return d;
    }

    void helper(U offset) {
        nzcv = Nzcv::None;
        load(16, frame, offset);
        call(16);
    }

    void check() {
        load(9, frame, offsetof(Frame, failed));
        if (retired > 65535) throw std::logic_error("oversized A64 block");
        fault_sites.push_back({mark(), current_rip, retired, capture_saved_dirty()});
        emit(0xb5000009); // cbnz x9, cold_fault_stub
    }

    void address(const Decoded& d, const Operand& o, U dest, U vsib_index = zr) {
        const auto& a = o.mem;
        if (a.base == no_reg) {
            imm(dest, (a.rip_relative ? d.next : 0) + a.disp);
        } else {
            const U b = read_gpr_reg(a.base, dest);
            if (a.disp) offset(dest, b, a.disp);
            else if (b != dest) mov(dest, b);
        }
        if (a.index != no_reg) {
            U idx = read_gpr_reg(a.index, 10);
            if (d.op == Op::Xlat) { extract(10, idx, 8); idx = 10; }
            add(dest, dest, idx, std::countr_zero(a.scale));
        } else if (vsib_index != zr) {
            add(dest, dest, vsib_index, std::countr_zero(a.scale));
        }
        if (a.addr32) mov(dest, dest, false);
        if (a.segmented() && d.op != Op::Lea) {
            load(10,cpu,a.segment == SegmentRegister::Fs ? offsetof(Cpu,fs_base) : offsetof(Cpu,gs_base));
            add(dest, dest, 10);
        }
    }

    // x1 contains the address. Scalar values are zero extended on load.
    // One table byte per 4 KiB page proves a direct flat access. Every
    // other case, including faults, guards, code pages and page-crossing
    // operands, takes the exact checked helper out of line. The fast path
    // touches only x16 and x17 and never changes NZCV.
    static constexpr U ldr_x_ops[4]{0x38606800u, 0x78606800u, 0xb8606800u, 0xf8606800u};
    static constexpr U str_x_ops[4]{0x38206800u, 0x78206800u, 0xb8206800u, 0xf8206800u};

    void flat_access(U reg, U bytes, bool store, bool update) {
        static constexpr U t0 = 16, t1 = 17;
        if (reg == t0 || reg == t1) throw std::logic_error("flat access register");
        const unsigned size = static_cast<unsigned>(std::countr_zero(bytes));
        if (bytes > 8 || (1u << size) != bytes) throw std::logic_error("flat access width");
        SlowSite site{};
        site.kind = store ? 8 + size : (update ? 4 : 0) + size;
        site.reg = reg;
        site.rip = current_rip;
        site.retired = retired;
        site.dirty = capture_saved_dirty(true);
        auto to_slow = [&](U opcode) {
            site.b14[site.n14++] = mark();
            emit(opcode);
        };
        extract(t0, 1, 34, 12);                                 // ubfx x16, x1, #12, #34
        load(t1, frame, offsetof(Frame, flat_table));
        emit(0x38606800u | (t0 << 16) | (t1 << 5) | t0);        // ldrb w16, [x17, x16]
        to_slow(0x36000000u | ((store || update ? 1u : 0u) << 19) | t0); // tbz w16, #read/write
        if (update) to_slow(0x36000000u | t0);                  // tbz w16, #0 (read)
        if (bytes == 1) {
            lsr(t1, 1, 46);
            site.b19[site.n19++] = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, slow
        } else if (ordered_memory) {
            // Merged high-address [63:46] + natural-alignment check (2 insns,
            // NZCV-preserving). Misaligned accesses branch to an inline
            // FEAT_LSE2 within-16B granule path before falling back to slow.
            and_hi_low(t1, 1, size);
            site.b19_unaligned = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, unaligned_or_hi
        } else {
            // Merged high-address [63:46] + 4 KiB page-cross check (4 insns,
            // 1 branch, NZCV-preserving).
            and_hi_low(t1, 1, 12);
            add_imm(t1, t1, bytes - 1);
            lsr(t1, t1, 12);
            site.b19[site.n19++] = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, slow
        }
        load(t1, frame, offsetof(Frame, flat_base));
        // x86 loads are acquires and stores are releases. LDAPR/STLR keep
        // that order between guest threads without the VM lock.
        static constexpr U ldapr[4]{0x38bfc000u, 0x78bfc000u, 0xb8bfc000u, 0xf8bfc000u};
        static constexpr U stlr[4]{0x089ffc00u, 0x489ffc00u, 0x889ffc00u, 0xc89ffc00u};
        if (ordered_memory) {
            add(t1, t1, 1);
            emit((store ? stlr : ldapr)[size] | (t1 << 5) | reg);
        } else {
            emit((store ? str_x_ops : ldr_x_ops)[size] | (1u << 16) | (t1 << 5) | reg);
        }
        if (islands) {
            // Long blocks: keep the 14-bit test branches local.
            const auto skip = mark();
            emit(0x14000000);
            site.island = mark();
            emit(0x14000000);                                   // b slow stub (patched)
            fix26(skip, mark());
            for (unsigned i = 0; i < site.n14; ++i) fix14(site.b14[i], site.island);
            for (unsigned i = 0; i < site.n19; ++i) fix19(site.b19[i], site.island);
            site.n14 = site.n19 = 0;
        }
        site.back = mark();
        slow_sites.push_back(site);
        calls_helper = true;
    }

    void emit_slow_sites() {
        for (const auto& site : slow_sites) {
            std::size_t to_slow = 0;
            if (site.b19_unaligned) {
                // Safe FEAT_LSE2 within-16B unaligned TSO path: single-copy
                // atomic iff (addr & 15) + bytes <= 16 and addr < 2^46.
                // 16B-crossing accesses fall through to the serialized helper.
                fix19(site.b19_unaligned, mark());
                const unsigned size = site.kind & 3u;
                const U bytes = 1u << size;
                and_hi_low(17, 1, 4);
                add_imm(17, 17, bytes - 1);
                lsr(17, 17, 4);
                to_slow = mark();
                emit(0xb5000011u);                              // cbnz x17, slow_call
                load(17, frame, offsetof(Frame, flat_base));
                if (site.kind >= 8) {
                    dmb_ish();
                    emit(str_x_ops[size] | (1u << 16) | (17u << 5) | site.reg);
                } else {
                    emit(ldr_x_ops[size] | (1u << 16) | (17u << 5) | site.reg);
                    dmb_ishld();
                }
                const auto back = mark();
                emit(0x14000000u);
                fix26(back, site.back);
            }
            const auto at = mark();
            if (to_slow) fix19(to_slow, at);
            for (unsigned i = 0; i < site.n14; ++i) {
                const auto delta = static_cast<std::int64_t>(at) - static_cast<std::int64_t>(site.b14[i]);
                if (delta >= (1 << 13)) throw LongBlock{};
                fix14(site.b14[i], at);
            }
            for (unsigned i = 0; i < site.n19; ++i) fix19(site.b19[i], at);
            if (site.island) fix26(site.island, at);
            if (site.kind >= 8) mov(2, site.reg);
            load(16, frame, offsetof(Frame, flat_slow) + 8 * site.kind);
            call(16);
            load(9, frame, offsetof(Frame, failed));
            fault_sites.push_back({mark(), site.rip, site.retired, site.dirty});
            emit(0xb5000009);                                   // cbnz x9, fault stub
            if (site.kind < 8) mov(site.reg, 0);
            const auto back = mark();
            emit(0x14000000);
            fix26(back, site.back);
        }
    }

    void load_vec_slot(U vt, U base, U off, U bytes) {
        if (bytes == 1) mem(0x3d400000u, vt, base, off, 1);
        else if (bytes == 2) mem(0x7d400000u, vt, base, off, 2);
        else if (bytes == 4) mem(0xbd400000u, vt, base, off, 4);
        else if (bytes == 8) mem(0xfd400000u, vt, base, off, 8);
        else mem(0x3dc00000u, vt, base, off, 16);
    }

    void store_vec_slot(U vt, U base, U off, U bytes) {
        if (bytes == 1) mem(0x3d000000u, vt, base, off, 1);
        else if (bytes == 2) mem(0x7d000000u, vt, base, off, 2);
        else if (bytes == 4) mem(0xbd000000u, vt, base, off, 4);
        else if (bytes == 8) mem(0xfd000000u, vt, base, off, 8);
        else mem(0x3d800000u, vt, base, off, 16);
    }

    void flat_vector_access(const Decoded& d, const Operand& o,
                            bool pure_move = false, U vreg = 0, bool vex_zero_hi = false) {
        static constexpr U t0 = 16, t1 = 17;
        const unsigned access = vector_access(d, o);
        const U bytes = access & 63u;
        const bool is_store = (access & 0x80u) != 0;
        const bool need_aligned = (access & 0x40u) != 0;

        address(d, o, 1);
        if ((access & 0x300u) || !(bytes == 1 || bytes == 2 || bytes == 4 ||
                                   bytes == 8 || bytes == 16 || bytes == 32)) {
            before_mem_call();
            mov(0, frame);
            imm(2, access);
            emit_vector_mask(*this, d, cpu);
            imm(3, d.rip);
            helper(offsetof(Frame, vector_io));
            check();
            return;
        }

        VecSlowSite site{};
        site.access = access;
        site.bytes = bytes;
        site.is_store = is_store;
        site.pure_move = pure_move;
        site.vex_zero_hi = vex_zero_hi;
        site.vreg = vreg;
        site.rip = current_rip;
        site.retired = retired;
        site.dirty = capture_saved_dirty(true);

        extract(t0, 1, 34, 12);                                 // ubfx x16, x1, #12, #34
        load(t1, frame, offsetof(Frame, flat_table));
        emit(0x38606800u | (t0 << 16) | (t1 << 5) | t0);        // ldrb w16, [x17, x16]
        site.b14 = mark();
        emit(0x36000000u | ((is_store ? 1u : 0u) << 19) | t0);  // tbz w16, #0/1, vec_slow

        if (need_aligned) {
            const U log_b = static_cast<U>(std::countr_zero(bytes));
            and_hi_low(t1, 1, log_b);
            site.b19 = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, vec_slow
        } else if (bytes == 1) {
            lsr(t1, 1, 46);
            site.b19 = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, vec_slow
        } else if (ordered_memory && bytes <= 8) {
            // Ordered 2/4/8B vector accesses require staying within a 16B granule for LSE2.
            and_hi_low(t1, 1, 4);
            add_imm(t1, t1, bytes - 1);
            lsr(t1, t1, 4);
            site.b19 = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, vec_slow
        } else {
            and_hi_low(t1, 1, 12);
            add_imm(t1, t1, bytes - 1);
            lsr(t1, t1, 12);
            site.b19 = mark();
            emit(0xb5000000u | t1);                             // cbnz x17, vec_slow
        }

        const U xmm_off = offsetof(Cpu, xmm) + 16u * vreg;
        const U ymm_off = offsetof(Cpu, ymm_hi) + 16u * vreg;
        constexpr U scratch_off = offsetof(Frame, vector_scratch);

        load(t1, frame, offsetof(Frame, flat_base));
        if (bytes == 32) {
            add(t1, t1, 1);
            if (is_store) {
                if (pure_move) {
                    load_vec_slot(0, cpu, xmm_off, 16);
                    load_vec_slot(1, cpu, ymm_off, 16);
                } else {
                    ldp_q(0, 1, frame, static_cast<int>(scratch_off));
                }
                if (ordered_memory) dmb_ish();
                stp_q(0, 1, t1, 0);
            } else {
                ldp_q(0, 1, t1, 0);
                if (ordered_memory) dmb_ishld();
                if (pure_move) {
                    store_vec_slot(0, cpu, xmm_off, 16);
                    store_vec_slot(1, cpu, ymm_off, 16);
                } else {
                    stp_q(0, 1, frame, static_cast<int>(scratch_off));
                }
            }
        } else if (is_store) {
            if (pure_move) load_vec_slot(0, cpu, xmm_off, bytes);
            else load_vec_slot(0, frame, scratch_off, bytes);
            if (ordered_memory) dmb_ish();
            str_v_reg(0, t1, 1, bytes);
        } else {
            ldr_v_reg(0, t1, 1, bytes);
            if (ordered_memory) dmb_ishld();
            if (pure_move) {
                store_vec_slot(0, cpu, xmm_off, 16);
                if (vex_zero_hi) {
                    emit(0x6f00e400u);                          // movi v0.2d, #0
                    store_vec_slot(0, cpu, ymm_off, 16);
                }
            } else {
                store_vec_slot(0, frame, scratch_off, bytes);
            }
        }

        if (islands) {
            const auto skip = mark();
            emit(0x14000000u);
            site.island = mark();
            emit(0x14000000u);
            fix26(skip, mark());
            fix14(site.b14, site.island);
            fix19(site.b19, site.island);
            site.b14 = site.b19 = 0;
        }
        site.back = mark();
        vec_slow_sites.push_back(site);
        calls_helper = true;
    }

    void emit_vec_slow_sites() {
        if (vec_slow_sites.empty()) return;
        const bool shared_tramp = vec_slow_sites.size() >= 2;
        constexpr U scratch_off = offsetof(Frame, vector_scratch);
        for (const auto& site : vec_slow_sites) {
            const auto at = mark();
            if (site.b14) {
                const auto delta = static_cast<std::int64_t>(at) - static_cast<std::int64_t>(site.b14);
                if (delta >= (1 << 13)) throw LongBlock{};
                fix14(site.b14, at);
            }
            if (site.b19) fix19(site.b19, at);
            if (site.island) fix26(site.island, at);

            const U xmm_off = offsetof(Cpu, xmm) + 16u * site.vreg;
            const U ymm_off = offsetof(Cpu, ymm_hi) + 16u * site.vreg;
            if (site.pure_move && site.is_store) {
                if (site.bytes == 32) {
                    load_vec_slot(0, cpu, xmm_off, 16);
                    load_vec_slot(1, cpu, ymm_off, 16);
                    stp_q(0, 1, frame, static_cast<int>(scratch_off));
                } else {
                    load_vec_slot(0, cpu, xmm_off, site.bytes);
                    store_vec_slot(0, frame, scratch_off, site.bytes);
                }
            }
            if (shared_tramp) {
                imm(2, site.access);
                imm(3, site.rip);
                vec_bl_sites.push_back(mark());
                emit(0x94000000u);                              // bl vec_io_trampoline
            } else {
                emit(0xa9be17e4u);                              // stp x4, x5, [sp, #-32]!
                stp(6, 7, 31, 16);
                mov(0, frame);
                imm(2, site.access);
                imm(3, site.rip);
                load(16, frame, offsetof(Frame, vector_io));
                call(16);
                ldp(6, 7, 31, 16);
                emit(0xa8c217e4u);                              // ldp x4, x5, [sp], #32
            }
            load(9, frame, offsetof(Frame, failed));
            fault_sites.push_back({mark(), site.rip, site.retired, site.dirty});
            emit(0xb5000009u);                                  // cbnz x9, fault_stub
            if (site.pure_move && !site.is_store) {
                if (site.bytes == 32) {
                    ldp_q(0, 1, frame, static_cast<int>(scratch_off));
                    store_vec_slot(0, cpu, xmm_off, 16);
                    store_vec_slot(1, cpu, ymm_off, 16);
                } else {
                    load_vec_slot(0, frame, scratch_off, site.bytes);
                    store_vec_slot(0, cpu, xmm_off, 16);
                    if (site.vex_zero_hi) {
                        emit(0x6f00e400u);                      // movi v0.2d, #0
                        store_vec_slot(0, cpu, ymm_off, 16);
                    }
                }
            }
            const auto back = mark();
            emit(0x14000000u);
            fix26(back, site.back);
        }
        if (shared_tramp) {
            const auto tramp = mark();
            for (auto at : vec_bl_sites) fix26(at, tramp);
            emit(0xa9bd13feu);                                  // stp x30, x4, [sp, #-48]!
            stp(5, 6, 31, 16);
            store(7, 31, 32);
            mov(0, frame);
            load(16, frame, offsetof(Frame, vector_io));
            call(16);
            load(7, 31, 32);
            ldp(5, 6, 31, 16);
            emit(0xa8c313feu);                                  // ldp x30, x4, [sp], #48
            ret();
        }
    }

    void read_memory(U dest, U bytes, bool update = false) {
        flat_access(dest, bytes, false, update);
    }
    void write_memory(U value, U bytes) {
        flat_access(value, bytes, true, false);
    }
    void get(const Decoded& d, const Operand& o, U dest, bool update = false) {
        switch (o.kind) {
        case Kind::Imm: imm(dest, o.imm); break;
        case Kind::Reg: {
            const U r = read_gpr_reg(o.reg, dest);
            extract(dest, r, o.width, o.high ? 8 : 0);
            break;
        }
        case Kind::Mem:
            address(d, o, 1);
            read_memory(dest, o.width / 8, update);
            break;
        default: throw std::logic_error("unsupported JIT source");
        }
    }
    void put(const Decoded& d, U value) {
        const auto& o = d.dst;
        if (o.kind == Kind::Mem) {
            address(d, o, 1);
            write_memory(value, o.width / 8);
            return;
        }
        if (o.kind != Kind::Reg) throw std::logic_error("unsupported JIT destination");
        write_gpr(o.reg, o.width, o.high, value);
    }

    // Test the one predicate selected by the opcode. Use live A64 NZCV when
    // available; otherwise test guest RFLAGS directly without modifying it.
    U test_condition(U cc) {
        if (const int direct = map_nzcv_cc(nzcv, cc); direct >= 0)
            return static_cast<U>(direct);
        // O, B, E, BE, S, P, L, LE. Odd condition codes invert the test.
        constexpr std::array<U,8> bit{11,0,6,0,7,2,7,6};
        const auto group = (cc >> 1) & 7;
        load(9,cpu,flags_at);
        if (group == 3) {
            rr(0x2a400000 | (6 << 10),9,9,9); // ORR CF | ZF at bit 0
        } else if (group >= 6) {
            rr(0x4a400000 | (4 << 10),10,9,9); // EOR SF ^ OF at bit 7
            if (group == 7)
                rr(0x2a400000 | (1 << 10),10,9,10); // ORR original ZF | (SF ^ OF) at bit 6
        }
        const U src = group >= 6 ? 10 : 9;
        const U rotation = (64 - bit[group]) & 63;
        emit(0xf240001f | (rotation << 16) | (src << 5)); // TST Xsrc,#(1 << bit)
        nzcv = Nzcv::None;
        return (cc & 1) ^ 1; // NE for the positive predicate, EQ for its inverse
    }
    void select(U rd, U yes, U no, U cond) {
        emit(0x9a800000 | (no << 16) | (cond << 12) | (yes << 5) | rd); // CSEL
    }
    void raise(U code) {
        flush_all_gprs(true);
        imm(9, current_rip);
        store(9, cpu, rip_at);
        mov(0,frame);
        mov(1,cpu);
        imm(2,code);
        helper(offsetof(Frame,trap));
        check();
    }
    void check_target(U value) {
        // Compare with the sign-extended low 48 bits before committing
        // a stack change. The valid path never enters the trap helper.
        extract(9,value,48,0,true);
        rr(0x6b000000,zr,9,value); // CMP x9,value
        nzcv = Nzcv::None;
        const auto valid = mark();
        emit(0x54000000); // B.EQ
        // Cold trap path: flush dirty GPRs without mutating hot-path cache state!
        for (unsigned i = 0; i < slot_count; ++i)
            if (slots[i].guest >= 0 && slots[i].dirty)
                store(slots[i].host, cpu, reg(static_cast<U>(slots[i].guest)));
        imm(9, current_rip);
        store(9, cpu, rip_at);
        mov(0,frame);
        mov(1,cpu);
        imm(2,0xc0000005);
        helper(offsetof(Frame,trap));
        check();
        fix19(valid,mark());
    }
    void conditional_branch(const Decoded& d) {
        U taken;
        if (d.op == Op::Jcc) {
            taken = test_condition(d.cc);
        } else {
            flush_all_gprs(true);
            count_test(d);
            nzcv = Nzcv::None;
            taken = d.op == Op::Jcxz ? 0 : 1; // EQ / NE
        }
        if (!canonical_address(d.dst.imm)) {
            const auto skip = mark();
            emit(0x54000000 | (taken ^ 1)); // B.!taken
            for (unsigned i = 0; i < slot_count; ++i)
                if (slots[i].guest >= 0 && slots[i].dirty)
                    store(slots[i].host, cpu, reg(static_cast<U>(slots[i].guest)));
            imm(9, current_rip);
            store(9, cpu, rip_at);
            mov(0,frame);
            mov(1,cpu);
            imm(2,0xc0000005);
            helper(offsetof(Frame,trap));
            check();
            fix19(skip,mark());
            imm(result,d.next);
        } else {
            const auto delta = static_cast<std::int64_t>(d.dst.imm - d.next);
            imm(rhs,d.next);
            if (delta >= -4095 && delta <= 4095) offset(lhs,rhs,delta);
            else imm(lhs,d.dst.imm);
            select(result,lhs,rhs,taken);
        }
        if (d.op == Op::Loop) store(9,cpu,reg(Rcx));
        store(result,cpu,rip_at);
    }
    void push(U value, U bytes) {
        read_gpr(Rsp, aux);
        offset(aux, aux, -static_cast<std::int64_t>(bytes));
        mov(1, aux);
        write_memory(value, bytes);
        write_gpr(Rsp, 64, false, aux);
    }
    void enter(const Decoded& d) {
        flush_all_gprs(true);
        const auto bytes = d.dst.width / 8;
        const auto nesting = static_cast<unsigned>(d.aux.imm);
        load(lhs,cpu,reg(Rbp));
        load(aux,cpu,reg(Rsp));
        offset(aux,aux,-bytes);
        mov(rhs,aux);
        mov(1,aux);
        write_memory(lhs,bytes);
        if (nesting > 1) {
            const auto copy = mark();
            offset(lhs,lhs,-bytes);
            mov(1,lhs);
            read_memory(result,bytes);
            offset(aux,aux,-bytes);
            mov(1,aux);
            write_memory(result,bytes);
            offset(9,rhs,-static_cast<int>(nesting-1)*bytes);
            rr(0x4b000000,9,aux,9); // SUB x9,aux,end
            emit(0xb5000009); // CBNZ x9,copy
            fix19(mark()-1,copy);
        }
        if (nesting) {
            offset(aux,aux,-bytes);
            mov(1,aux);
            write_memory(rhs,bytes);
        }
        offset(aux,aux,-static_cast<std::int64_t>(d.src.imm));
        before_mem_call(); // the C helper clobbers x4..x7
        mov(0,frame);
        mov(1,aux);
        helper(offsetof(Frame,check_stack));
        check();
        put(d,rhs);
        store(aux,cpu,reg(Rsp));
        flush_all_gprs(true);
    }
    void pop(U dest, U bytes, U extra, U base = Rsp, bool returning = false) {
        read_gpr(base, aux);
        mov(1, aux);
        read_memory(dest, bytes);
        if (returning) check_target(dest);
        offset(aux, aux, bytes + extra);
        write_gpr(Rsp, 64, false, aux);
    }
#include "win64/jit/status.inc"
    void update_flags(Op op, U bits, U left, U right, U value) {
        if (inline_status(op,bits,left,right,value)) {
            nzcv = nzcv_for(op);
            if (defines_status(op)) store(zr, chain_state, 0);
            return;
        }
        before_mem_call();
        load(0,cpu,flags_at);
        imm(1,(static_cast<U>(op) << 8) | bits);
        mov(2,left);
        mov(3,right);
        mov(4,value);
        helper(offsetof(Frame,flags));
        store(0,cpu,flags_at);
        if (defines_status(op)) store(zr, chain_state, 0);
    }
    void emit_nzcv_only(Op op, U bits, U left, U right, U value) {
        const bool logic = op == Op::Test || op == Op::And || op == Op::Or || op == Op::Xor;
        const bool plus = op == Op::Add || op == Op::Inc;
        const U shift = bits < 32 ? 32 - bits : 0;
        if (logic) {
            rr(0x2b000000 | (shift << 10), zr, zr, value, bits == 64); // CMN ZR, value, LSL #shift
        } else {
            if (shift) rr(0x2a000000 | (shift << 10), 11, zr, left, false);
            const U flags = plus ? 0x2b000000 : 0x6b000000;
            rr(flags | (shift << 10), zr, shift ? 11 : left, right, bits == 64);
        }
        nzcv = nzcv_for(op);
    }
    void defer_status(Op op, U bits, U left, U right, U value, bool already_nzcv) {
        if (!already_nzcv) emit_nzcv_only(op, bits, left, right, value);
        else nzcv = nzcv_for(op);
        imm(9, (static_cast<U>(op) << 8) | bits);
        stp(9, left, chain_state, 0);
        stp(right, value, chain_state, 16);
    }
    void atomic_access(const Decoded& d) {
        flush_all_gprs(true);
        mov(0,frame);
        imm(2,(static_cast<U>(d.op) << 8) | d.dst.width);
        mov(3,rhs);
        if (d.op == Op::Cmpxchg) {
            load(4,cpu,reg(Rax));
            extract(4,4,d.dst.width);
        } else mov(4,zr);
        if (d.op == Op::Adc || d.op == Op::Sbb) {
            load(5,cpu,flags_at);
            extract(5,5,1);
        } else mov(5,zr);
        helper(offsetof(Frame,atomic));
        check();
        mov(lhs,0);
    }
    void exchange_pair(const Decoded& d) {
        flush_all_gprs(true);
        const bool wide = d.dst.width == 128;
        address(d,d.dst,1);
        // A failed compare overwrites the implicit RDX:RAX pair. Drop any
        // cached copy introduced when computing the memory address.
        flush_all_gprs(true);
        mov(0,frame);
        imm(2,d.dst.width/8);
        load(lhs,cpu,reg(Rax));
        load(rhs,cpu,reg(Rdx));
        load(5,cpu,reg(Rbx));
        load(6,cpu,reg(Rcx));
        if (!wide) {
            insert(lhs,rhs,32,32);
            insert(5,6,32,32);
            mov(rhs,zr);
            mov(6,zr);
        }
        mov(3,lhs);
        mov(4,rhs);
        imm(7,d.rip);
        static_assert(sizeof(Memory::Pair) == 16);
        helper(offsetof(Frame,compare_exchange));
        check();
        rr(0x4a000000,9,0,lhs);
        if (wide) {
            rr(0x4a000000,10,1,rhs);
            rr(0x2a000000,9,9,10);
        }
        emit(0xf100013f); // CMP x9,#0
        emit(0x9a9f17e9); // CSET x9,EQ
        load(aux,cpu,flags_at);
        insert(aux,9,1,6);
        store(aux,cpu,flags_at);
        const auto success = mark();
        emit(0x54000000); // B.EQ
        if (!wide) {
            extract(1,0,32,32);
            mov(0,0,false);
        }
        store(0,cpu,reg(Rax));
        store(1,cpu,reg(Rdx));
        fix19(success,mark());
    }
    void exchange(const Decoded& d) {
        flush_all_gprs(true);
        const auto bits = d.dst.width;
        const bool memory = d.dst.kind == Kind::Mem;
        const bool atomic = d.lock || (memory && d.op == Op::Xchg);
        get(d,d.src,rhs);
        if (atomic) {
            address(d,d.dst,1);
            atomic_access(d);
        } else get(d,d.dst,lhs,true);
        if (d.op == Op::Cmpxchg) {
            load(aux,cpu,reg(Rax));
            extract(aux,aux,bits);
            rr(0x4b000000,result,aux,lhs);
            if (memory && !atomic) {
                emit(0xf10002ff); // CMP x23,#0
                emit(0x9a800000 | (lhs << 16) | (rhs << 5) | 11); // CSEL x11,rhs,lhs,EQ
                put(d,11);
            }
            const auto success = mark();
            emit(0xb4000000 | result); // CBZ
            write_part(Rax,bits,lhs);
            if (memory) fix19(success,mark());
            else {
                const auto done = mark();
                emit(0x14000000);
                fix19(success,mark());
                put(d,rhs);
                flush_all_gprs(true);
                words[done] |= static_cast<U>(mark() - done);
            }
            update_flags(Op::Cmp,bits,aux,lhs,result);
            flush_all_gprs(true);
            return;
        }
        auto source = d;
        source.dst = d.src;
        if (d.op == Op::Xadd) add(result,lhs,rhs);
        else mov(result,rhs);
        if (memory && !atomic) put(d,result);
        put(source,lhs);
        if (!memory) put(d,result);
        if (d.op == Op::Xadd) update_flags(Op::Add,bits,lhs,rhs,result);
        flush_all_gprs(true);
    }
    void bit_operation(const Decoded& d) {
        flush_all_gprs(true);
        const auto bits = d.dst.width;
        const U shift = std::countr_zero(bits);
        const bool memory = d.dst.kind == Kind::Mem;
        get(d,d.src,rhs);
        if (memory) {
            auto m = d.dst;
            m.mem.segment = SegmentRegister::Ds;
            address(d,m,aux);
            if (d.src.kind == Kind::Reg) {
                extract(9,rhs,bits-shift,shift,true);
                add(aux,aux,9,shift-3,!m.mem.addr32);
            }
            if (d.dst.mem.segmented()) {
                const bool fs = d.dst.mem.segment == SegmentRegister::Fs;
                load(9,cpu,fs ? offsetof(Cpu,fs_base) : offsetof(Cpu,gs_base));
                add(aux,aux,9);
            }
        }
        extract(rhs,rhs,shift);
        imm(9,1);
        rr(0x1ac02000,rhs,9,rhs); // LSLV mask
        if (memory) {
            mov(1,aux);
            if (d.lock) atomic_access(d);
            else read_memory(lhs,bits / 8,d.op != Op::Bt);
        } else get(d,d.dst,lhs);
        if (!d.lock && d.op != Op::Bt) {
            if (d.op == Op::Bts) rr(0x2a000000,result,lhs,rhs);
            if (d.op == Op::Btr) rr(0x0a200000,result,lhs,rhs);
            if (d.op == Op::Btc) rr(0x4a000000,result,lhs,rhs);
            if (memory) {
                mov(1,aux);
                write_memory(result,bits / 8);
            } else put(d,result);
        }
        rr(0x6a000000,zr,lhs,rhs); // TST old,mask
        nzcv = Nzcv::None;
        emit(0x9a9f07e9); // CSET x9,NE
        load(10,cpu,flags_at);
        insert(10,9,1,0);
        store(10,cpu,flags_at);
        flush_all_gprs(true);
    }

    void alu(const Decoded& d, FlagsMode fmode) {
        const bool three = d.aux.kind != Kind::None;
        const auto bits = d.dst.width;
        const bool wide = bits == 64;
        const bool update = d.op != Op::Test && d.op != Op::Cmp;

        // XOR reg,reg needs no input and can skip a GPR load.
        if (!d.lock && !three && d.op == Op::Xor && d.dst.kind == Kind::Reg &&
            d.src.kind == Kind::Reg && d.dst.reg == d.src.reg && bits >= 32) {
            write_gpr(d.dst.reg, bits, false, zr);
            if (fmode == FlagsMode::Dead) return;
            emit(0xea1f03ff); // ANDS xzr, xzr, xzr -> N=0, Z=1, C=0, V=0
            nzcv = Nzcv::Logic;
            if (fmode == FlagsMode::NzcvOnly) return;
            if (fmode == FlagsMode::Defer) {
                imm(9, (static_cast<U>(Op::Xor) << 8) | bits);
                stp(9, zr, chain_state, 0);
                stp(zr, zr, chain_state, 16);
                return;
            }
            load(9, cpu, flags_at);
            imm(10, 0x8d5);
            rr(0x0a200000, 9, 9, 10); // BIC status
            imm(10, 0x44); // ZF | PF
            rr(0x2a000000, 9, 9, 10);
            store(9, cpu, flags_at);
            store(zr, chain_state, 0);
            return;
        }

        // Self-test idiom: TEST reg, reg reads the register once.
        if (!d.lock && !three && d.op == Op::Test && d.dst.kind == Kind::Reg &&
            d.src.kind == Kind::Reg && d.dst.reg == d.src.reg &&
            d.dst.width == d.src.width && d.dst.high == d.src.high) {
            if (fmode == FlagsMode::Dead) return;
            const U r = read_gpr_reg(d.dst.reg, result);
            if (bits < 32) extract(result, r, bits, d.dst.high ? 8 : 0);
            else if (bits == 32) mov(result, r, false);
            else mov(result, r);
            if (fmode == FlagsMode::NzcvOnly) {
                emit_nzcv_only(Op::Test, bits, result, result, result);
            } else if (fmode == FlagsMode::Defer) {
                defer_status(Op::Test, bits, result, result, result, false);
            } else {
                update_flags(Op::Test, bits, result, result, result);
            }
            return;
        }

        // Fast immediate Add/Sub/Cmp/Inc/Dec on 32/64-bit registers when imm12 fits.
        if (!d.lock && !three && bits >= 32 && d.dst.kind == Kind::Reg &&
            (d.op == Op::Add || d.op == Op::Sub || d.op == Op::Cmp || d.op == Op::Inc || d.op == Op::Dec) &&
            (d.src.kind == Kind::None || (d.src.kind == Kind::Imm && d.src.imm < 4096))) {
            // CMP with dead flags has no destination. Unflagged SUB
            // immediate to register 31 would write SP instead of ZR.
            if (!update && fmode == FlagsMode::Dead) return;
            const U imm12 = d.src.kind == Kind::None ? 1u : static_cast<U>(d.src.imm);
            const bool plus = d.op == Op::Add || d.op == Op::Inc;
            const U src_r = read_gpr_reg(d.dst.reg, lhs);
            if (fmode == FlagsMode::Dead || fmode == FlagsMode::NzcvOnly) {
                const bool setf = fmode == FlagsMode::NzcvOnly;
                const U out_r = update ? result : zr;
                if (plus) add_imm(out_r, src_r, imm12, wide, setf);
                else sub_imm(out_r, src_r, imm12, wide, setf);
                if (setf) nzcv = nzcv_for(d.op);
                if (update) write_gpr(d.dst.reg, bits, false, result);
                return;
            }
            if (fmode == FlagsMode::Defer) {
                if (bits == 32) mov(lhs, src_r, false); else mov(lhs, src_r);
                imm(rhs, imm12);
                if (plus) add_imm(result, lhs, imm12, wide, true);
                else sub_imm(result, lhs, imm12, wide, true);
                if (update) write_gpr(d.dst.reg, bits, false, result);
                defer_status(d.op, bits, lhs, rhs, result, true);
                return;
            }
        }

        // Fast immediate shifts (Shl/Shr/Sar) with constant count.
        if (!d.lock && !three && (d.op == Op::Shl || d.op == Op::Shr || d.op == Op::Sar) &&
            d.src.kind == Kind::Imm) {
            const U count = static_cast<U>(d.src.imm) & (wide ? 63u : 31u);
            get(d, d.dst, lhs, update);
            if (count == 0) {
                mov(result, lhs, wide);
                if (update) put(d, result);
                return; // zero count preserves all flags
            }
            if (count < bits) {
                if (d.op == Op::Shl) lsl(result, lhs, count, wide);
                else if (d.op == Op::Shr) lsr(result, lhs, count, wide);
                else {
                    if (bits < 32) { extract(9, lhs, bits, 0, true); asr(result, 9, count, false); }
                    else asr(result, lhs, count, wide);
                }
                if (update) put(d, result);
                if (fmode != FlagsMode::Dead) {
                    imm(rhs, d.src.imm);
                    update_flags(d.op, bits, lhs, rhs, result);
                }
                return;
            }
            // Fall through for count >= bits (e.g., 8/16-bit shifts with count >= width)
            imm(rhs, d.src.imm);
            switch (d.op) {
            case Op::Shl: rr(0x1ac02000, result, lhs, rhs, wide); break;
            case Op::Shr: rr(0x1ac02400, result, lhs, rhs, wide); break;
            case Op::Sar:
                extract(9, lhs, bits, 0, true);
                rr(0x1ac02800, result, 9, rhs, wide);
                break;
            default: break;
            }
            if (update) put(d, result);
            if (fmode != FlagsMode::Dead) update_flags(d.op, bits, lhs, rhs, result);
            return;
        }

        if (!d.lock) get(d, three ? d.src : d.dst, lhs, !three && update);
        if (d.src.kind == Kind::None) imm(rhs, 1);
        else get(d, three ? d.aux : d.src, rhs);
        if (d.lock) {
            address(d,d.dst,1);
            atomic_access(d);
        }
        bool nzcv_set = false;
        const bool want_nzcv = !d.lock && bits >= 32 &&
            (fmode == FlagsMode::NzcvOnly || fmode == FlagsMode::Defer) &&
            d.dst.kind != Kind::Mem;
        switch (d.op) {
        case Op::Add: case Op::Inc:
            rr(want_nzcv ? 0x2b000000 : 0x0b000000, result, lhs, rhs, wide);
            nzcv_set = want_nzcv;
            break;
        case Op::Sub: case Op::Cmp: case Op::Dec:
            rr(want_nzcv ? 0x6b000000 : 0x4b000000, result, lhs, rhs, wide);
            nzcv_set = want_nzcv;
            break;
        case Op::Adc: case Op::Sbb:
            load(9, cpu, flags_at);
            extract(9, 9, 1);
            if (d.op == Op::Adc) {
                add(result, lhs, rhs, 0, wide);
                add(result, result, 9, 0, wide);
            } else {
                rr(0x4b000000, result, lhs, rhs, wide);
                rr(0x4b000000, result, result, 9, wide);
            }
            break;
        case Op::Neg:
            mov(rhs, lhs);
            mov(lhs, zr);
            rr(want_nzcv ? 0x6b000000 : 0x4b000000, result, lhs, rhs, wide);
            nzcv_set = want_nzcv;
            break;
        case Op::And: case Op::Test:
            rr(want_nzcv ? 0x6a000000 : 0x0a000000, result, lhs, rhs, wide);
            nzcv_set = want_nzcv;
            break;
        case Op::Or: rr(0x2a000000, result, lhs, rhs, wide); break;
        case Op::Xor: rr(0x4a000000, result, lhs, rhs, wide); break;
        case Op::Not: rr(0x2a200000, result, zr, lhs, wide); break;
        case Op::Imul: rr(0x1b007c00, result, lhs, rhs, wide); break;
        case Op::Shl: rr(0x1ac02000, result, lhs, rhs, wide); break;
        case Op::Shr: rr(0x1ac02400, result, lhs, rhs, wide); break;
        case Op::Sar:
            extract(9, lhs, bits, 0, true);
            rr(0x1ac02800, result, 9, rhs, wide);
            break;
        case Op::Rol: case Op::Ror: rotate(d); break;
        default: throw std::logic_error("unsupported JIT opcode");
        }
        if (!d.lock && update) put(d, result);
        if (d.op == Op::Not || fmode == FlagsMode::Dead) return;
        if (fmode == FlagsMode::NzcvOnly) {
            if (nzcv_set) nzcv = nzcv_for(d.op);
            else emit_nzcv_only(d.op, bits, lhs, rhs, result);
        } else if (fmode == FlagsMode::Defer) {
            defer_status(d.op, bits, lhs, rhs, result, nzcv_set);
        } else {
            update_flags(d.op, bits, lhs, rhs, result);
        }
    }

    // One restartable REP iteration is one engine step.
    void string_operation(const Decoded& d) {
        flush_all_gprs(true);
        const bool compare = d.op == Op::Cmps || d.op == Op::Scas;
        const bool source = d.op == Op::Movs || d.op == Op::Lods || d.op == Op::Cmps;
        const auto width = d.dst.width;
        std::size_t zero_count{};
        if (d.rep) {
            imm(9, d.rip);
            store(9, cpu, rip_at);
            load(aux,cpu,reg(Rcx));
            if (d.addr32) mov(aux,aux,false);
            zero_count = mark();
            emit(0xb4000000 | aux); // CBZ count,next
        }
        Operand accumulator;
        accumulator.kind = Kind::Reg;
        accumulator.reg = Rax;
        accumulator.width = width;
        auto transfer = d;
        if (compare) {
            transfer.op = Op::Cmp;
            transfer.src = d.dst;
            transfer.dst = source ? d.src : accumulator;
            alu(transfer, !d.rep ? FlagsMode::Materialize : FlagsMode::Dead);
        } else {
            get(d, source ? d.src : accumulator, result);
            if (d.op == Op::Lods) transfer.dst = accumulator;
            put(transfer,result);
        }
        flush_all_gprs(true);
        const U bytes = width / 8;
        load(9,cpu,flags_at);
        extract(9,9,1,10);
        imm(10,bytes);
        rr(0x4b000000 | ((std::countr_zero(bytes)+1) << 10),10,10,9);
        auto advance = [&](U index) {
            load(11,cpu,reg(index));
            add(11,11,10,0,!d.addr32);
            store(11,cpu,reg(index));
        };
        if (source) advance(Rsi);
        if (d.op != Op::Lods) advance(Rdi);
        std::size_t repeat{}, exhausted{};
        if (d.rep) {
            offset(aux,aux,-1);
            store(aux,cpu,reg(Rcx));
            if (compare) {
                exhausted = mark();
                emit(0xb4000000 | aux); // CBZ count,commit_flags
                repeat = mark();
                emit((d.rep == 0xf3 ? 0xb4000000 : 0xb5000000) | result); // REPE / REPNE
                fix19(exhausted,mark());
                update_flags(Op::Cmp,width,lhs,rhs,result);
            } else {
                repeat = mark();
                emit(0xb5000000 | aux);
            }
            fix19(zero_count,mark());
        }
        imm(9,d.next);
        store(9,cpu,rip_at);
        if (d.rep) fix19(repeat,mark());
    }

    void gather(const Decoded& d) {
        flush_all_gprs(true);
        const U width = d.src.width/8, index = d.aux.width/8;
        const U lanes = d.vector_bits/(8*std::max(width,index));
        const U used = lanes*width;
        const auto lane = [](U reg, U offset) -> U {
            return (offset < 16 ? offsetof(Cpu,xmm) : offsetof(Cpu,ymm_hi)) + 16*reg + (offset & 15);
        };
        for (U offset = 0; offset < used; offset += 16) {
            const U at = lane(d.vvvv,offset);
            if (used == 8) mem(0xfd400000,0,cpu,at,8);
            else mem(0x3dc00000,0,cpu,at,16);
            emit(width == 8 ? 0x4ee0a800 : 0x4ea0a800); // CMLT v0.2D/4S,v0,#0
            mem(0x3d800000,0,cpu,at,16);
        }
        if (used <= 16) {
            store(zr,cpu,lane(d.vvvv,16));
            store(zr,cpu,lane(d.vvvv,24));
        }
        const U write = width == 8 ? 0xf9000000 : 0xb9000000;
        for (U i = 0; i < lanes; ++i) {
            const U mask = lane(d.vvvv,i*width);
            mem(0xb9400000,9,cpu,mask,4);
            const auto skip = mark();
            emit(0x34000009);
            mem(index == 8 ? 0xf9400000 : 0xb9800000,10,cpu,lane(d.aux.reg,i*index),index);
            address(d,d.src,1,10);
            read_memory(result,width);
            mem(write,result,cpu,lane(d.dst.reg,i*width),width);
            mem(write,zr,cpu,mask,width);
            fix19(skip,mark());
        }
        for (U off = used; off < 32; off += 8) store(zr,cpu,lane(d.dst.reg,off));
    }

    void vector_memory_access(const Decoded& d, const Operand& o) {
        flat_vector_access(d, o);
    }
    void floating_stack(const Decoded& d) {
        flush_all_gprs(true);
        imm(9, current_rip);
        store(9, cpu, rip_at);
        constexpr U base = offsetof(Cpu,x87), status = base + offsetof(X87State,status);
        using enum x87::Action;
        const auto action = static_cast<x87::Action>(d.variant);
        std::size_t valid_xcr{};
        switch (action) {
        case ReadXcr:
            load(9,cpu,reg(Rcx));
            valid_xcr = mark();
            emit(0x34000009);
            break;
        case Init:
            static_assert(offsetof(X87State,control) == 0 && offsetof(X87State,status) == 2 &&
                          offsetof(X87State,tags) == 4 && offsetof(X87State,opcode) == 6);
            imm(9,0x0000ffff0000037f);
            store(9,cpu,base);
            store(zr,cpu,base + offsetof(X87State,ip));
            store(zr,cpu,base + offsetof(X87State,dp));
            static_assert(offsetof(X87State,ip_selector) == 24 && offsetof(X87State,dp_selector) == 26);
            mem(0xb9000000,zr,cpu,base + offsetof(X87State,ip_selector),4);
            return;
        case Clear:
            mem(0x79400000,9,cpu,status,2);
            imm(10,0x7f00);
            rr(0x0a000000,9,9,10);
            mem(0x79000000,9,cpu,status,2);
            return;
        case StatusAx:
            mem(0x79400000,9,cpu,status,2);
            mem(0x79000000,9,cpu,reg(Rax),2);
            return;
        case StoreStatus: case StoreControl:
            address(d,d.dst,1);
            mem(0x79400000,9,cpu,action == StoreStatus ? status : base,2);
            write_memory(9,2);
            return;
        default: break;
        }
        const auto& operand = d.dst.kind == Kind::Mem ? d.dst : d.src;
        if (operand.kind == Kind::Mem) address(d,operand,2);
        else mov(2,zr);
        before_mem_call(); // the C helper clobbers x4..x7
        mov(0,frame);
        mov(1,cpu);
        imm(3,d.aux.imm);
        nzcv = Nzcv::None;
        load(16,frame,offsetof(Frame,x87));
        load(16,16,8 * d.variant);
        call(16);
        check();
        if (action == ReadXcr) {
            const auto done = mark();
            emit(0x14000000);
            fix19(valid_xcr,mark());
            imm(9,x87::xcr0);
            store(9,cpu,reg(Rax));
            store(zr,cpu,reg(Rdx));
            words[done] |= static_cast<U>(mark() - done);
        }
    }

    void mmx_wait() {
        constexpr U base = offsetof(Cpu,x87);
        mem(0x79400000,9,cpu,base + offsetof(X87State,status),2);
        mem(0x79400000,10,cpu,base + offsetof(X87State,control),2);
        rr(0x0a200000,9,9,10);
        extract(9,9,6);
        const auto clear = mark();
        emit(0xb4000009);
        Decoded wait{};
        wait.variant = unsigned(x87::Action::Wait);
        floating_stack(wait);
        fix19(clear,mark());
    }

    void mmx_commit(const Decoded& d) {
        constexpr U base = offsetof(Cpu,x87);
        if (d.variant == 0x77) {
            imm(9,0xffff);
            mem(0x79000000,9,cpu,base + offsetof(X87State,tags),2);
        } else {
            mem(0x79400000,9,cpu,base + offsetof(X87State,status),2);
            insert(9,zr,3,11);
            mem(0x79000000,9,cpu,base + offsetof(X87State,status),2);
            mem(0x79000000,zr,cpu,base + offsetof(X87State,tags),2);
        }
    }

    void instruction(const Decoded& d, FlagsMode fmode) {
        current_rip = d.rip;
        switch (d.op) {
        case Op::Nop: break;
        case Op::X87:
            ymm_hi_zero = 0;
            floating_stack(d);
            break;
        case Op::Simd: {
            if (vector_gather(d)) {
                flush_all_gprs(true);
                gather(d);
                ymm_hi_zero &= ~static_cast<std::uint16_t>((1u << d.dst.reg) | (1u << d.vvvv));
                break;
            }
            if (!d.enters_mmx() && is_pure_vector_move(d)) {
                if (d.src.kind == Kind::Mem && d.dst.kind == Kind::Xmm) {
                    const bool zero_hi = d.vex && d.vector_bits == 128 &&
                                         !(ymm_hi_zero & (1u << d.dst.reg));
                    flat_vector_access(d, d.src, true, d.dst.reg, zero_hi);
                    if (d.vector_bits == 256)
                        ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << d.dst.reg);
                    else if (d.vex)
                        ymm_hi_zero |= static_cast<std::uint16_t>(1u << d.dst.reg);
                    break;
                }
                if (d.dst.kind == Kind::Mem && d.src.kind == Kind::Xmm) {
                    flat_vector_access(d, d.dst, true, d.src.reg, false);
                    break;
                }
            }
            const bool pstr = d.simd_map == 3 && d.variant >= 0x6660 && d.variant <= 0x6663;
            if (d.enters_mmx()) {
                flush_all_gprs(true);
                mmx_wait();
            } else {
                if (d.src.kind == Kind::Reg) flush_gpr(d.src.reg, false);
                if (d.dst.kind == Kind::Reg) flush_gpr(d.dst.reg, false);
                if (pstr) {
                    flush_gpr(Rax, false);
                    flush_gpr(Rdx, false);
                    flush_gpr(Rcx, false);
                }
            }
            if (d.src.kind == Kind::Mem) vector_memory_access(d, d.src);
            if (neon_fp(d)) {
                imm(9, d.rip);
                store(9, cpu, rip_at);
                if (d.dst.kind == Kind::Mem) {
                    address(d,d.dst,1);
                    store(1,frame,offsetof(Frame,vector_scratch));
                }
                before_mem_call(); // fp_status is a C call that clobbers x4..x7
                emit_neon_fp(*this, d, cpu, frame);
                check();
                if (d.dst.kind == Kind::Xmm) {
                    if (d.vector_bits == 256)
                        ymm_hi_zero &= ~static_cast<std::uint16_t>(1u << d.dst.reg);
                    else if (d.vex)
                        ymm_hi_zero |= static_cast<std::uint16_t>(1u << d.dst.reg);
                }
            } else {
                nzcv = Nzcv::None;
                emit_neon(*this, d, cpu, frame, ymm_hi_zero);
                if (d.dst.kind == Kind::Mem) vector_memory_access(d, d.dst);
            }
            if (d.enters_mmx()) {
                flush_all_gprs(true);
                mmx_commit(d);
            } else {
                if (d.dst.kind == Kind::Reg) invalidate_gpr(d.dst.reg);
                if (pstr && (d.variant & 1)) invalidate_gpr(Rcx);
            }
            break;
        }
        case Op::Mov:
            if (d.dst.kind == Kind::Reg && d.src.kind == Kind::Reg) {
                const U src_r = read_gpr_reg(d.src.reg, result);
                if (d.src.width < 32) {
                    extract(result, src_r, d.src.width, d.src.high ? 8 : 0);
                    write_gpr(d.dst.reg, d.dst.width, d.dst.high, result);
                } else {
                    write_gpr(d.dst.reg, d.dst.width, false, src_r);
                }
                break;
            }
            if (d.dst.kind == Kind::Reg && d.src.kind == Kind::Imm) {
                if (!d.src.imm) {
                    write_gpr(d.dst.reg, d.dst.width, d.dst.high, zr);
                } else {
                    imm(result, d.src.imm);
                    write_gpr(d.dst.reg, d.dst.width, d.dst.high, result);
                }
                break;
            }
            get(d, d.src, result);
            put(d, result);
            break;
        case Op::Movzx: case Op::Movsx: case Op::Cbw: case Op::Xlat:
            get(d, d.src, result);
            if (d.op == Op::Movsx || d.op == Op::Cbw)
                extract(result, result, d.src.width, 0, true);
            put(d, result);
            break;
        case Op::Rcl: case Op::Rcr:
            get(d,d.dst,lhs,true);
            get(d,d.src,rhs);
            nzcv = Nzcv::None;
            rotate_carry(d);
            put(d,result);
            if (fmode != FlagsMode::Dead) store(aux,cpu,flags_at);
            break;
        case Op::Shld: case Op::Shrd:
            get(d,d.dst,lhs,true);
            get(d,d.aux,rhs);
            get(d,d.src,aux);
            nzcv = Nzcv::None;
            double_shift(d);
            put(d,result);
            if (fmode != FlagsMode::Dead) {
                const bool left = d.op == Op::Shld;
                update_flags(left ? Op::Shl : Op::Shr,d.dst.width,lhs,rhs,result);
                if (d.dst.width == 16) {
                    emit(0xf10046df); // CMP x22,#17
                    nzcv = Nzcv::None;
                    const auto done = mark();
                    emit(0x54000003); // B.LO
                    if (left) {
                        imm(9,32);
                        rr(0x4b000000,9,9,rhs);
                    } else offset(9,rhs,-1);
                    rr(0x1ac02400,9,aux,9);
                    load(10,cpu,flags_at);
                    insert(10,9,1,0);
                    store(10,cpu,flags_at);
                    fix19(done,mark());
                }
            }
            break;
        case Op::Xchg: case Op::Xadd: case Op::Cmpxchg: exchange(d); break;
        case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc: bit_operation(d); break;
        case Op::CmpxchgPair: exchange_pair(d); break;
        case Op::Lar: case Op::Lsl: case Op::Verr: case Op::Verw:
            get(d,d.src,rhs);
            flush_all_gprs(true);
            nzcv = Nzcv::None;
            descriptor_query(d);
            break;
        case Op::Cpuid:
            flush_all_gprs(true);
            nzcv = Nzcv::None;
            cpuid();
            break;
        case Op::Rdpid:
            mem(0xb9400000,result,cpu,offsetof(Cpu,tsc_aux),4);
            put(d,result);
            break;
        case Op::Rdtsc: case Op::Rdtscp:
            flush_all_gprs(true);
            if (d.op == Op::Rdtscp) {
                emit(0xd503399f); // DSB ISHLD
                mem(0xb9400000,result,cpu,offsetof(Cpu,tsc_aux),4);
                store(result,cpu,reg(Rcx));
            }
            helper(offsetof(Frame,timestamp));
            extract(1,0,32,32);
            mov(0,0,false);
            store(0,cpu,reg(Rax));
            store(1,cpu,reg(Rdx));
            break;
        case Op::Clflush:
            address(d,d.src,1);
            before_mem_call();
            mov(0,frame);
            helper(offsetof(Frame,flush));
            check();
            break;
        case Op::Cwd:
            get(d,d.src,result);
            extract(result,result,1,d.src.width-1,true);
            put(d,result);
            break;
        case Op::Adcx: case Op::Adox: case Op::Andn: case Op::Bextr: case Op::Blsi:
        case Op::Blsmsk: case Op::Blsr: case Op::Bzhi: case Op::Mulx: case Op::Pdep:
        case Op::Pext: case Op::Rorx: case Op::Sarx: case Op::Shlx: case Op::Shrx:
            get(d,d.src,rhs);
            if (d.op == Op::Adcx || d.op == Op::Adox) get(d,d.dst,lhs);
            else if (d.aux.kind != Kind::None && d.op != Op::Mulx) get(d,d.aux,lhs);
            if (d.op == Op::Mulx) flush_all_gprs(true);
            nzcv = Nzcv::None;
            bit_manipulation(d);
            put(d,result);
            break;
        case Op::Crc32: {
            get(d,d.dst,lhs);
            get(d,d.src,rhs);
            const U size = std::countr_zero(d.src.width) - 3;
            rr(0x1ac05000 | (size << 10),result,lhs,rhs,d.src.width == 64);
            put(d,result);
            break;
        }
        case Op::Movbe: case Op::Bswap:
            get(d,d.op == Op::Movbe ? d.src : d.dst,rhs);
            emit(d.dst.width == 64 ? 0xdac00ed7 : d.dst.width == 32 ?
                 0x5ac00ad7 : 0x5ac006d7);
            put(d,result);
            break;
        case Op::Bsr: case Op::Bsf: case Op::Lzcnt: case Op::Tzcnt: case Op::Popcnt:
            get(d,d.src,rhs);
            flush_all_gprs(true);
            nzcv = Nzcv::None;
            scan(d);
            break;
        case Op::Imul: case Op::Mul:
            if (d.dst.kind != Kind::None) alu(d, fmode);
            else {
                get(d,d.src,rhs);
                flush_all_gprs(true);
                nzcv = Nzcv::None;
                wide_product(d);
            }
            break;
        case Op::Div: case Op::Idiv:
            imm(9, d.rip);
            store(9, cpu, rip_at);
            get(d,d.src,rhs);
            flush_all_gprs(true);
            nzcv = Nzcv::None;
            division(d);
            check();
            break;
        case Op::Clc: case Op::Stc: case Op::Cmc: case Op::Lahf: case Op::Sahf:
            if (d.op == Op::Lahf || d.op == Op::Sahf) flush_all_gprs(true);
            nzcv = Nzcv::None;
            status_transfer(d);
            break;
        case Op::Fence: emit(0xd5033bbf); break;
        case Op::Int3: case Op::Ud2: case Op::Privileged: case Op::FastFail:
            raise(d.op == Op::Int3 ? 0x80000003 : d.op == Op::Ud2 ? 0xc000001d :
                  d.op == Op::Privileged ? 0xc0000096 : 0xc0000409);
            break;
        case Op::Cld: case Op::Std:
            load(9,cpu,flags_at);
            imm(10,d.op == Op::Std);
            insert(9,10,1,10);
            store(9,cpu,flags_at);
            break;
        case Op::Movs: case Op::Stos: case Op::Lods: case Op::Cmps: case Op::Scas:
            string_operation(d);
            break;
        case Op::Lea:
            address(d, d.src, result);
            put(d, result);
            break;
        case Op::Setcc: {
            const auto cond = test_condition(d.cc);
            emit(0x9a9f07e0 | ((cond ^ 1) << 12) | result); // CSET
            put(d, result);
            break;
        }
        case Op::Cmov:
            get(d, d.dst, lhs);
            // Even a false CMOV must fault on an unreadable source.
            get(d, d.src, rhs);
            select(result,rhs,lhs,test_condition(d.cc));
            put(d, result);
            break;
        case Op::Jcc: case Op::Loop: case Op::Jcxz:
            conditional_branch(d);
            break;
        case Op::Jmp: case Op::Call:
            if (d.dst.kind == Kind::Imm && !canonical_address(d.dst.imm)) {
                raise(0xc0000005);
                break;
            }
            get(d, d.dst, lhs);
            if (d.dst.kind != Kind::Imm) check_target(lhs);
            if (d.op == Op::Call) {
                imm(rhs, d.next);
                push(rhs, 8);
            }
            if (!site_exit) store(lhs, cpu, rip_at);
            break;
        case Op::Ret:
            pop(result, 8, d.src.imm, Rsp, true);
            store(result, cpu, rip_at);
            break;
        case Op::Push:
            get(d, d.dst, lhs);
            push(lhs, d.dst.width / 8);
            break;
        case Op::Pushf:
            load(lhs,cpu,flags_at);
            imm(9,0xfcffff);
            rr(0x0a000000,lhs,lhs,9);
            push(lhs,d.dst.width / 8);
            break;
        case Op::Popf:
            pop(result,d.dst.width / 8,0);
            nzcv = Nzcv::None;
            status_transfer(d);
            store(zr, chain_state, 0);
            break;
        case Op::Enter: enter(d); break;
        case Op::Leave:
            pop(result,d.dst.width / 8,0,Rbp);
            put(d,result);
            break;
        case Op::Pop:
            if (d.dst.kind == Kind::Mem) {
                const auto bytes = d.dst.width / 8;
                read_gpr(Rsp, aux);
                mov(1,aux);
                read_memory(result,bytes);
                auto target = d;
                if (target.dst.mem.base == Rsp) target.dst.mem.disp += bytes;
                put(target,result);
                offset(aux,aux,bytes);
                write_gpr(Rsp, 64, false, aux);
            } else {
                pop(result,d.dst.width / 8,0);
                put(d,result);
            }
            break;
        default: alu(d, fmode); break;
        }
    }

    void plan_flags(std::span<const Decoded> block) {
        planned_modes.assign(block.size(), FlagsMode::Materialize);
        auto& modes = planned_modes;
        for (std::size_t i = 0; i < block.size(); ++i) {
            const auto& d = block[i];
            if (!need_flags(block.subspan(i + 1))) {
                modes[i] = FlagsMode::Dead;
                continue;
            }
            // Check if a flag producer is consumed ONLY via direct NZCV
            // (Setcc/Cmov) and then killed by a full flag writer before any fault/exit.
            const Nzcv kind = nzcv_for(d.op);
            if (kind != Nzcv::None && !d.lock &&
                (d.dst.width == 8 || d.dst.width == 16 || d.dst.width == 32 || d.dst.width == 64)) {
                bool nzcv_ok = true;
                bool killed = false;
                for (std::size_t j = i + 1; j < block.size(); ++j) {
                    const auto& u = block[j];
                    if (preserves_nzcv_and_no_call(u)) continue;
                    if (!may_fault(u) && !u.lock && (u.op == Op::Setcc || u.op == Op::Cmov) &&
                        map_nzcv_cc(kind, u.cc) >= 0)
                        continue;
                    if (!may_fault(u) && defines_status(u.op)) { killed = true; break; }
                    nzcv_ok = false;
                    break;
                }
                if (nzcv_ok && killed) {
                    modes[i] = FlagsMode::NzcvOnly;
                    continue;
                }
            }
            // Check if this is the final full status writer and can be deferred
            // to ChainState ([x28]) across the block exit.
            if (defines_status(d.op) && !d.lock &&
                (d.dst.width == 8 || d.dst.width == 16 || d.dst.width == 32 || d.dst.width == 64)) {
                bool defer_ok = true;
                for (std::size_t j = i + 1; j < block.size(); ++j) {
                    const auto& u = block[j];
                    if (preserves_nzcv_and_no_call(u)) continue;
                    if (!may_fault(u) && !u.lock &&
                        (u.op == Op::Jcc || u.op == Op::Setcc || u.op == Op::Cmov) &&
                        map_nzcv_cc(kind, u.cc) >= 0)
                        continue;
                    defer_ok = false;
                    break;
                }
                if (defer_ok) {
                    modes[i] = FlagsMode::Defer;
                    has_deferred_final = true;
                    deferred_op = d.op;
                    deferred_bits = d.dst.width;
                }
            }
        }
    }

    // See direct_entry_words. x0 is the retired count of the previous block
    // and x30 returns to the dispatcher. All checks merge into one branch.
    void emit_direct_entry(std::size_t length) {
        const auto start = mark();
        if (needs_rflags) {
            load(14, chain_state, offsetof(ChainState, flag_tag));
            ldp(9, 10, chain_state, offsetof(ChainContext, remaining));
        } else {
            for (std::size_t i = 0; i < direct_entry_padding; ++i) emit(a64::nop);
        }
        if (mark() - start != direct_index_word) throw std::logic_error("direct entry layout");
        emit(0xd280000d); // movz x13, #index
        if (!needs_rflags) ldp(9, 10, chain_state, offsetof(ChainContext, remaining));
        ldp(11, 12, chain_state, offsetof(ChainContext, rev));
        static_assert(offsetof(ChainContext, direct_revisions) == offsetof(ChainContext, rev) + 8);
        load(11, 11, 0);                                        // a plain load, as in the dispatcher
        ldr_index(12, 12, 13);
        rr(0x4b000000, 9, 9, 0);                                // sub x9, x9, x0
        sub_imm(10, 10, 1);
        sub_imm(zr, 9, static_cast<U>(length), true, true);     // cmp remaining, #length
        ccmp_imm(10, 0, 4, 2);                                  // hs: NE if hops are left
        ccmp(11, 12, 0, 1);                                     // ne: EQ if still validated
        if (needs_rflags) ccmp_imm(14, 0, 0, 0);                // eq: EQ if no deferred flags
        direct_miss = mark();
        emit(0x54000001);                                       // b.ne direct_miss
        stp(9, 10, chain_state, offsetof(ChainContext, remaining));
        if (mark() - start != direct_entry_words) throw std::logic_error("direct entry layout");
    }

    void store_rip(Va pc) {
        imm(9, pc);
        store(9, cpu, rip_at);
    }

    // Leave to constant targets. Guest registers are flushed, x0 and x30 are
    // set, and nothing below changes NZCV before the branch that tests it.
    void emit_direct_exit(const Decoded& d) {
        const auto offset_of = [](std::size_t word) {           // the chain marker is not published
            return static_cast<std::uint32_t>((word - 1) * sizeof(U));
        };
        if (d.op == Op::Jmp) {
            exits.push_back({d.dst.imm, offset_of(mark()), offset_of(mark() + 1), false});
            emit(a64::nop);
            store_rip(d.dst.imm);
            ret();
            return;
        }
        const U taken = test_condition(d.cc);
        const auto branch_at = mark();
        emit(0x54000000 | taken);                               // b.taken
        exits.push_back({d.next, offset_of(mark()), offset_of(mark() + 1), false});
        emit(a64::nop);
        store_rip(d.next);
        ret();
        fix19(branch_at, mark());
        exits.push_back({d.dst.imm, offset_of(branch_at), offset_of(mark()), true});
        emit(a64::nop);
        store_rip(d.dst.imm);
        ret();
    }

    // Look up the canonical target in lhs and enter it directly. Each site has
    // its own indirect branch and so its own prediction. The direct entry
    // checks the revision, the budget and the flags. Every linkable block has
    // one, at a fixed distance before the entry in its link.
    void emit_site_lookup() {
        rr(0x4a400000 | (11u << 10), 12, lhs, lhs);             // eor x12, x21, x21, lsr #11
        and_mask(12, 12, static_cast<U>(fast_table_bits));
        load(13, chain_state, offsetof(ChainContext, table));
        add(13, 13, 12, 5);
        ldp(14, 16, 13, offsetof(FastLink, pc));
        load(12, chain_state, offsetof(ChainContext, service_limit));
        rr(0x6b000000, zr, lhs, 12);                            // cmp target, service_limit
        ccmp(14, lhs, 0, 3);                                    // lo: EQ if the slot has this target
        const auto miss = mark();
        emit(0x54000001);                                       // b.ne miss
        mem(0xb9400000, 15, 13, offsetof(FastLink, flags), 4);
        static_assert(link_guest_code == 2);
        const auto other_kind = mark();
        emit((guest_code ? 0x36080000u : 0x37080000u) | 15);    // tbz/tbnz w15, #1, miss
        sub_imm(16, 16, static_cast<U>(direct_entry_words * sizeof(U)));
        br(16);
        fix19(miss, mark());
        fix14(other_kind, mark());
        store(lhs, cpu, rip_at);
        ret();
    }

public:
    struct LongBlock {};
    void compile(std::span<const Decoded> block, bool linked, bool ordered, bool guest) {
        guest_code = guest;
        bool allow_leaf = true;
        bool use_islands = false;
        for (;;) {
            reset(ordered);
            try {
                if (compile_body(block, linked, allow_leaf, use_islands)) return;
                allow_leaf = false;
            } catch (const LongBlock&) {
                if (use_islands) throw;
                use_islands = true;
            }
        }
    }

    bool compile_body(std::span<const Decoded> block, bool linked, bool allow_leaf, bool use_islands) {
        islands = use_islands;
        needs_rflags = block_needs_rflags(block);
        plan_flags(block);
        is_leaf = allow_leaf;
        for (std::size_t i = 0; i < block.size(); ++i) {
            if (can_call_helper(block[i], planned_modes[i])) { is_leaf = false; break; }
        }
        init_reg_cache(block);

        const auto& last = block.back();
        if (linked) {
            const auto& options = link_options();
            const bool constant = last.dst.kind == Kind::Imm;
            direct_exit = options.direct && constant && canonical_address(last.dst.imm) &&
                (last.op == Op::Jmp || last.op == Op::Jcc);
            site_exit = options.site_lookup && !constant && (last.op == Op::Jmp || last.op == Op::Call);
            // The marker is part of the serialized block. The dispatcher
            // consumes it before publishing the aligned ARM64 entry.
            emit(chain_meta_magic | (needs_rflags ? chain_meta_needs_rflags : 0u) | options.meta());
            if (options.meta()) emit_direct_entry(block.size());
        } else {
            // Standalone calls need an AAPCS64 frame, including a private
            // ChainState for a final deferred status computation.
            emit(0xa9b77bfdu);    // 0: stp x29,x30,[sp,#-144]!
            emit(0x910003fd);            // 1: mov x29,sp
            stp(19, 20, 31, 16);         // 2
            stp(21, 22, 31, 32);         // 3
            stp(23, 24, 31, 48);         // 4
            stp(25, 26, 31, 64);         // 5
            stp(27, 28, 31, 80);         // 6
            add_imm(chain_state, 31, 96);// 7: add x28, sp, #96
            store(zr, chain_state, 0);   // 8: local ChainState.flag_tag = 0
            mov(cpu, 0);                 // 9
            mov(frame, 1);               // 10
            adr(30, 8);                  // 11: adr x30, wrapper_epilogue (at word 13)
            const auto to_body = mark(); // 12: b chain_body (patched below)
            emit(0x14000000);

            // Word 13: wrapper_epilogue
            if (has_deferred_final) {
                load(9, chain_state, 0);
                const auto skip_mat = mark();
                emit(0xb4000009); // cbz x9, skip_mat
                mov(aux, 0);      // save retired count in x24
                load(lhs, chain_state, 8);
                ldp(rhs, result, chain_state, 16);
                inline_status(deferred_op, deferred_bits, lhs, rhs, result);
                mov(0, aux);
                fix19(skip_mat, mark());
            }
            ldp(27, 28, 31, 80);
            ldp(25, 26, 31, 64);
            ldp(23, 24, 31, 48);
            ldp(21, 22, 31, 32);
            ldp(19, 20, 31, 16);
            emit(0xa8c97bfd);            // ldp x29,x30,[sp],#144
            ret();
            fix26(to_body, mark());
        }
        // Entry with x19=Cpu*, x20=Frame*, x28=ChainState*, x30=return PC.
        if (!is_leaf) mov(saved_lr, 30);

        for (std::size_t i = 0; i < block.size(); ++i) {
            if (!direct_exit || i + 1 < block.size()) instruction(block[i], planned_modes[i]);
            ++retired;
        }
        // A new lowering may introduce a call that the prepass did not
        // predict. Re-emit with x25 reserved for LR before publishing it.
        if (is_leaf && calls_helper) return false;
        flush_all_gprs(false);
        if (!branch(last.op)) store_rip(last.next);
        imm(0, retired);
        if (!is_leaf) mov(30, saved_lr);
        if (direct_exit) emit_direct_exit(last);
        else if (site_exit) emit_site_lookup();
        else ret();
        if (direct_miss) {
            fix19(direct_miss, mark());
            store_rip(block.front().rip);
            ret();
        }

        emit_slow_sites();
        emit_vec_slow_sites();

        // Cold fault stubs (after RET — never fetched unless a memory access faults).
        if (!fault_sites.empty()) {
            const Va base_rip = block.front().rip;
            bool use_base_rel = true;
            for (const auto& site : fault_sites) {
                if (site.rip < base_rip || (site.rip - base_rip) >= 65536u) {
                    use_base_rel = false;
                }
                bool found = false;
                for (const auto& prev : emitted_stubs) {
                    if (prev.rip == site.rip && prev.retired == site.retired && prev.dirty == site.dirty) {
                        found = true;
                        break;
                    }
                }
                if (!found) emitted_stubs.push_back({site.rip, site.retired, site.dirty, 0, 0});
            }

            if (emitted_stubs.size() == 1) {
                auto& u = emitted_stubs[0];
                u.target = mark();
                emit_dirty_stores(u.dirty);
                imm(9, u.rip);
                store(9, cpu, rip_at);
                imm(0, u.retired);
                if (!is_leaf) mov(30, saved_lr);
                ret();
            } else {
                for (std::size_t idx = 0; idx < emitted_stubs.size(); ++idx) {
                    auto& u = emitted_stubs[idx];
                    u.target = mark();
                    emit_dirty_stores(u.dirty);
                    imm(9, use_base_rel ? (u.rip - base_rip) : u.rip);
                    imm(0, u.retired);
                    if (idx + 1 < emitted_stubs.size()) {
                        u.epilogue_branch = mark();
                        emit(0x14000000u); // b fault_epilogue
                    }
                }
                const auto epilogue = mark();
                for (const auto& u : emitted_stubs) {
                    if (u.epilogue_branch) fix26(u.epilogue_branch, epilogue);
                }
                if (use_base_rel) {
                    imm(10, base_rip);
                    add(9, 10, 9);
                }
                store(9, cpu, rip_at);
                if (!is_leaf) mov(30, saved_lr);
                ret();
            }

            for (const auto& site : fault_sites) {
                for (const auto& u : emitted_stubs) {
                    if (u.rip == site.rip && u.retired == site.retired && u.dirty == site.dirty) {
                        fix19(site.branch_at, u.target);
                        break;
                    }
                }
            }
        }
        words[0] |= static_cast<U>(exits.size()) << chain_meta_exit_shift; // none unless linked
        for (const auto& exit : exits) {
            emit(static_cast<U>(exit.target));
            emit(static_cast<U>(exit.target >> 32));
            emit(exit.offset | (exit.conditional ? 1u : 0u));
            emit(exit.fallback_offset);
        }
        return true;
    }
};

} // namespace

const X87Entry* x87_entries() noexcept {
    static constexpr auto table = make_x87_entries(std::make_index_sequence<x87::count>{});
    return table.data();
}

const LinkOptions& link_options() noexcept {
    static const LinkOptions options = [] {
        LinkOptions o;
        const char* v = std::getenv("TRANSMUTE_WIN64_OPT");
        for (std::string_view rest = v ? v : ""; !rest.empty();) {
            const auto token = rest.substr(0, rest.find(','));
            if (token == "nodirect") o.direct = false;
            else if (token == "nositeic") o.site_lookup = false;
            rest.remove_prefix(std::min(token.size() + 1, rest.size()));
        }
        return o;
    }();
    return options;
}

bool has_chain_meta(std::span<const std::uint32_t> words) noexcept {
    return words.size() > 1 && (words.front() & 0xffff0000u) == chain_meta_magic;
}

LinkedBlock linked_block(std::span<const std::uint32_t> words) {
    const auto meta = words.front();
    LinkedBlock b;
    b.needs_rflags = (meta & chain_meta_needs_rflags) != 0;
    b.direct_entry = (meta & chain_meta_options) != 0;
    b.exit_count = (meta >> chain_meta_exit_shift) & 3;
    const auto tail = words.last(4 * b.exit_count);
    b.code = words.subspan(1, words.size() - 1 - tail.size());
    for (unsigned i = 0; i < b.exit_count; ++i) {
        const auto w = tail.subspan(4 * i, 4);
        b.exits[i] = {w[0] | (Va{w[1]} << 32), w[2] & ~3u, w[3], (w[2] & 1) != 0};
    }
    return b;
}

bool matches_link_options(std::span<const std::uint32_t> words) noexcept {
    return !has_chain_meta(words) || (words.front() & chain_meta_options) == link_options().meta();
}

bool supported(const Decoded& d) {
    if (d.lock && d.dst.kind != Kind::Mem) return false;
    if (d.op == Op::Simd) return vector_gather(d) || neon_supported(d) || neon_fp(d);
    if (d.op == Op::X87) return d.variant < x87::count;
    switch (d.op) {
    case Op::Nop: case Op::Mov: case Op::Movzx: case Op::Movsx: case Op::Cbw: case Op::Lea:
    case Op::Add: case Op::Sub: case Op::Adc: case Op::Sbb: case Op::Cmp: case Op::Test:
    case Op::And: case Op::Or: case Op::Xor: case Op::Not: case Op::Neg: case Op::Inc: case Op::Dec:
    case Op::Shl: case Op::Shr: case Op::Sar: case Op::Push:
    case Op::Call: case Op::Ret: case Op::Jmp: case Op::Jcc: case Op::Setcc: case Op::Cmov:
        return true;
    case Op::Lar: case Op::Lsl: case Op::Verr: case Op::Verw:
    case Op::Xchg: case Op::Xadd: case Op::Cmpxchg: case Op::Cpuid:
    case Op::CmpxchgPair: case Op::Rdtsc: case Op::Rdtscp: case Op::Rdpid: case Op::Clflush:
#if defined(__ARM_FEATURE_CRC32)
    case Op::Crc32:
#endif
    case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc:
    case Op::Movbe: case Op::Adcx: case Op::Adox: case Op::Andn: case Op::Bextr: case Op::Blsi:
    case Op::Blsmsk: case Op::Blsr: case Op::Bzhi: case Op::Mulx: case Op::Pdep:
    case Op::Pext: case Op::Rorx: case Op::Sarx: case Op::Shlx: case Op::Shrx:
    case Op::Imul: case Op::Mul: case Op::Div: case Op::Idiv: case Op::Cwd: case Op::Bswap:
    case Op::Bsr: case Op::Bsf: case Op::Tzcnt: case Op::Lzcnt: case Op::Popcnt:
    case Op::Movs: case Op::Lods: case Op::Stos: case Op::Cmps: case Op::Scas: case Op::Cld: case Op::Std:
        return true;
    case Op::Pop: case Op::Enter: case Op::Leave: case Op::Pushf: case Op::Popf: case Op::Xlat:
    case Op::Clc: case Op::Stc: case Op::Cmc: case Op::Lahf: case Op::Sahf:
    case Op::Loop: case Op::Jcxz: case Op::Fence: case Op::Int3: case Op::Ud2:
    case Op::Privileged: case Op::FastFail:
    case Op::Rol: case Op::Ror: case Op::Rcl: case Op::Rcr: case Op::Shld: case Op::Shrd:
        return true;
    default: return false;
    }
}

bool ends_block(const Decoded& d) { return ends_block(d,false); }

bool ends_block(const Decoded& d, bool private_rx) {
    if (branch(d.op) || d.op == Op::Clflush || d.op == Op::Popf) return true;
    if (private_rx) return false;
    return d.op == Op::Push || d.op == Op::Pushf ||
        d.op == Op::Enter ||
        (d.dst.kind == Kind::Mem && d.op != Op::Cmp && d.op != Op::Test);
}

void lower_into(std::span<const Decoded> block, std::vector<std::uint32_t>& out,
                bool linked, bool ordered, bool guest) {
    if (block.empty()) throw std::logic_error("empty translation");
    // Fast FP loops read guest memory directly with plain loads.
    if (!ordered) {
        if (auto loop = lower_loop(block); !loop.empty()) {
            out = std::move(loop);
            return;
        }
    }
    thread_local Emitter emitter;
    emitter.compile(block, linked, ordered, guest);
    out.assign(emitter.words.begin(), emitter.words.end());
}

std::vector<std::uint32_t> lower(std::span<const Decoded> block, bool linked, bool ordered, bool guest) {
    std::vector<std::uint32_t> out;
    lower_into(block, out, linked, ordered, guest);
    return out;
}

} // namespace transmute::win64::jit
