#include "fx/translator/region_plan.hpp"

#include "fx/runtime/runtime.hpp"          // kFastLookupBits (cache fingerprint)
#include "fx/translator/core_isel.hpp"   // codegen_p2_knob_bits (fingerprint, flags at BR)
#include "fx/translator/region_emitter.hpp"   // dispatch_policy (fingerprint)

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <stdexcept>

extern "C" bool fx_runtime_dispatch_stubs() noexcept;   // false without the runtime (region_emitter.cpp)

namespace transmute::fx {

namespace {
constexpr unsigned kMaxFamilies = 32;
FamilyEmitter g_families[kMaxFamilies];
std::atomic<unsigned> g_family_count{0};
std::mutex g_family_mutex;
} // namespace

void register_family_emitter(const FamilyEmitter& family) {
    std::lock_guard lock(g_family_mutex);
    const auto n = g_family_count.load(std::memory_order_relaxed);
    for (unsigned i = 0; i < n; ++i)
        if (g_families[i].emit == family.emit) return;   // idempotent
    if (n >= kMaxFamilies) throw std::logic_error("too many instruction families");
    g_families[n] = family;
    g_family_count.store(n + 1, std::memory_order_release);
}

std::uint64_t translator_family_fingerprint() {
    const auto n = g_family_count.load(std::memory_order_acquire);
    std::uint64_t h = 0xcbf29ce484222325ULL;
    const auto mix = [&](unsigned char c) { h = (h ^ c) * 0x100000001b3ULL; };
    for (unsigned i = 0; i < n; ++i) {
        for (const char* p = g_families[i].name ? g_families[i].name : ""; *p; ++p) mix(static_cast<unsigned char>(*p));
        mix(0);
    }
    mix(static_cast<unsigned char>(n));
    if (const auto knobs = core::codegen_knob_bits(); knobs != 0) {   // debugging knobs change the code
        mix(0xff);
        mix(static_cast<unsigned char>(knobs));
        mix(static_cast<unsigned char>(knobs >> 8));
        if (knobs >> 16) mix(static_cast<unsigned char>(knobs >> 16));
        if (knobs >> 24) mix(static_cast<unsigned char>(knobs >> 24));
    }
    {   // the cross-region register convention (translator.hpp)
        const auto& conv = translator_register_convention();
        mix(0xfd);
        for (unsigned b = 0; b < 32; b += 8) mix(static_cast<unsigned char>(conv.guest_mask >> b));
        for (unsigned g = 0; g < 32; ++g)
            if ((conv.guest_mask >> g) & 1u) mix(static_cast<unsigned char>(conv.host[g]));
        for (unsigned v = 0; v < 32; ++v)
            if ((conv.vector_mask >> v) & 1u) {
                mix(static_cast<unsigned char>(0x80u | v));
                mix(static_cast<unsigned char>(conv.vector_host[v]));
            }
    }
    if (const auto layout = core::codegen_layout_bits(); layout != 0) {
        mix(0xfc);   // code layout knobs (all 32 bits)
        for (unsigned b = 0; b < 32; b += 8) mix(static_cast<unsigned char>(layout >> b));
    }
    if (const auto p2 = core::codegen_p2_knob_bits(); p2 != 0) {
        mix(0xfa);   // core_isel.hpp CodegenKnob (fx perf wave p2)
        mix(static_cast<unsigned char>(p2));
        if (p2 >> 8) mix(static_cast<unsigned char>(p2 >> 8));
    }
    if (const auto t2 = core::codegen_tier2_bits(); t2 != 0) {
        mix(0xfb);   // tier-2 feature knobs
        mix(static_cast<unsigned char>(t2));
    }
    if (const auto limit = core::codegen_inline_max(); limit != core::PlanOverrides::kDefaultInlineMax) {
        mix(0xfe);   // call inlining size limit
        mix(static_cast<unsigned char>(limit));
        mix(static_cast<unsigned char>(limit >> 8));
    }
    mix(0xf9);   // per-thread fast_lookup table width baked into emit_indirect_jump
    mix(static_cast<unsigned char>(kFastLookupBits));
    mix(0xf8);   // the slot mask baked into wide switches (a larger one than the runtime's reads past its shadow)
    mix(static_cast<unsigned char>(std::countr_zero(kTableShadowSlots)));
    {   // DispatchPolicy tokens (region_emitter.hpp): what differs from the defaults of this process
        const auto& policy = core::dispatch_policy();
        const bool runtime = fx_runtime_dispatch_stubs();
        const auto bits = static_cast<unsigned char>((policy.adaptive_ic ? 1u : 0u) | (policy.fuse_compare ? 0u : 2u) |
                                                     (policy.live_refill != runtime ? 4u : 0u) |
                                                     (policy.shared_tail != runtime ? 8u : 0u));
        if (bits != 0 || !policy.sites.empty()) {
            mix(0xf7);
            mix(bits);
            for (const auto& [pc, entries] : policy.sites) {   // ic<n>@<pc>
                for (unsigned b = 0; b < 64; b += 8) mix(static_cast<unsigned char>(pc >> b));
                mix(static_cast<unsigned char>(entries));
            }
        }
    }
    return h;
}

namespace core {

FamilyTable registered_families() {
    return {g_families, g_family_count.load(std::memory_order_acquire)};
}

std::int32_t Plan::find(std::uint64_t pc) const {
    if (inlined_calls != 0) {   // inlined copies interleave: segment 0 is sorted but not contiguous
        for (std::size_t i = 0; i < insts.size(); ++i)
            if (insts[i].pc == pc && insts[i].segment == 0) return static_cast<std::int32_t>(i);
        return -1;
    }
    std::size_t lo = 0, hi = insts.size();
    while (lo < hi) {
        const auto mid = (lo + hi) / 2;
        if (insts[mid].pc < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < insts.size() && insts[lo].pc == pc ? static_cast<std::int32_t>(lo) : -1;
}

namespace {

// Open-addressing set of guest pcs used during discovery (key and generation
// stamp share a slot: one cache line per probe). It starts small and doubles
// at half load: most regions hold a few dozen instructions, and a table sized
// for the largest one would miss the cache on every probe.
class PcSet {
public:
    void reset(std::size_t capacity) {
        (void)capacity;
        if (slots_.size() < kInitial) {
            slots_.assign(kInitial, Slot{});
            generation_ = 0;
        }
        size_ = kInitial;   // use the first kInitial slots; grow() widens
        mask_ = size_ - 1;
        count_ = 0;
        if (++generation_ == 0) {
            for (auto& s : slots_) s.stamp = 0;
            generation_ = 1;
        }
    }
    // Slot holding `pc`, or the empty slot where insert_at() would put it
    // (valid until the next insertion); *found tells which.
    [[nodiscard]] std::size_t find_slot(std::uint64_t pc, bool* found) const {
        auto slot = hash(pc) & mask_;
        while (slots_[slot].stamp == generation_) {
            if (slots_[slot].key == pc) {
                *found = true;
                return slot;
            }
            slot = (slot + 1) & mask_;
        }
        *found = false;
        return slot;
    }
    void insert_at(std::size_t slot, std::uint64_t pc) {
        slots_[slot].stamp = generation_;
        slots_[slot].key = pc;
        if (++count_ * 2 > size_) grow();
    }
    // Returns true if inserted (was absent).
    bool insert(std::uint64_t pc) {
        bool found;
        const auto slot = find_slot(pc, &found);
        if (found) return false;
        insert_at(slot, pc);
        return true;
    }
    [[nodiscard]] bool contains(std::uint64_t pc) const {
        bool found;
        (void)find_slot(pc, &found);
        return found;
    }

private:
    struct Slot {
        std::uint64_t key{};
        std::uint32_t stamp{};
    };
    static constexpr std::size_t kInitial = 1024;
    static std::size_t hash(std::uint64_t pc) {
        return static_cast<std::size_t>((pc >> 2) * 0x9e3779b97f4a7c15ULL >> 20);
    }
    // Rehashes the live keys into twice the slots (the generation changes, so
    // stale slots of earlier plans never count).
    void grow() {
        scratch_.clear();
        for (std::size_t i = 0; i < size_; ++i)
            if (slots_[i].stamp == generation_) scratch_.push_back(slots_[i].key);
        size_ *= 2;
        mask_ = size_ - 1;
        if (slots_.size() < size_) slots_.resize(size_, Slot{});
        if (++generation_ == 0) {
            for (auto& s : slots_) s.stamp = 0;
            generation_ = 1;
        }
        for (const auto key : scratch_) {
            auto slot = hash(key) & mask_;
            while (slots_[slot].stamp == generation_) slot = (slot + 1) & mask_;
            slots_[slot].stamp = generation_;
            slots_[slot].key = key;
        }
    }
    std::vector<Slot> slots_;
    std::vector<std::uint64_t> scratch_;
    std::size_t size_{};
    std::size_t mask_{};
    std::size_t count_{};
    std::uint32_t generation_{};
};

// Family describe() results by instruction word (describe is a pure function
// of the word; some families describe by emitting into a recording context,
// which costs far more than a lookup). Per thread, direct mapped, tagged with
// the family count (registration appends families).
struct DescribeMemo {
    std::uint32_t word;
    std::uint16_t families;   // registered_families().count + 1 (0 = empty slot)
    std::int16_t family;      // accepting family, -1 = none
    InstructionUse use;
};
constexpr unsigned kDescribeMemoSlots = 2048;

Flow flow_of(const Inst& inst) {
    switch (inst.kind) {
    case Kind::branch: return Flow::jump;
    case Kind::branch_cond: return inst.cond >= 14 ? Flow::jump : Flow::cond;
    case Kind::compare_branch:
    case Kind::test_branch: return Flow::cond;
    case Kind::branch_link:
    case Kind::branch_link_reg: return Flow::call;
    case Kind::branch_reg:
    case Kind::ret: return Flow::indirect;
    case Kind::brk:
    case Kind::hlt: return Flow::trap;
    case Kind::svc: return Flow::svc;
    case Kind::udf: return Flow::interpret;
    default: return Flow::normal;
    }
}

bool contains(const std::vector<std::uint64_t>& list, std::uint64_t pc) {
    return std::find(list.begin(), list.end(), pc) != list.end();
}

// Host registers for pins, in assignment order. The first seven are host
// callee-saved (they survive helper calls); r11 and r10 are volatile: the
// emitter saves and reloads them around helper calls, and a region whose
// family instructions run out of scratch registers is retranslated without
// them (PlanOverrides::no_extra_pins).
constexpr std::uint8_t kPinHosts[] = {3 /*rbx*/, 6 /*rsi*/, 7 /*rdi*/, 14 /*r14*/, 12 /*r12*/, 13 /*r13*/, 5 /*rbp*/,
                                      11 /*r11*/, 10 /*r10*/};
constexpr unsigned kCalleeSavedPins = 7;

// ---- jump tables ---------------------------------------------------------------
// MSVC ARM64 switch lowering (JumpTable in region_plan.hpp):
//   [cmp wI, #n; b.hi default | uxtb wI, ...]  ...
//   adr xT, table;  ldr{sw,sb,sh,b,h} xO, [xT, wI, uxtw #size]
//   [adr xB, base]; add xN, xB|xT, xO, lsl #s;  br xN
// LLVM's lowering (AArch64AsmPrinter::LowerJumpTableDest; clang, Mach-O):
//   [cmp wI, #n; b.hi default]  ...  [adrp xT, table; add xT, xT, :lo12:table]
//   adr xB, base;  ldr{b,h,sw} wO, [xT, xI{, lsl #size}];  add xN, xB, xO, lsl #2;  br xN
// where the table address is often set up before a loop (out of the
// straight-line window: a further backward scan finds it) and xI may be
// reused between the load and the BR. Those dispatch on the target
// (JumpTable::by_target).
// Found by a backward linear scan from the BR (straight-line code only). The
// result is a hint: the emitter checks the computed target against each
// entry at run time, so a wrong match or bound only costs speed.
constexpr unsigned kTableScan = 16;        // instructions scanned back from the BR
constexpr unsigned kTableBoundScan = 16;   // further back from the first ADR for the bound
constexpr unsigned kTableFarScan = 256;    // further back for a table address set up before the window
constexpr unsigned kMaxTableEntries = 1024;
// by_target tables: the dense host table covers the case pcs' span (4 bytes per guest instruction).
constexpr std::uint64_t kMaxTargetSpan = 4u * 4096u;
constexpr std::uint64_t kInlineCaseSpan = 1024;
constexpr unsigned kMaxWideCaseExits = 64;
// Largest function, in instructions, that becomes one region for its switch
// (Plan::whole_switch). CPython 3.11's eval loop has 7,167.
constexpr std::uint64_t kMaxWholeSwitch = 8192;

struct TableMatch {
    std::uint8_t index_reg;
    std::uint64_t table, base;
    unsigned size;       // log2 entry bytes
    bool sign;           // entries are sign-extended
    bool sign32;         // ... to 32 bits (W destination), then zero-extended
    unsigned shift;      // target = base + (entry << shift)
    unsigned count;
    bool by_target;      // the index is not usable at the BR: dispatch on the target
    bool absolute;       // 8-byte entries holding the targets themselves (label tables)
    bool straight_bound; // immutable image code + ADR/ADRP table/base + straight-line bound
    bool need_zext32;    // 64-bit table index load guarded by 32-bit CMP: require ext_zero32
    std::int8_t table_reg{-1};   // >= 0: hoisted table address reg guarded against `table`
    std::uint64_t bound_pc;
    const char* fail;    // diagnostics: the step that did not match
    bool index_live;     // the index register is not written from the load to the BR
    bool byte_index;     // the index register holds a byte offset (8 * entry)
    bool compared;       // the bound is a cmp + b.hi/b.hs (not the index's own range)
};

// Straight-line instruction at `pc` for table/bound/shadow scans: core
// instructions (including NOP/BTI), or a family-described non-branch
// instruction (FP/SIMD/atomic) with its GPR write mask and flag effect.
bool decode_scan_at(const CodeSource& code, std::uint64_t pc, Inst& out, std::uint32_t& fam_write,
                    bool& fam_writes_flags) {
    fam_write = 0;
    fam_writes_flags = false;
    std::uint32_t word = 0;
    if (!code.read(pc, word)) return false;
    decode(word, pc, out);
    if (out.kind == Kind::unknown && (word == 0xd503201fu || (word & 0xffffff3fu) == 0xd503241fu))
        out.kind = Kind::nop;
    if (out.kind != Kind::unknown) return true;
    const auto families = registered_families();
    for (unsigned f = 0; f < families.count; ++f) {
        if (!families.families[f].describe) continue;
        InstructionUse u{};
        if (families.families[f].describe(word, u)) {
            fam_write = u.gpr_write;
            fam_writes_flags = u.writes_flags;
            return true;
        }
    }
    return false;
}

bool writes_reg(const Inst& d, unsigned r) { return ((usage(d).write >> r) & 1u) != 0; }
bool writes_scan(const Inst& d, std::uint32_t fam_write, unsigned r) {
    return d.kind == Kind::unknown ? (((fam_write >> r) & 1u) != 0) : writes_reg(d, r);
}
bool is_branch(const Inst& d) { return d.kind != Kind::unknown && flow_of(d) != Flow::normal; }

// Value of an ADR / ADRP+ADD writing xR at `j` (insts[lo..j]), else false.
bool adr_value(const Inst* insts, const std::uint32_t* fam_writes, int lo, int j, unsigned r, std::uint64_t& value) {
    const auto& d = insts[j];
    if (d.kind == Kind::adr && d.rd == r) {
        value = static_cast<std::uint64_t>(d.imm);
        return true;
    }
    if (d.kind == Kind::add_sub_imm && d.op == 0 && !d.s && d.sf && d.rd == r && d.rn != 31) {
        for (int k = j - 1; k >= lo; --k) {
            if (!writes_scan(insts[k], fam_writes ? fam_writes[k] : 0u, d.rn)) continue;
            if (insts[k].kind == Kind::adr && insts[k].rd == d.rn) {
                value = static_cast<std::uint64_t>(insts[k].imm + d.imm);
                return true;
            }
            return false;
        }
    }
    return false;
}

// Value of xR from its nearest writer before `pc` in address order (an ADR,
// or an ADD #imm of an ADRP), scanning back at most kTableFarScan
// instructions. Control flow is ignored, and instructions the core does not
// decode (FP/SIMD, hints) are skipped: a hint only (see above).
bool far_adr_value(const CodeSource& code, std::uint64_t pc, unsigned r, std::uint64_t& value) {
    std::uint64_t offset = 0;
    bool add_seen = false;
    for (unsigned k = 0; k < kTableFarScan && pc >= 4; ++k) {
        pc -= 4;
        std::uint32_t word = 0;
        if (!code.read(pc, word)) return false;
        Inst d;
        decode(word, pc, d);
        if (d.kind == Kind::unknown || !writes_reg(d, r)) continue;
        if (d.kind == Kind::adr && d.rd == r) {
            value = static_cast<std::uint64_t>(d.imm) + offset;
            return true;
        }
        // ADD xR, xS, #imm: then xS's own writer (an ADRP), once.
        if (add_seen || d.kind != Kind::add_sub_imm || d.op != 0 || d.s || !d.sf || d.rd != r || d.rn == 31) return false;
        add_seen = true;
        offset = static_cast<std::uint64_t>(d.imm);
        r = d.rn;
    }
    return false;
}

// The number of table entries the index wI can select, from the code before
// the table load at `ld_pc` (at most `limit` instructions back): cmp + b.hi/b.hs
// past the default, or the index's own range. 0: none found.
unsigned scan_bound(const CodeSource& code, std::uint64_t ld_pc, unsigned limit, unsigned ri,
                    std::uint64_t* bound_pc = nullptr, bool* bound_64 = nullptr, bool* compared = nullptr) {
    std::uint64_t pc = ld_pc;
    unsigned count = 0;
    for (unsigned k = 0; k < limit && count == 0; ++k) {
        pc -= 4;
        Inst d;
        std::uint32_t fw = 0;
        bool fwf = false;
        if (!decode_scan_at(code, pc, d, fw, fwf)) break;
        if (d.kind == Kind::unknown) {
            if ((fw >> ri) & 1u) break;
            continue;
        }
        if (d.kind == Kind::branch_cond && (d.cond == 8 || d.cond == 2)) {   // b.hi / b.hs past the default
            for (unsigned c = 1; c <= 6; ++c) {
                Inst f;
                std::uint32_t ffw = 0;
                bool ffwf = false;
                if (!decode_scan_at(code, pc - 4u * c, f, ffw, ffwf)) break;
                if (f.kind == Kind::unknown) {
                    if (ffwf || ((ffw >> ri) & 1u)) break;
                    continue;
                }
                if (is_branch(f)) break;
                const auto u = usage(f);
                if (f.kind == Kind::add_sub_imm && f.op == 1 && f.s && f.rd == 31 && f.rn == ri) {   // cmp wI/xI, #imm
                    const auto imm = static_cast<std::uint64_t>(f.imm);
                    count = static_cast<unsigned>(std::min<std::uint64_t>(d.cond == 8 ? imm + 1 : imm, kMaxTableEntries + 1));
                    if (bound_pc) *bound_pc = pc - 4u * c;
                    if (bound_64) *bound_64 = f.sf;
                    if (compared) *compared = true;
                    break;
                }
                if (u.writes_flags || ((u.write >> ri) & 1u)) break;
            }
            break;
        }
        if (is_branch(d)) break;
        if (writes_reg(d, ri)) {
            // The index's own range: UBFX/UXTB/LSR (a field of imms - immr + 1 bits), AND with a low
            // mask, or an unsigned byte load (switch on a char read from memory).
            if (d.kind == Kind::bitfield && d.op == 2 && d.imms >= d.amount && d.imms - d.amount < 10)
                count = 1u << (d.imms - d.amount + 1);
            else if (d.kind == Kind::logic_imm && d.op == 0 && (static_cast<std::uint64_t>(d.imm) & (static_cast<std::uint64_t>(d.imm) + 1)) == 0)
                count = static_cast<unsigned>(std::min<std::uint64_t>(static_cast<std::uint64_t>(d.imm) + 1, kMaxTableEntries + 1));
            else if (d.kind == Kind::load_store && d.mem == MemOp::load && d.size == 0 && d.rd == ri &&
                     (d.rn != ri || (d.mode != AddrMode::pre && d.mode != AddrMode::post)))
                count = 256;
            if (count != 0) {
                if (bound_pc) *bound_pc = pc;
                if (bound_64) *bound_64 = true;   // UBFX/AND/LDRB all clear bits 63..32
            }
            break;
        }
    }
    return count;
}

// A label table (computed goto: `goto *labels[i]`, or a dispatch table):
//   [adrp xT, labels; add xT, xT, :lo12:labels]  ...  ldr xN, [xT, xI, lsl #3];  br xN
// with absolute 8-byte entries in read-only data (CodeSource::read_data). It
// dispatches on the target (by_target), or through the table shadow if it is
// too wide for that and xI is still there at the BR (WideSwitch: Go's
// switches, `cmp xI, #n; b.hi; adrp; add; ldr x27, [xT, xI, lsl #3]; br x27`).
// With no bound the caller sizes it from its contents. A table whose address
// is not an ADR/ADRP+ADD (V8's Ignition dispatch table, in the heap) is not one.
bool match_label_table(const Inst* insts, const std::uint32_t* fam_writes, int lo, int ld, std::uint64_t br_pc,
                       const CodeSource& code, TableMatch& m) {
    const auto& l = insts[ld];
    const bool extend_ok = l.shift == 2 || l.shift == 3 || l.shift == 6 || l.shift == 7;
    // The index scaled by 8 (lsl #3), or already a byte offset (amount 0).
    if (l.mem != MemOp::load || l.rn == 31 || l.rm == 31 || (l.amount != 3 && l.amount != 0) || !extend_ok) {
        m.fail = "xN loaded from [xT, xI]: not a label table load";
        return false;
    }
    const unsigned rt = l.rn, ri = l.rm;
    int tdef = -1;
    for (int j = ld - 1; j >= lo && tdef < 0; --j)
        if (writes_scan(insts[j], fam_writes ? fam_writes[j] : 0u, rt)) tdef = j;
    const auto window_pc = br_pc - 4u * (kTableScan - static_cast<unsigned>(lo));
    if (tdef >= 0 ? !adr_value(insts, fam_writes, lo, tdef, rt, m.table) : !far_adr_value(code, window_pc, rt, m.table)) {
        m.fail = "xN loaded from [xT, xI]: table not at an ADR/ADRP+ADD (a dispatch table in memory)";
        return false;
    }
    m.index_reg = static_cast<std::uint8_t>(ri);
    m.size = 3;
    m.sign = m.sign32 = false;
    m.shift = 0;
    m.base = 0;
    m.absolute = true;
    m.by_target = true;
    m.index_live = true;
    for (int j = ld; j < static_cast<int>(kTableScan); ++j)
        if (writes_scan(insts[j], fam_writes ? fam_writes[j] : 0u, ri)) m.index_live = false;
    m.byte_index = l.amount == 0;
    int first = tdef >= 0 ? std::min(ld, tdef) : ld;
    if (first > 0 && insts[first].kind == Kind::add_sub_imm) --first;
    m.count = scan_bound(code, br_pc - 4u * (kTableScan - static_cast<unsigned>(ld)),
                         kTableBoundScan + static_cast<unsigned>(ld - first), ri, nullptr, nullptr, &m.compared);
    if (m.byte_index) m.count = (m.count + 7) / 8;   // a byte-offset bound
    return m.count <= kMaxTableEntries;   // 0: sized from the contents (build_plan)
}

// A BR on a table shadow (PlanInst::shadow_base): xN's last writer before the
// BR is either:
//  (a) `ldr xN, [xB, xI, lsl/uxtw #3]` with xB and xI unchanged after the load, or
//  (b) stride-2^s pointer-computed dispatch (V8 15 JSDispatchTable):
//      `[lsr xI, xH, #r]; [lsl xO, xI, #s]; add xP, xB, xI/xO{, lsl #s}; ldr xN, [xP]`
//      possibly through register copies (`mov x17, xN; br x17`), including
//      in-place `xP == xB` (base recovered via `xP - (index << s)`) and
//      overwritten `xI` (index recovered via `xH >> r`).
// Any table: a label table takes the BR first (match_table), and the target is
// compared either way. Returns nullptr, or why not (TRANSMUTE_FX_TRACE_TABLES).
const char* match_shadow_load(std::uint64_t br_pc, unsigned rn, const CodeSource& code, std::int8_t& base,
                              std::int8_t& index, bool& index32, std::uint8_t& rshift, std::uint8_t& sub_stride) {
    rshift = 0;
    sub_stride = 0;
    if (rn >= 31 || br_pc < 4 * kTableScan) return "no register";
    constexpr unsigned kMaxCopies = 2;
    unsigned want = rn, copies = 0;
    std::uint32_t written = 0;   // registers written between the load and the BR
    for (unsigned back = 1; back <= kTableScan; ++back) {
        Inst d;
        std::uint32_t fw = 0;
        bool fwf = false;
        if (!decode_scan_at(code, br_pc - 4u * back, d, fw, fwf) || is_branch(d)) return "no writer of the target in the block";
        if (d.kind == Kind::unknown) {
            if ((fw >> want) & 1u) return "target written by non-core instruction";
            written |= fw;
            continue;
        }
        if (!writes_reg(d, want)) {
            written |= usage(d).write;
            continue;
        }
        written |= usage(d).write;
        if (d.kind == Kind::logic_shift && d.op == 1 && d.sf && !d.invert && d.rn == 31 && d.amount == 0 &&
            d.rd == want && d.rm != 31) {   // mov xT, xS: follow xS
            if (++copies > kMaxCopies) return "more register copies than followed";
            want = d.rm;
            continue;
        }
        if (d.kind == Kind::load_store && d.mode == AddrMode::reg && d.mem == MemOp::load && d.rd == want) {
            if (d.size != 3 || d.amount != 3 || (d.shift != 2 && d.shift != 3)) return "not an 8-byte load scaled by lsl/uxtw #3";
            if (d.rn == 31 || d.rm == 31 || d.rn == d.rd || d.rm == d.rd) return "base or index is sp, zr or the load's target";
            if (((written >> d.rn) & 1u) != 0 || ((written >> d.rm) & 1u) != 0) return "base or index written after the load";
            base = static_cast<std::int8_t>(d.rn);
            index = static_cast<std::int8_t>(d.rm);
            index32 = d.shift == 2;
            return nullptr;
        }
        // Stride-2^s pointer-computed load: `ldr xT, [xP]` where xP = xB + (xI << s).
        if (d.kind != Kind::load_store || d.mode != AddrMode::offset || d.mem != MemOp::load || d.size != 3 ||
            d.imm != 0 || d.rd != want || d.rn >= 31 || d.rn == want)
            return "the target's writer is not a register-offset load";
        const unsigned ptr_reg = d.rn;
        if (((written >> ptr_reg) & 1u) != 0) return "pointer written after the load";
        std::uint32_t written_before_add = written;
        for (unsigned back2 = back + 1; back2 <= kTableScan; ++back2) {
            Inst a;
            std::uint32_t afw = 0;
            bool afwf = false;
            if (!decode_scan_at(code, br_pc - 4u * back2, a, afw, afwf) || is_branch(a)) return "no pointer add for stride table";
            if (a.kind == Kind::unknown) {
                if ((afw >> ptr_reg) & 1u) return "pointer written by non-core instruction";
                written_before_add |= afw;
                continue;
            }
            if (!writes_reg(a, ptr_reg)) {
                written_before_add |= usage(a).write;
                continue;
            }
            if (a.kind != Kind::add_sub_shift || a.op != 0 || a.s || !a.sf || a.shift != 0 || a.rd != ptr_reg ||
                a.rn >= 31 || a.rm >= 31)
                return "pointer writer is not ADD";
            unsigned breg = a.rn, ireg = a.rm, stride = a.amount;
            unsigned scan_from = back2 + 1;
            std::uint32_t written_idx = written_before_add | usage(a).write;
            if (stride == 0) {
                // Separate `lsl xO, xI, #s` (UBFM) before `add xP, xB, xO`: check a.rm then a.rn.
                bool found_lsl = false;
                for (unsigned try_rm = 0; try_rm < 2 && !found_lsl; ++try_rm) {
                    const unsigned cand_o = try_rm == 0 ? a.rm : a.rn;
                    const unsigned cand_b = try_rm == 0 ? a.rn : a.rm;
                    std::uint32_t wtmp = written_idx;
                    for (unsigned b3 = back2 + 1; b3 <= kTableScan; ++b3) {
                        Inst sh;
                        std::uint32_t sfw = 0;
                        bool sfwf = false;
                        if (!decode_scan_at(code, br_pc - 4u * b3, sh, sfw, sfwf) || is_branch(sh)) break;
                        if (sh.kind == Kind::unknown) {
                            if ((sfw >> cand_o) & 1u) break;
                            wtmp |= sfw;
                            continue;
                        }
                        if (!writes_reg(sh, cand_o)) {
                            wtmp |= usage(sh).write;
                            continue;
                        }
                        if (sh.kind == Kind::bitfield && sh.op == 2 && sh.sf && sh.rd == cand_o && sh.rn < 31 &&
                            sh.imms + 1 == sh.amount && sh.amount >= 59 && sh.amount <= 61) {
                            breg = cand_b;
                            ireg = sh.rn;
                            stride = 64u - sh.amount;
                            scan_from = b3 + 1;
                            written_idx = wtmp | usage(sh).write;
                            found_lsl = true;
                        }
                        break;
                    }
                }
                if (!found_lsl) return "pointer ADD has no stride shift";
            } else if (stride < 3 || stride > 5) {
                return "pointer ADD stride outside 8..32";
            }
            if (breg == ptr_reg) {
                base = static_cast<std::int8_t>(ptr_reg);
                sub_stride = static_cast<std::uint8_t>(stride);
            } else if (((written_before_add >> breg) & 1u) == 0) {
                base = static_cast<std::int8_t>(breg);
                sub_stride = 0;
            } else {
                return "stride table base written after ADD";
            }
            if (ireg != ptr_reg && ((written_before_add >> ireg) & 1u) == 0) {
                index = static_cast<std::int8_t>(ireg);
                index32 = false;
                rshift = 0;
                return nullptr;
            }
            // Index register was overwritten after the ADD (e.g. reused by the load):
            // recover it from an immediately preceding `lsr xI/wI, xH/wH, #k`.
            std::uint32_t wh = written_idx;
            for (unsigned b4 = scan_from; b4 <= kTableScan; ++b4) {
                Inst ls;
                std::uint32_t lfw = 0;
                bool lfwf = false;
                if (!decode_scan_at(code, br_pc - 4u * b4, ls, lfw, lfwf) || is_branch(ls)) break;
                if (ls.kind == Kind::unknown) {
                    if ((lfw >> ireg) & 1u) break;
                    wh |= lfw;
                    continue;
                }
                if (!writes_reg(ls, ireg)) {
                    wh |= usage(ls).write;
                    continue;
                }
                const bool lsr64 = ls.kind == Kind::bitfield && ls.op == 2 && ls.sf && ls.imms == 63 &&
                                   ls.amount > 0 && ls.amount < 32 && ls.rd == ireg && ls.rn < 31;
                const bool lsr32 = ls.kind == Kind::bitfield && ls.op == 2 && !ls.sf && ls.imms == 31 &&
                                   ls.amount > 0 && ls.amount < 32 && ls.rd == ireg && ls.rn < 31;
                if ((lsr64 || lsr32) && ((wh >> ls.rn) & 1u) == 0) {
                    index = static_cast<std::int8_t>(ls.rn);
                    index32 = lsr32;
                    rshift = static_cast<std::uint8_t>(ls.amount);
                    return nullptr;
                }
                break;
            }
            return "stride table index not live at BR";
        }
        return "no pointer add in scan";
    }
    return "no writer of the target within the scan";
}

bool match_table(std::uint64_t br_pc, unsigned rn, const CodeSource& code, TableMatch& m) {
    const auto no = [&](const char* why) {
        m.fail = why;
        return false;
    };
    if (rn >= 31 || br_pc < 4 * kTableScan) return no("no register");
    // insts[0] is the furthest back; insts[kTableScan - 1] precedes the BR.
    Inst insts[kTableScan];
    std::uint32_t fam_writes[kTableScan]{};
    int lo = static_cast<int>(kTableScan);
    for (int j = static_cast<int>(kTableScan) - 1; j >= 0; --j) {
        const auto pc = br_pc - 4u * (kTableScan - static_cast<unsigned>(j));
        bool fwf = false;
        if (!decode_scan_at(code, pc, insts[j], fam_writes[j], fwf) || is_branch(insts[j])) break;
        lo = j;
    }
    // The writer of xN: add xN, xB, xO, lsl #s.
    int add = -1;
    for (int j = static_cast<int>(kTableScan) - 1; j >= lo && add < 0; --j)
        if (writes_scan(insts[j], fam_writes[j], rn)) add = j;
    if (add < 0) return no("no writer of xN");
    const auto& a = insts[add];
    if (a.kind != Kind::add_sub_shift || a.op != 0 || a.s || !a.sf || a.shift != 0 || a.amount > 4 || a.rn == 31 ||
        a.rm == 31 || a.rd != rn) {
        if (a.kind == Kind::load_store && a.mode == AddrMode::reg && a.size == 3 && a.rd == rn)
            return match_label_table(insts, fam_writes, lo, add, br_pc, code, m);
        return no("xN not ADD xB, xO, LSL");
    }
    unsigned rb = a.rn, ro = a.rm;
    // The writer of xO: the table load. With unshifted ADD (`amount == 0`),
    // base and offset operands are commutative, so check both orders.
    const auto find_table_load = [&](unsigned reg) {
        for (int j = add - 1; j >= lo; --j) {
            if (!writes_scan(insts[j], fam_writes[j], reg)) continue;
            const auto& cand = insts[j];
            const bool ext_ok = cand.shift == 2 || cand.shift == 3 || cand.shift == 6 || cand.shift == 7;
            if (cand.kind == Kind::load_store && cand.mode == AddrMode::reg && cand.rd == reg &&
                cand.rn != 31 && cand.rm != 31 && ext_ok && cand.size <= 2 &&
                (cand.amount == cand.size || (cand.amount == 0 && cand.size == 0)) &&
                (cand.mem == MemOp::load || cand.mem == MemOp::load_signed64 || cand.mem == MemOp::load_signed32))
                return j;
            return -1;
        }
        return -1;
    };
    int ld = find_table_load(ro);
    if (ld < 0 && a.amount == 0) {
        if (const int alt = find_table_load(rb); alt >= 0) {
            std::swap(rb, ro);
            ld = alt;
        }
    }
    if (ld < 0) return no("xO not a register-offset load");
    const auto& l = insts[ld];
    const unsigned rt = l.rn, ri = l.rm;
    // Indexed dispatch works for both UXTW (2) and LSL (3) when the index
    // register is unmodified until the BR: e_table_branch checks wI < count AND
    // xN == target_k, so any non-zero upper 32 bits in xI safely take the exact
    // fallback. This keeps wide-span Clang/LLVM switches compact and in-region.
    m.index_live = true;
    for (int j = ld; j < static_cast<int>(kTableScan); ++j)
        if (writes_scan(insts[j], fam_writes[j], ri)) m.index_live = false;
    bool by_target = (l.shift != 2 && l.shift != 3) || !m.index_live;
    // The table address: ADR xT (or ADRP+ADD) before the load, xT unchanged in
    // between; or, with no writer in the window, set up further back.
    int tdef = -1;
    for (int j = ld - 1; j >= lo && tdef < 0; --j)
        if (writes_scan(insts[j], fam_writes[j], rt)) tdef = j;
    const auto window_pc = br_pc - 4u * (kTableScan - static_cast<unsigned>(lo));   // insts[lo]
    bool hoisted_table = false;
    if (tdef >= 0) {
        if (!adr_value(insts, fam_writes, lo, tdef, rt, m.table)) return no("table: not ADR/ADRP+ADD");
    } else {
        if (!far_adr_value(code, window_pc, rt, m.table)) return no("table: no ADR/ADRP+ADD found");
        hoisted_table = true;
    }
    // The base: xB's writer before the add (likewise).
    int bdef = -1;
    for (int j = add - 1; j >= lo && bdef < 0; --j)
        if (writes_scan(insts[j], fam_writes[j], rb)) bdef = j;
    if (bdef >= 0) {
        if (!adr_value(insts, fam_writes, lo, bdef, rb, m.base)) return no("base: not ADR/ADRP+ADD");
    } else {
        if (!far_adr_value(code, window_pc, rb, m.base)) return no("base: no ADR/ADRP+ADD found");
        by_target = true;
    }
    m.index_reg = static_cast<std::uint8_t>(ri);
    m.table_reg = -1;
    m.size = l.size;
    m.sign = l.mem != MemOp::load;
    m.sign32 = l.mem == MemOp::load_signed32;
    m.shift = a.amount;
    // The bound: scan back from the table load, kTableBoundScan instructions past the first
    // instruction of the pattern in the window (the table and base setup between them never
    // writes wI). A table address set up before a loop may be early in the window, before wI's
    // writer, so the scan starts at the load.
    int first = ld;
    if (tdef >= 0) first = std::min(first, tdef);
    if (bdef >= 0) first = std::min(first, bdef);
    if (first > 0 && insts[first].kind == Kind::add_sub_imm) --first;   // ADRP of an ADRP+ADD
    std::uint64_t bpc = 0;
    bool b64 = false;
    m.count = scan_bound(code, br_pc - 4u * (kTableScan - static_cast<unsigned>(ld)),
                         kTableBoundScan + static_cast<unsigned>(ld - first), ri, &bpc, &b64);
    // Straight-line bound proof: immutable image code, base loaded in this
    // block, bound check found with no intervening branch/write to index/base.
    // A hoisted table address must survive the load itself as well as
    // subsequent instructions. The bound never proves the table data immutable.
    bool rt_live = hoisted_table && rt != ri;
    for (int j = ld; j < static_cast<int>(kTableScan) && rt_live; ++j)
        if (writes_scan(insts[j], fam_writes[j], rt)) rt_live = false;
    if (m.count > 0 && m.count <= kMaxTableEntries && bpc != 0 && bdef >= 0 && code.image_code(br_pc) &&
        (!hoisted_table || (!by_target && rt_live))) {
        const auto first_pc = br_pc - 4u * (kTableScan - static_cast<unsigned>(first));
        m.bound_pc = std::min(bpc, first_pc);
        m.straight_bound = true;
        m.need_zext32 = !b64 && (l.shift == 3 || l.shift == 7);
        if (hoisted_table) m.table_reg = static_cast<std::int8_t>(rt);
    } else if (hoisted_table) {
        by_target = true;
    }
    m.by_target = by_target;
    // 0: no bound found (the caller may size an MSVC table from its contents;
    // LLVM places tables in a data section, so by_target ones need a bound).
    if (m.by_target && m.count == 0) return no("no bound");
    return m.count <= kMaxTableEntries;
}

// Entry k's guest target (false: the table is unreadable there).
bool table_target(const CodeSource& code, const TableMatch& m, unsigned k, std::uint64_t& target) {
    const auto at = m.table + (static_cast<std::uint64_t>(k) << m.size);
    std::uint32_t word = 0;
    if (m.absolute) {
        std::uint32_t high = 0;
        if ((at & 3) != 0 || !code.read_data(at, word) || !code.read_data(at + 4, high)) return false;
        target = (static_cast<std::uint64_t>(high) << 32) | word;
        return true;
    }
    if (!code.read_data(at & ~std::uint64_t{3}, word)) return false;
    std::uint64_t raw = word >> (8 * (at & 3));
    std::int64_t value;
    switch (m.size) {
    case 0: value = m.sign ? static_cast<std::int8_t>(raw) : static_cast<std::int64_t>(raw & 0xff); break;
    case 1:
        if ((at & 1) != 0) return false;
        value = m.sign ? static_cast<std::int16_t>(raw) : static_cast<std::int64_t>(raw & 0xffff);
        break;
    default:
        if ((at & 3) != 0) return false;
        value = m.sign ? static_cast<std::int32_t>(word) : static_cast<std::int64_t>(word);
        break;
    }
    auto v = static_cast<std::uint64_t>(value);
    if (m.sign32) v &= 0xffffffffu;   // LDRSB/LDRSH Wt: sign-extended to 32 bits only
    target = m.base + (v << m.shift);
    return true;
}

} // namespace

// A bounded DAG scan of the target's first kFlagScan instructions (in image
// code only, CodeSource::image_code), following unconditional B veneers, BLs
// and flag-free CBZ/CBNZ/TBZ/TBNZ splits: returns true only if EVERY reachable
// path writes NZCV before reading it, leaving image_code, hitting any other
// branch/call/ret/trap/undecodable word, cycling, or exhausting the budget.
// Non-core instructions accepted by a registered family (e.g. prologue
// STP D8, D9 or FCMP) are inspected via FamilyEmitter::describe. Every scanned
// slice becomes a dependency of the plan (Plan::dependency_ranges), so a write
// there kills the region. A fault or interrupt before the write sees ctx->nzcv
// stale (docs/FX_ENGINE.md).
bool target_flags_dead(const CodeSource& code, std::uint64_t target_pc, Plan& plan) {
    constexpr unsigned kFlagScan = 32;
    constexpr unsigned kMaxWork = 8;
    constexpr unsigned kMaxSegs = 16;
    if ((target_pc & 3) != 0) return false;
    const auto families = registered_families();
    const std::uint64_t img_epoch = code.image_cache_epoch();
    const std::uint64_t cache_epoch = img_epoch ? (img_epoch ^ (static_cast<std::uint64_t>(families.count + 1) << 48)) : 0;
    struct DeadCacheEntry {
        std::uint64_t pc{};
        std::uint64_t epoch{};
        bool dead{};
        std::uint8_t nsegs{};
        std::pair<std::uint64_t, std::uint64_t> segs[8]{};
    };
    constexpr std::size_t kDeadCacheSlots = 1024;
    thread_local DeadCacheEntry dead_cache[kDeadCacheSlots];
    DeadCacheEntry* cache_slot = nullptr;
    if (cache_epoch != 0) {
        cache_slot = &dead_cache[((target_pc >> 2) ^ (target_pc >> 12)) & (kDeadCacheSlots - 1)];
        if (cache_slot->epoch == cache_epoch && cache_slot->pc == target_pc) {
            if (cache_slot->dead) {
                for (unsigned s = 0; s < cache_slot->nsegs; ++s)
                    plan.dependency_ranges.push_back(cache_slot->segs[s]);
            }
            return cache_slot->dead;
        }
    }
    thread_local DescribeMemo memo[kDescribeMemoSlots];
    const auto memo_tag = static_cast<std::uint16_t>(families.count + 1);

    std::pair<std::uint64_t, std::uint64_t> segs[kMaxSegs];
    unsigned nsegs = 0;
    const auto add_seg = [&](std::uint64_t s, std::uint64_t e) {
        if (s >= e) return true;
        if (nsegs >= kMaxSegs) return false;
        segs[nsegs++] = {s, e};
        return true;
    };

    // Active DFS stack with small verified-dead / on-stack sets (<= 32 PCs).
    std::uint64_t seen[kFlagScan];
    std::uint8_t state[kFlagScan];   // 1 = on active path (cycle if revisited), 2 = proven dead
    unsigned nseen = 0;
    const auto find_seen = [&](std::uint64_t p) -> int {
        for (unsigned i = 0; i < nseen; ++i)
            if (seen[i] == p) return static_cast<int>(i);
        return -1;
    };

    unsigned budget = kFlagScan;
    unsigned splits = 0;
    unsigned hops = 0;
    std::uint64_t cached_img_page = ~std::uint64_t{0};
    bool cached_img_ok = false;
    auto dfs = [&](auto&& self, std::uint64_t start_pc, unsigned depth) -> bool {
        if (depth > kMaxWork) return false;
        std::uint64_t seg_start = start_pc;
        std::uint64_t pc = start_pc;
        unsigned marked[kFlagScan];
        unsigned nmarked = 0;
        const auto finish = [&](bool ok) {
            for (unsigned i = 0; i < nmarked; ++i) state[marked[i]] = ok ? 2 : 0;
            return ok;
        };
        while (true) {
            if ((pc & 3) != 0) return finish(false);
            const std::uint64_t page = pc & ~std::uint64_t{0xfff};
            if (page != cached_img_page) {
                cached_img_page = page;
                cached_img_ok = code.image_code(pc);
            }
            if (!cached_img_ok) return finish(false);
            if (const int idx = find_seen(pc); idx >= 0) {
                if (state[idx] == 2) {
                    return finish(add_seg(seg_start, pc));
                }
                return finish(false);   // cycle or previously failed
            }
            if (budget == 0 || nseen >= kFlagScan) return finish(false);
            --budget;
            const unsigned slot = nseen++;
            seen[slot] = pc;
            state[slot] = 1;
            marked[nmarked++] = slot;

            std::uint32_t word = 0;
            if (!code.read(pc, word)) return finish(false);
            Inst d;
            decode(word, pc, d);
            if (d.kind == Kind::unknown && (word == 0xd503201fu || (word & 0xffffff3fu) == 0xd503241fu))
                d.kind = Kind::nop;
            if (d.kind == Kind::unknown) {
                if (families.count == 0) return finish(false);
                DescribeMemo& m = memo[(word ^ (word >> 11) ^ (word >> 22)) & (kDescribeMemoSlots - 1)];
                if (m.families != memo_tag || m.word != word) {
                    m.word = word;
                    m.families = memo_tag;
                    m.family = -1;
                    m.use = {};
                    for (unsigned f = 0; f < families.count; ++f) {
                        InstructionUse use{};
                        if (families.families[f].describe && families.families[f].describe(word, use)) {
                            m.family = static_cast<std::int16_t>(f);
                            m.use = use;
                            break;
                        }
                    }
                }
                if (m.family < 0 || m.use.reads_flags) return finish(false);
                if (m.use.writes_flags) return finish(add_seg(seg_start, pc + 4));
                pc += 4;
                continue;
            }
            if (d.kind == Kind::branch || d.kind == Kind::branch_link) {   // (the code after a BL runs later)
                if (hops >= 2) return finish(false);
                ++hops;
                if (!add_seg(seg_start, pc + 4)) return finish(false);
                const auto next = static_cast<std::uint64_t>(d.imm);
                seg_start = pc = next;
                continue;
            }
            if (d.kind == Kind::compare_branch || d.kind == Kind::test_branch) {
                if (splits >= 3) return finish(false);
                ++splits;
                if (!add_seg(seg_start, pc + 4)) return finish(false);
                const auto taken = static_cast<std::uint64_t>(d.imm);
                const bool ok = self(self, pc + 4, depth + 1) && self(self, taken, depth + 1);
                return finish(ok);
            }
            if (is_branch(d)) return finish(false);
            const auto u = usage(d);
            if (u.reads_flags) return finish(false);
            if (u.writes_flags) return finish(add_seg(seg_start, pc + 4));
            pc += 4;
        }
    };
    const bool ok = dfs(dfs, target_pc, 0);
    if (cache_slot && (!ok || nsegs <= 8)) {
        cache_slot->pc = target_pc;
        cache_slot->epoch = cache_epoch;
        cache_slot->dead = ok;
        cache_slot->nsegs = ok ? static_cast<std::uint8_t>(nsegs) : 0;
        if (ok) {
            for (unsigned s = 0; s < nsegs; ++s) cache_slot->segs[s] = segs[s];
        }
    }
    if (!ok) return false;
    for (unsigned s = 0; s < nsegs; ++s) plan.dependency_ranges.push_back(segs[s]);
    return true;
}

// What `pi` adds to SP. False: SP becomes a value that is not known here.
static bool sp_step(const PlanInst& pi, std::int64_t& step) {
    step = 0;
    if (!((pi.writes >> 31) & 1u)) return true;
    const auto w = pi.inst.word;
    if (pi.conservative_writes || ((w >> 5) & 31u) != 31u) return false;
    if (pi.inst.kind == Kind::add_sub_imm) {
        step = pi.inst.op ? -pi.inst.imm : pi.inst.imm;
        return (w >> 31) != 0;
    }
    // Writeback, general and SIMD registers alike (the latter are a family's).
    const bool vec = (w >> 26) & 1u;
    const auto opc = w >> 30;
    if ((w & 0x3a800000u) == 0x28800000u) {   // LDP/STP/LDPSW: a scaled imm7
        if (opc == 1 && !vec && !((w >> 22) & 1u)) return false;   // STGP
        step = (static_cast<std::int32_t>(w << 10) >> 25) * (std::int64_t{1} << (vec ? 2 + opc : opc == 2 ? 3 : 2));
        return true;
    }
    if ((w & 0x3b200400u) == 0x38000400u) {   // LDR/STR: imm9
        step = static_cast<std::int32_t>(w << 11) >> 23;
        return true;
    }
    return false;
}

// A backward layout edge u -> h closes a cycle iff h can reach u, i.e.
// the endpoints belong to the same strongly connected component. Find
// components once instead of searching the whole graph from every h.
// Start only at backward targets, including those in disconnected entries.
using BackEdge = std::pair<std::int32_t, std::int32_t>;
static void mark_loop_headers(Plan& plan, const std::vector<BackEdge>& edges) {
    // Path-based SCC search. Positive marks are DFS numbers on the active
    // stack. Negative marks are final component IDs. An edge to an active
    // vertex joins all tentative roots visited after it to its component.
    thread_local std::vector<std::int32_t> mark, active, roots, work;
    mark.assign(plan.insts.size(), 0);
    active.clear();
    roots.clear();
    work.clear();
    std::int32_t next = 0;
    for (const auto& edge : edges) {
        if (mark[edge.second]) continue;
        work.push_back(edge.second);
        while (!work.empty()) {
            const auto v = work.back();
            work.pop_back();
            if (v < 0) {   // finish this vertex after all of its successors
                const auto root = ~v;
                if (roots.back() != root) continue;
                roots.pop_back();
                for (;;) {
                    const auto u = active.back();
                    active.pop_back();
                    mark[u] = v;
                    if (u == root) break;
                }
            } else if (mark[v] == 0) {
                mark[v] = ++next;
                active.push_back(v);
                roots.push_back(v);
                work.push_back(~v);
                plan.for_each_successor(v, [&](std::int32_t s) { work.push_back(s); });
            } else if (mark[v] > 0) {
                while (mark[roots.back()] > mark[v]) roots.pop_back();
            }
        }
    }
    for (const auto& [from, to] : edges) {
        if (mark[from] != mark[to]) continue;
        auto& header = plan.insts[to];
        header.loop_header = true;
        header.loop_end = std::max(header.loop_end, from);
    }
}

// Pin weights of an interpreter function (Plan::whole_switch): kSwitchWeight
// times how often each instruction runs if every handler runs once. Loop
// depth says nothing there: all handlers are in the dispatch loop, whose code
// runs once per bytecode and a handler's only once per many. Conditional
// branches split evenly, or 1:7 where one side is unlikely: a zero 64-bit
// register (no object, the last reference), else the only side that runs into
// a call or leaves the region.
constexpr float kSwitchWeight = 8.0f;
static void switch_weights(const Plan& plan, std::vector<std::int32_t>& weight) {
    thread_local std::vector<float> forward, back, back_next;
    thread_local std::vector<std::uint8_t> calls;   // straight-line code from here runs into a call or an exit
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    calls.assign(plan.insts.size(), 0);
    for (auto i = n - 1; i >= 0; --i) {
        const auto& pi = plan.insts[i];
        const auto next = pi.flow == Flow::normal ? pi.fall : pi.flow == Flow::jump && pi.taken > i ? pi.taken : -1;
        calls[i] = next >= 0 ? calls[next] : pi.flow != Flow::cond && pi.flow != Flow::indirect && (pi.flow != Flow::jump || pi.taken < 0);
    }
    weight.assign(plan.insts.size(), 0);
    back.assign(plan.insts.size(), 0.0f);
    // Backward edges count in the next pass. A loop that splits evenly at
    // its latch then runs twice, and one without a way out at most kPasses times.
    constexpr int kPasses = 8;
    for (int pass = 0; pass < kPasses; ++pass) {
        forward.assign(plan.insts.size(), 0.0f);
        back_next.assign(plan.insts.size(), 0.0f);
        for (const auto& t : plan.tables) {
            if (!t.whole) continue;
            for (std::uint32_t k = 0; k < t.count; ++k)
                if (const auto s = plan.table_targets[t.first + k]; s >= 0) forward[s] = 1.0f;
        }
        for (std::int32_t i = 0; i < n; ++i) {
            const auto& pi = plan.insts[i];
            const auto f = forward[i] + back[i];
            weight[i] = static_cast<std::int32_t>(f * kSwitchWeight + 0.5f);
            const auto flow_to = [&](std::int32_t s, float share) {
                if (s >= 0) (s > i ? forward : back_next)[s] += share;
            };
            if (pi.flow == Flow::cond) {
                bool taken_cold = pi.taken < 0 || calls[pi.taken], fall_cold = pi.fall < 0 || calls[pi.fall];
                if (pi.inline_ret) {   // a checked RET: always to its caller
                    flow_to(pi.taken, f);
                    continue;
                }
                if (pi.inst.kind == Kind::compare_branch && pi.inst.sf) {   // op: CBNZ
                    taken_cold = !pi.inst.op;
                    fall_cold = pi.inst.op;
                }
                const auto taken = taken_cold == fall_cold ? 0.5f : taken_cold ? 0.125f : 0.875f;
                flow_to(pi.taken, f * taken);
                flow_to(pi.fall, f * (1.0f - taken));
            } else if (pi.table >= 0) {
                const auto& t = plan.tables[pi.table];
                for (std::uint32_t k = 0; k < t.count && !t.whole; ++k)
                    flow_to(plan.table_targets[t.first + k], f / static_cast<float>(t.count));
            } else {
                flow_to(pi.taken, f);
                flow_to(pi.fall, f);
                flow_to(pi.continuation, f);
            }
        }
        back.swap(back_next);
    }
}

void build_plan(std::uint64_t guest_pc, const CodeSource& code, const TranslateOptions& options,
                const PlanOverrides& overrides, Plan& plan) {
    thread_local PcSet visited;
    thread_local std::vector<std::uint64_t> stack;
    thread_local std::vector<std::uint64_t> continuations;
    thread_local std::vector<std::int32_t> depth;
    thread_local std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
    thread_local std::vector<PlanInst> sorted;
    // Stack entries pushed as branch targets or continuations carry this bit:
    // only there can another region's entry start (has_entry may be costly,
    // e.g. a runtime lookup), so fall-through successors skip the check.
    constexpr std::uint64_t kCheckEntry = 1ULL << 63;

    const bool lazy = options.lazy && !overrides.eager;
    const bool fast_tier0 = lazy && options.fast_tier0;
    const unsigned full_insts = std::max(1u, options.max_instructions);
    const unsigned max_insts = lazy ? std::max(1u, std::min(full_insts, options.lazy_max_instructions)) : full_insts;
    plan.truncated = false;
    plan.lookup_return_stubs = overrides.eager;
    bool skipped_continuation = false;
    plan.start = guest_pc;
    plan.insts.clear();
    plan.dependency_ranges.clear();
    plan.words.clear();
    plan.entries.clear();
    plan.interpret_count = 0;
    plan.inlined_calls = 0;
    plan.inlined_insts = 0;
    plan.blocks = 0;
    plan.reg_cache = !overrides.no_reg_cache;
    plan.fcmp_fusion = !overrides.no_fcmp_fusion;
    plan.rbit_fusion = !overrides.no_rbit_fusion;
    plan.write_back = !overrides.no_write_back;
    plan.reuse_dest = !overrides.no_reuse_dest;
    plan.vec_facts = !fast_tier0 && !overrides.no_vec_facts;
    plan.vzero_join = !fast_tier0 && !overrides.no_vzero_join;
    const bool tier2 = options.optimize > 0 || (options.optimize < 0 && overrides.tier2);
    plan.count_hot = tier2 && options.lazy;
    plan.count_loops = plan.count_hot && (overrides.t2_loops || options.optimize == 2);
    plan.optimize = tier2 && !options.lazy;
    plan.vec_alias = plan.optimize && !overrides.t2_no_alias && !overrides.no_vec_alias;
    plan.t2_checks = plan.optimize && !overrides.t2_no_checks;
    plan.t2_align = plan.optimize && !overrides.t2_no_align;
    plan.t2_alloc = plan.optimize && !overrides.t2_no_alloc;
    plan.t2_dead = !fast_tier0 && !overrides.t2_no_dead;
    plan.t2_lend = plan.optimize && overrides.t2_lend && !overrides.no_pins;
    plan.t2_galias = !fast_tier0 && !overrides.t2_no_galias && !overrides.no_galias;
    plan.t2_derived = plan.optimize && !overrides.t2_no_derived;
    // Tier-up: counted first-tier regions count loop iterations at their loop
    // headers (a region without loops is final), or, with t2entries (the
    // prototype), their entries (see RegionEmitter::run).
    plan.count_loop_headers = plan.count_hot && !overrides.t2_entries && options.optimize != 3 && !plan.count_loops;
    plan.wb_fault_flush = !overrides.wb_unsafe;
    plan.fault_maps = !overrides.no_fault_maps;
    plan.carry = !fast_tier0 && !overrides.no_carry;
    plan.belady = !fast_tier0 && !overrides.lru;
    plan.merge_moves = !fast_tier0 && !overrides.no_merge_moves;
    plan.merge_hosts = !fast_tier0 && !overrides.no_merge_hosts;
    plan.cold_layout = !overrides.old_layout;
    plan.inline_entries = !overrides.cold_entries;
    plan.align_loops = overrides.align_loops;
    plan.align_hot = overrides.align_hot;
    plan.flag_skip = !overrides.no_flag_skip;
    plan.inline_cache_entries = overrides.no_inline_cache ? 0u : overrides.inline_cache_one ? 1u : 2u;
    plan.rsb_push = overrides.old_rsb ? Plan::RsbPush::old_masked : overrides.rsb_call ? Plan::RsbPush::call : Plan::RsbPush::inline_flag_free;
    plan.loop_alignment = overrides.align32 ? 32u : 16u;
    plan.carry_clean = !overrides.carry_dirty && !(plan.optimize && overrides.t2_carry);   // t2carry: dirty across loop edges
    stack.clear();
    continuations.clear();
    visited.reset(std::min<std::size_t>(max_insts, 1u << 16) + 16);

    std::uint64_t bound_begin = 0, bound_end = ~0ULL;
    bool function_bounded = false;   // bounds of a real function (.pdata), not a synthetic window
    {
        std::uint64_t b = 0, e = 0;
        if (code.function_bounds(guest_pc, b, e) && b <= guest_pc && guest_pc < e) {
            bound_begin = b;
            bound_end = e;
            function_bounded = true;
        } else if (!overrides.eager && (options.window_forward != 0 || options.window_backward != 0)) {
            // No known bounds: a window around the start keeps regions of
            // neighbouring functions from covering each other's code.
            bound_begin = guest_pc > options.window_backward ? guest_pc - options.window_backward : 0;
            bound_end = guest_pc + std::max<std::uint64_t>(4, options.window_forward);
            if (bound_end < guest_pc) bound_end = ~0ULL;
        }
    }
    const auto families = registered_families();
    bool any_undescribed_family = false;
    for (unsigned f = 0; f < families.count; ++f) any_undescribed_family |= !families.families[f].describe;

    thread_local DescribeMemo memo[kDescribeMemoSlots];
    const auto memo_tag = static_cast<std::uint16_t>(families.count + 1);
    std::uint64_t min_pc = ~0ULL, max_pc = 0;

    // Decodes `word` at `pc` into `pi`: flow, family, register usage (with
    // the retry overrides applied).
    const auto describe_inst = [&](PlanInst& pi, std::uint64_t pc, std::uint32_t word) {
        pi.pc = pc;
        decode(word, pc, pi.inst);
        pi.flow = flow_of(pi.inst);
        if ((pc & 3) != 0) pi.flow = Flow::interpret;
        if (pi.inst.kind == Kind::unknown && pi.flow == Flow::normal) {
            pi.flow = Flow::interpret;
            pi.try_family = (pc & 3) == 0 && families.count != 0;
            DescribeMemo& m = memo[(word ^ (word >> 11) ^ (word >> 22)) & (kDescribeMemoSlots - 1)];
            if (m.families != memo_tag || m.word != word) {
                m.word = word;
                m.families = memo_tag;
                m.family = -1;
                m.use = {};
                for (unsigned f = 0; f < families.count; ++f) {
                    InstructionUse use{};
                    if (families.families[f].describe && families.families[f].describe(word, use)) {
                        m.family = static_cast<std::int16_t>(f);
                        m.use = use;
                        break;
                    }
                }
            }
            if (m.family >= 0) {
                const InstructionUse& use = m.use;
                pi.family = m.family;
                pi.flow = Flow::normal;
                pi.reads = use.gpr_read;
                pi.writes = use.gpr_write;
                pi.vreads = use.vec_read;
                pi.vwrites = use.vec_write;
                pi.reads_flags = use.reads_flags;
                pi.writes_flags = use.writes_flags;
                pi.may_fault = use.may_fault;
            }
        } else if (pi.inst.kind != Kind::unknown) {
            const auto u = usage(pi.inst);
            pi.reads = u.read;
            pi.writes = u.write;
            pi.reads_flags = u.reads_flags;
            pi.writes_flags = u.writes_flags;
            switch (pi.inst.kind) {
            case Kind::load_store:
            case Kind::load_store_pair:
            case Kind::load_literal:
            case Kind::udf:
            case Kind::brk:
            case Kind::hlt:
            case Kind::svc: pi.may_fault = true; break;
            default: pi.may_fault = false; break;
            }
        }
        if (!overrides.interpret.empty() && contains(overrides.interpret, pc)) {
            pi.flow = Flow::interpret;
            pi.family = -1;
            pi.try_family = false;
            pi.inst.kind = pi.inst.kind == Kind::udf ? Kind::udf : Kind::unknown;
        }
        if (pi.family >= 0 && !overrides.conservative.empty() && contains(overrides.conservative, pc)) {
            pi.conservative_writes = true;
            pi.may_fault = true;
            pi.writes = 0xffffffffu;
            pi.reads = 0xffffffffu;
            pi.vwrites = 0xffffffffu;
            pi.vreads = 0xffffffffu;
            pi.reads_flags = true;
            pi.writes_flags = false;
        }
        if (pi.flow == Flow::interpret) {
            pi.may_fault = true;
            pi.reads = 0xffffffffu;
            pi.writes = 0;
            pi.vreads = 0xffffffffu;
            pi.vwrites = 0;
            pi.reads_flags = true;
            pi.writes_flags = false;
        }
    };

    // ---- call inlining ---------------------------------------------------------
    // A BL target is inlined when its body is a small leaf: every instruction
    // reachable from the target through direct control flow (inside its .pdata
    // bounds, which must start at the target, else a window after it) is at
    // most overrides.inline_max instructions of straight-line code, branches
    // and loops, with no calls, SVC/BRK/HLT, interpret exits or indirect
    // branches other than RET X30 or the BR of a three-word import stub.
    // No other instruction reads or writes x30. The BL's link register
    // then holds the return address throughout the body (the BL
    // writes it), so RET X30 transfers to the BL's continuation: the copy
    // needs no RSB push or pop, and fault sites and exits inside it see the
    // exact guest state (callee pcs, x30, SP). Direct branches out of the body
    // (tail calls) become ordinary direct exits. Bodies are copied after their
    // BL in layout (segment k), so a call is straight-line code.
    // Of other callees only the short call-free paths are copied (fast_paths).
    thread_local std::vector<PlanInst> bodies;            // callee instructions, sorted by pc per body
    struct Body {
        std::uint64_t target;
        std::uint32_t first, count;   // bodies[first, first + count), or count 0: not inlinable
        bool partial{};              // some path leaves the copy, with the caller's LR
        bool fast{};                 // only call-free paths copied (kMaxFastPathsPerRegion)
    };
    thread_local std::vector<Body> body_list;
    thread_local std::vector<std::uint64_t> body_stack;
    bodies.clear();
    body_list.clear();
    const bool inline_on = !fast_tier0 && !overrides.no_inline && overrides.inline_max != 0;
    const bool wide_inline = inline_on && plan.optimize && !overrides.no_loop_inline;
    const unsigned fast_limit = wide_inline ? PlanOverrides::kOptimizedFastPathMax : PlanOverrides::kFastPathMax;
    const bool defer_inline = lazy && overrides.inline_hot;   // tier 0: counted, inlined at tier 1
    bool deferred_inline = false;
    unsigned inlined_total = 0;
    constexpr unsigned kMaxInlinedPerRegion = 1024;
    // Large interpreters exhaust both copy budgets early in the graph
    // walk. Keep room for late calls to tiny getters and refcount helpers.
    // Only reuse already analysed bodies once both normal budgets are full.
    const unsigned tiny_limit = kMaxInlinedPerRegion + (wide_inline ? 256u : 0u);
    // Apart: a copied fast path may not be taken, a whole leaf always is.
    unsigned fast_total = 0;
    constexpr unsigned kMaxFastPathsPerRegion = 512;
    // A .pdata range can end immediately before a shared epilogue, or
    // terminate in a B to a distinct leaf. Prove a short, straight return
    // path before crossing the boundary. CodeSource has no image identity,
    // so require the same image page. The real walk re-decodes every word
    // with the usual overrides, dependencies, fault maps and size limits.
    const auto tail_end = [&](std::uint64_t from, std::uint64_t start, bool epilogue) -> std::uint64_t {
        if (!wide_inline || (from >> 12) != (start >> 12) || !code.image_code(from)) return 0;
        const auto limit = epilogue ? 4u : 16u;
        for (unsigned k = 0; k < limit; ++k) {
            const auto pc = start + 4ull * k;
            std::uint32_t word;
            Inst d;
            if ((pc >> 12) != (from >> 12) || !code.image_code(pc) || !code.read(pc, word) || !decode(word, pc, d))
                break;
            if (d.kind == Kind::ret && d.rn == 30) return pc + 4;
            if (flow_of(d) != Flow::normal) break;
            if (epilogue && ((d.kind != Kind::load_store && d.kind != Kind::load_store_pair) ||
                             d.mem != MemOp::load || d.rn != 31)) break;
        }
        return 0;
    };
    const std::uint64_t img_epoch = code.image_cache_epoch();
    std::uint64_t cached_img_page = ~std::uint64_t{0};
    bool cached_img_ok = false;
    const auto is_image_cached = [&](std::uint64_t addr) {
        const std::uint64_t page = addr & ~std::uint64_t{0xfff};
        if (page != cached_img_page) {
            cached_img_page = page;
            cached_img_ok = code.image_code(addr);
        }
        return cached_img_ok;
    };
    struct InlineRejectEntry {
        std::uint64_t target{};
        std::uint64_t epoch{};
        std::uint32_t limit{};
    };
    constexpr std::size_t kInlineRejectSlots = 1024;
    thread_local InlineRejectEntry inline_reject_cache[kInlineRejectSlots];
    const bool use_inline_reject_cache =
        img_epoch != 0 && overrides.interpret.empty() && overrides.conservative.empty();
    const std::uint64_t inline_reject_epoch =
        use_inline_reject_cache
            ? (img_epoch ^ (static_cast<std::uint64_t>(families.count + 1) << 48) ^
               (wide_inline ? (1ull << 62) : 0ull) ^ (overrides.no_fast_paths ? (1ull << 61) : 0ull) ^
               (codegen_on(knob_hw_rsb) ? (1ull << 63) : 0ull))
            : 0;
    // The call-free paths from `target` to a RET X30, appended to `bodies`
    // (sorted by pc): instructions from which such a RET can be reached
    // without a call, a trap or another indirect branch. Branches to the rest
    // become direct exits. Only RETs reachable after a reload check x30.
    // `partial`: there are such exits (else every path was copied).
    const auto fast_paths = [&](std::uint64_t target, std::uint64_t lo, std::uint64_t hi, bool& partial) {
        constexpr std::size_t kScan = 4 * PlanOverrides::kFastPathMax;
        enum : std::uint8_t { usable = 1, good = 2, copied = 4, reloaded = 8 };
        thread_local std::vector<PlanInst> scan;
        thread_local std::vector<std::uint8_t> state;
        scan.clear();
        body_stack.assign(1, target);
        bool has_ret = false;
        // Most small callees fit in the first 64 words. Avoid searching
        // the whole decoded prefix for every fallthrough instruction.
        std::uint64_t seen = 0;
        const auto inside = [&](std::uint64_t a) { return a >= lo && a < hi && (a & 3) == 0; };
        while (!body_stack.empty()) {
            const auto pc = body_stack.back();
            body_stack.pop_back();
            const auto offset = (pc - target) >> 2;
            if (offset < 64) {
                const auto bit = 1ull << offset;
                if (seen & bit) continue;
                seen |= bit;
            } else if (std::any_of(scan.begin(), scan.end(), [&](const PlanInst& p) { return p.pc == pc; })) continue;
            std::uint32_t word = 0;
            if (scan.size() >= kScan || !code.read(pc, word)) continue;   // not followed: not good
            PlanInst& pi = scan.emplace_back();
            describe_inst(pi, pc, word);
            has_ret |= pi.inst.kind == Kind::ret && pi.inst.rn == 30;
            const auto t = static_cast<std::uint64_t>(pi.inst.imm);
            if (pi.flow == Flow::normal && pc + 4 == hi) {
                if (const auto end = tail_end(pc, hi, true)) hi = end;
            }
            if ((pi.flow == Flow::jump || pi.flow == Flow::cond) && inside(t)) body_stack.push_back(t);
            if ((pi.flow == Flow::normal || pi.flow == Flow::cond) && inside(pc + 4)) body_stack.push_back(pc + 4);
        }
        if (!has_ret) return false;
        std::sort(scan.begin(), scan.end(), [](const PlanInst& a, const PlanInst& b) { return a.pc < b.pc; });
        const auto at = [&](std::uint64_t pc) -> std::int32_t {
            const auto it = std::lower_bound(scan.begin(), scan.end(), pc, [](const PlanInst& p, std::uint64_t v) { return p.pc < v; });
            return it != scan.end() && it->pc == pc ? static_cast<std::int32_t>(it - scan.begin()) : -1;
        };
        const auto n = static_cast<std::int32_t>(scan.size());
        const auto is = [&](std::int32_t i, std::uint8_t bit) { return i >= 0 && (state[static_cast<std::size_t>(i)] & bit) != 0; };
        state.assign(scan.size(), 0);
        for (std::int32_t i = 0; i < n; ++i) {
            const auto& pi = scan[static_cast<std::size_t>(i)];
            auto& s = state[static_cast<std::size_t>(i)];
            const auto k = pi.inst.kind;
            // Only a load may change x30 (the RETs then compare it).
            if (pi.conservative_writes || (((pi.writes >> 30) & 1u) && k != Kind::load_store && k != Kind::load_store_pair)) continue;
            if (pi.flow == Flow::normal || pi.flow == Flow::jump || pi.flow == Flow::cond) s = usable;
            else if (k == Kind::ret && pi.flow == Flow::indirect && pi.inst.rn == 30) s = usable | good;
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (auto i = n - 1; i >= 0; --i) {
                const auto& pi = scan[static_cast<std::size_t>(i)];
                if (!is(i, usable) || is(i, good)) continue;
                const auto t = static_cast<std::uint64_t>(pi.inst.imm);
                const bool falls = pi.flow != Flow::jump && i + 1 < n && scan[i + 1].pc == pi.pc + 4;
                if ((falls && is(i + 1, good)) || (pi.flow != Flow::normal && is(at(t), good))) {
                    state[static_cast<std::size_t>(i)] |= good;
                    changed = true;
                }
            }
        }
        std::size_t count = 0;
        body_stack.assign(1, target);
        while (!body_stack.empty()) {
            // Use the low bit of each aligned PC for the path's LR state.
            // A merge or loop reached later with a reloaded LR revisits
            // the suffix once, without charging the copy budget twice.
            const auto item = body_stack.back();
            const auto i = at(item & ~1ull);
            body_stack.pop_back();
            if (!is(i, good)) {
                partial = true;
                continue;
            }
            auto& s = state[static_cast<std::size_t>(i)];
            if (s & copied) {
                if (!(item & 1) || (s & reloaded)) continue;
            } else if (++count > fast_limit) return false;
            s |= copied;
            if (item & 1) s |= reloaded;
            const auto& pi = scan[static_cast<std::size_t>(i)];
            const auto check = (item & 1) | ((pi.writes >> 30) & 1u);
            if (pi.flow == Flow::jump || pi.flow == Flow::cond)
                body_stack.push_back(static_cast<std::uint64_t>(pi.inst.imm) | check);
            if (pi.flow == Flow::normal || pi.flow == Flow::cond) body_stack.push_back((pi.pc + 4) | check);
        }
        for (std::int32_t i = 0; i < n; ++i) {
            if (!is(i, copied)) continue;
            auto& pi = scan[static_cast<std::size_t>(i)];
            if (pi.inst.kind == Kind::ret && !is(i, reloaded)) pi.reads = 0;
            bodies.push_back(pi);
        }
        return count != 0;
    };
    const auto inline_body = [&](std::uint64_t target) -> std::int32_t {
        for (std::size_t k = 0; k < body_list.size(); ++k)
            if (body_list[k].target == target) return body_list[k].count ? static_cast<std::int32_t>(k) : -1;
        if (inlined_total >= kMaxInlinedPerRegion && fast_total >= kMaxFastPathsPerRegion) return -1;
        const unsigned limit = wide_inline ? std::max(overrides.inline_max, PlanOverrides::kOptimizedInlineMax) : overrides.inline_max;
        // Optimized translations (hot code): larger leaves, and local subroutines
        // inside a function (PlanOverrides::kOptimizedInlineMax).
        std::uint64_t lo = target, hi = target + 8ull * limit;
        InlineRejectEntry* neg_slot = nullptr;
        if (use_inline_reject_cache && (target & 3) == 0 && is_image_cached(target)) {
            neg_slot = &inline_reject_cache[((target >> 2) ^ (target >> 12)) & (kInlineRejectSlots - 1)];
            if (neg_slot->epoch == inline_reject_epoch && neg_slot->target == target && neg_slot->limit == limit) {
                body_list.push_back({target, 0, 0});
                return -1;
            }
        }
        const auto first = static_cast<std::uint32_t>(bodies.size());
        std::uint32_t prefix = 0;
        bool try_partial = false;   // only after validating the callee bounds
        const auto reject = [&] {
            if (try_partial && !overrides.no_fast_paths) {
                bodies.resize(first);
                bool partial = false;
                if (fast_paths(target, lo, hi, partial)) {
                    const auto copied = static_cast<std::uint32_t>(bodies.size() - first);
                    body_list.push_back({target, first, copied, partial, true});
                    return static_cast<std::int32_t>(body_list.size() - 1);
                }
                prefix = 0;
            }
            // A leaf fast path may branch to a slow call or trap. Retain
            // the complete fallthrough path when the rest cannot be copied.
            // Branches beyond the copy become direct exits with x30 set by BL.
            bodies.resize(first + prefix);
            body_list.push_back({target, first, prefix, prefix != 0});
            if (prefix == 0 && neg_slot) {
                neg_slot->target = target;
                neg_slot->epoch = inline_reject_epoch;
                neg_slot->limit = limit;
            }
            return prefix ? static_cast<std::int32_t>(body_list.size() - 1) : std::int32_t{-1};
        };
        if ((target & 3) != 0) return reject();
        {
            std::uint64_t b = 0, e = 0;
            if (code.function_bounds(target, b, e)) {
                if (e <= b || target >= e) return reject();
                if (b != target && !wide_inline) return reject();              // a local subroutine: optimized only
                if (b == target && e - b > 64ull * limit) return reject();     // a function far too big
                hi = e;
            }
        }
        try_partial = true;
        body_stack.clear();
        body_stack.push_back(target);
        bool has_return_or_stub = false;
        bool leaves = false;   // tail calls: they return to the caller through the dispatcher
        bool straight = true;
        bool sorted_ok = true;
        std::uint64_t tail_lo = 0, tail_hi = 0;
        std::uint64_t prev_body_pc = 0;
        while (!body_stack.empty()) {
            const auto pc = body_stack.back();
            body_stack.pop_back();
            if (!straight) {
                bool seen = false;
                for (std::uint32_t k = first; k < bodies.size() && !seen; ++k) seen = bodies[k].pc == pc;
                if (seen) continue;
            }
            if (bodies.size() - first >= limit) return reject();
            std::uint32_t word = 0;
            if (!code.read(pc, word)) return reject();
            if (bodies.size() > first && pc <= prev_body_pc) sorted_ok = false;
            prev_body_pc = pc;
            PlanInst& pi = bodies.emplace_back();
            describe_inst(pi, pc, word);
            // A mandatory call ends every call-free path. Do not decode
            // the same prefix again in fast_paths. A pending branch arm,
            // however, might still reach a RET without making this call.
            if (pi.flow == Flow::call && straight && body_stack.empty()) {
                try_partial = false;
                return reject();
            }
            const bool is_ret = pi.inst.kind == Kind::ret && pi.inst.rn == 30;
            if (pi.conservative_writes || (((pi.reads | pi.writes) >> 30) & 1u) != 0u) {
                if (!is_ret || (pi.writes >> 30) & 1u) return reject();   // the body uses x30 itself
            }
            const auto t = static_cast<std::uint64_t>(pi.inst.imm);
            const auto inside = [&](std::uint64_t a) {
                return ((a >= lo && a < hi) || (a >= tail_lo && a < tail_hi)) && (a & 3) == 0;
            };
            switch (pi.flow) {
            case Flow::normal:
                if (pc + 4 == hi) {
                    if (const auto end = tail_end(pc, hi, true)) hi = end;
                }
                if (!inside(pc + 4)) return reject();   // falls out of the body
                body_stack.push_back(pc + 4);
                break;
            case Flow::jump:
                straight = false;
                if (!inside(t) && !tail_hi && pi.inst.kind == Kind::branch) {
                    const auto end = tail_end(pc, t, false);
                    if (end && (t >= hi || end <= lo)) {
                        tail_lo = t;
                        tail_hi = end;
                    }
                }
                if (inside(t)) body_stack.push_back(t);
                else leaves = !overrides.no_fast_paths;   // a tail call: a direct exit
                break;
            case Flow::cond:
                if (inside(t)) body_stack.push_back(t);
                else leaves = !overrides.no_fast_paths;
                if (!inside(pc + 4)) return reject();
                body_stack.push_back(pc + 4);
                break;
            case Flow::indirect:
                // Mach-O import stub. Copy all three instructions, including
                // the faulting read of the mutable binding. The final BR
                // dispatches with the caller's link address and inline cache.
                if (!is_ret && bodies.size() == first + 3 && body_stack.empty() &&
                    pi.pc == target + 8 && pi.inst.kind == Kind::branch_reg && pi.inst.rn == 16 &&
                    (bodies[first].inst.word & 0x9f00001fu) == 0x90000010u &&       // ADRP x16
                    (bodies[first + 1].inst.word & 0xffc003ffu) == 0xf9400210u &&   // LDR x16, [x16, #off]
                    codegen_on(knob_hw_rsb)) {
                    has_return_or_stub = true;
                    break;
                }
                if (!is_ret) return reject();
                // Fallthrough is visited first, so up to the first jump or
                // return we have a contiguous, already sorted prefix.
                // Keep one side exit and a short fast path. Out-of-line
                // returns use the lookup path, so avoid duplicating a
                // branch tree or a large body at every call site.
                if (straight && body_stack.size() == 1 && bodies.size() - first <= 8)
                    prefix = static_cast<std::uint32_t>(bodies.size() - first);
                straight = false;
                has_return_or_stub = true;
                break;
            default: return reject();   // calls, SVC, traps, interpret exits
            }
        }
        if (!has_return_or_stub) return reject();
        if (!sorted_ok) {
            // Unsigned distance lays a lower-address peer after the entire
            // wrapper, keeping both straight-line runs intact (find_in).
            std::sort(bodies.begin() + first, bodies.end(), [target](const PlanInst& a, const PlanInst& b) {
                return a.pc - target < b.pc - target;
            });
        }
        body_list.push_back({target, first, static_cast<std::uint32_t>(bodies.size() - first), leaves});
        return static_cast<std::int32_t>(body_list.size() - 1);
    };

    // Jump tables found at BRs (switch dispatch): their targets are followed
    // like branch targets. A region holding one may grow to kTableRegionScale
    // times the instruction limit (interpreter loops: one region per switch).
    struct FoundTable {
        std::uint64_t br_pc;
        std::uint32_t first, count;
        std::uint8_t index_reg;
        bool by_target;
        bool straight_bound;
        bool need_zext32;
        std::int8_t table_reg;
        std::uint64_t table_addr;
        std::uint64_t bound_pc;
        bool whole;                   // tier 2: Plan::whole_switch, every target followed
    };
    thread_local std::vector<FoundTable> found_tables;
    thread_local std::vector<std::uint64_t> found_pcs;
    // BRs on table shadows (PlanInst::shadow_base), unless a table takes them.
    struct FoundShadow {
        std::uint64_t br_pc;
        std::int8_t base, index;
        bool index32;
        std::uint8_t rshift, sub_stride;
    };
    thread_local std::vector<FoundShadow> found_shadows;
    // Switches too wide for a host table (Plan::wide_switches).
    struct FoundWide {
        std::uint64_t br_pc;
        std::int8_t index;            // -1: not usable at the BR
        std::uint8_t rshift;
        WideSwitch info;
    };
    thread_local std::vector<FoundWide> found_wide;
    found_shadows.clear();
    found_wide.clear();
    found_tables.clear();
    found_pcs.clear();
    plan.tables.clear();
    plan.table_pcs.clear();
    plan.table_targets.clear();
    plan.wide_switches.clear();
    plan.whole_switch = false;
    constexpr unsigned kTableRegionScale = 4;
    constexpr unsigned kTableRegionMax = 16384;
    std::size_t insn_limit = max_insts;
    // A region may cover its whole .pdata function (up to kTableRegionMax
    // instructions) rather than the first max_instructions it finds. Cut at
    // the limit, a large function was translated again from every exit into
    // its untranslated part, and the depth-first walk of each such region
    // re-covered most of the first one: Classroom's integrate_surface had
    // two hot regions sharing 93% of their 4096 instructions. Not for a
    // first-tier budget below the limit (lazy experiments), small limits
    // (tests that force region splits), nor with TRANSMUTE_FX_CORE=oldcap.
    const bool whole_function = !overrides.old_cap && max_insts == full_insts && full_insts >= 1024;
    const auto function_limit = [&] {
        return std::max<std::size_t>(max_insts, std::min<std::uint64_t>(kTableRegionMax, (bound_end - bound_begin) / 4));
    };
    if (function_bounded && whole_function) insn_limit = function_limit();
    // At most one additional straight tail per main region. Never widen
    // the whole discovery window across unrelated code between functions.
    std::uint64_t peer_begin = 0, peer_end = 0, epilogue_end = 0;
    std::uint64_t switch_table_begin = 0, switch_table_end = 0;   // Plan::whole_switch: the last one's table

    stack.push_back(guest_pc);
    while (!stack.empty() && plan.insts.size() < insn_limit) {
        auto item = stack.back();
        stack.pop_back();
        for (;;) {
            const auto pc = item & ~kCheckEntry;
            bool seen;
            const auto slot = visited.find_slot(pc, &seen);   // insert_at below: no insertion in between
            if (seen) break;
            if (pc != guest_pc && ((pc & 3) != 0 ||
                ((pc < bound_begin || pc >= bound_end) && (pc < peer_begin || pc >= peer_end)))) break;
            // The code before a whole switch's table often ends in a call that
            // does not return; what follows it is no code.
            if (pc >= switch_table_begin && pc < switch_table_end) break;
            if (pc != guest_pc && (item & kCheckEntry) && code.has_entry(pc)) break;
            std::uint32_t word = 0;
            if (!code.read(pc, word)) {
                if (pc == guest_pc) throw std::runtime_error("translate_region: guest pc is not readable");
                break;
            }
            visited.insert_at(slot, pc);
            min_pc = std::min(min_pc, pc);
            max_pc = std::max(max_pc, pc);
            PlanInst& pi = plan.insts.emplace_back();
            describe_inst(pi, pc, word);
            if (pi.flow == Flow::interpret) ++plan.interpret_count;
            const auto target = static_cast<std::uint64_t>(pi.inst.imm);
            if (pi.flow == Flow::call && pi.inst.kind == Kind::branch_link && inline_on &&
                (inlined_total < tiny_limit || fast_total < kMaxFastPathsPerRegion)) {
                const auto body = inline_body(target);
                const auto count = body < 0 ? 0u : body_list[static_cast<std::size_t>(body)].count;
                const bool fast = body >= 0 && body_list[static_cast<std::size_t>(body)].fast;
                const bool tiny = wide_inline && count && count <= 4 && !body_list[body].partial &&
                                  bodies[body_list[body].first + count - 1].inst.kind == Kind::ret;
                if (body >= 0 && defer_inline) {
                    deferred_inline = true;   // tier 0 stays a plain call; the tier-1 translation inlines it
                } else if (body >= 0 && (fast ? fast_total + count <= kMaxFastPathsPerRegion
                                              : inlined_total + count <= (tiny ? tiny_limit : kMaxInlinedPerRegion))) {
                    (fast ? fast_total : inlined_total) += count;
                    pi.inline_call = true;
                    pi.inline_body = body;
                    pi.link_pc = pc + 4;
                    pi.flow = Flow::normal;   // falls into the callee copy (edges set below)
                    // The copy falls through to the code after the call: an
                    // entry of another region there is no reason to stop (it
                    // would store the whole state on every return).
                    if (pc + 4 >= bound_begin && pc + 4 < bound_end) {
                        if (plan.insts.size() >= insn_limit) {
                            stack.push_back(pc + 4);
                            break;
                        }
                        item = pc + 4;
                        continue;
                    }
                    break;
                }
            }
            switch (pi.flow) {
            case Flow::normal:
                if (function_bounded && pc + 4 == bound_end && wide_inline && !code.has_entry(bound_end)) {
                    if (const auto end = tail_end(pc, bound_end, true)) bound_end = epilogue_end = end;
                }
                if (plan.insts.size() >= insn_limit) {
                    stack.push_back(pc + 4);
                    break;
                }
                item = pc + 4;
                continue;
            case Flow::jump:
                if (function_bounded && pc + 4 == bound_end && !peer_end && wide_inline && pi.inst.kind == Kind::branch &&
                    (target < bound_begin || target >= bound_end) && !code.has_entry(target)) {
                    const auto end = tail_end(pc, target, false);
                    if (end && (target >= bound_end || end <= bound_begin)) {
                        peer_begin = target;
                        peer_end = end;
                    }
                }
                // A public entry can be a single B immediately before the
                // unwind range. Keep the branch as the root (and dependency)
                // and follow the usual checked edge, including has_entry.
                // Require one image page: CodeSource exposes no module id.
                if (pc == guest_pc && !function_bounded && whole_function && pi.inst.kind == Kind::branch &&
                    target == pc + 4 &&
                    (pc >> 12) == (target >> 12) && code.image_code(pc) && code.image_code(target)) {
                    std::uint64_t b, e;
                    if (code.function_bounds(target, b, e) && b == target && e > b && (e & 3) == 0) {
                        bound_begin = pc;
                        bound_end = e;
                        function_bounded = true;
                        insn_limit = function_limit();
                    }
                }
                if (plan.insts.size() >= insn_limit) {
                    stack.push_back(target | kCheckEntry);
                    break;
                }
                item = target | kCheckEntry;
                continue;
            case Flow::cond:
                stack.push_back(target | kCheckEntry);
                if (plan.insts.size() >= insn_limit) {
                    stack.push_back(pc + 4);
                    break;
                }
                item = pc + 4;
                continue;
            case Flow::call:
                // First tier: code after a call runs only once the call returns
                // here; it becomes its own region then (the RSB entry is a direct
                // exit, linked to it).
                if (lazy && options.lazy_split_calls) {
                    skipped_continuation |= pc + 4 >= bound_begin && pc + 4 < bound_end;
                    break;
                }
                [[fallthrough]];
            case Flow::svc:
                if (pc + 4 >= bound_begin && pc + 4 < bound_end) {
                    continuations.push_back(pc + 4);
                    if (plan.insts.size() >= insn_limit) {
                        stack.push_back((pc + 4) | kCheckEntry);
                        break;
                    }
                    item = (pc + 4) | kCheckEntry;
                    continue;
                }
                break;
            case Flow::interpret:
                // Stop walking past consecutive undecodable words in unbounded JIT code
                // (e.g. V8 constant pools / safepoint metadata after deopt BL tables).
                if (!function_bounded && !any_undescribed_family && plan.interpret_count >= 2 &&
                    plan.insts.size() >= 2 && plan.insts[plan.insts.size() - 2].pc + 4 == pc &&
                    plan.insts[plan.insts.size() - 2].flow == Flow::interpret)
                    break;
                if (pc + 4 >= bound_begin && pc + 4 < bound_end) {
                    continuations.push_back(pc + 4);
                    if (plan.insts.size() >= insn_limit) {
                        stack.push_back((pc + 4) | kCheckEntry);
                        break;
                    }
                    item = (pc + 4) | kCheckEntry;
                    continue;
                }
                break;
            case Flow::indirect:
                if (pi.inst.kind == Kind::branch_reg && !overrides.no_shadows) {
                    FoundShadow s{pc, -1, -1, false, 0, 0};
                    const char* why =
                        match_shadow_load(pc, pi.inst.rn, code, s.base, s.index, s.index32, s.rshift, s.sub_stride);
                    // Restrict table_shadow to direct stride-8 dispatch tables
                    // (e.g. interpreter bytecode tables, sub_stride == 0); strided
                    // JIT dispatch tables (V8 JSDispatchTable) run faster via the
                    // 1-load direct-mapped lookup table without base reconstruction.
                    if (!why && s.sub_stride == 0) found_shadows.push_back(s);
                    static const bool trace = std::getenv("TRANSMUTE_FX_TRACE_TABLES") != nullptr;
                    if (trace && !why)
                        std::fprintf(stderr, "table: br %llx: table shadow candidate (x%d, x%d%s rsh=%u sub=%u)\n",
                                     static_cast<unsigned long long>(pc), s.base, s.index, s.index32 ? " uxtw" : "",
                                     s.rshift, s.sub_stride);
                    else if (trace)
                        std::fprintf(stderr, "table: br %llx: no table shadow: %s\n", static_cast<unsigned long long>(pc), why);
                }
                if (pi.inst.kind == Kind::branch_reg && !overrides.no_tables) {
                    TableMatch m{};
                    const bool matched = match_table(pc, pi.inst.rn, code, m);
                    // Diagnostics: TRANSMUTE_FX_TRACE_TABLES=1 prints every BR (table or not).
                    static const bool trace_tables = std::getenv("TRANSMUTE_FX_TRACE_TABLES") != nullptr;
                    if (trace_tables)
                        std::fprintf(stderr, "table: br %llx %s %u entries\n", static_cast<unsigned long long>(pc),
                                     matched ? (m.absolute ? "matched label table" : m.by_target ? "matched by target" : "matched")
                                             : "not matched",
                                     matched ? m.count : 0u);
                    if (trace_tables && !matched && m.fail)
                        std::fprintf(stderr, "table: br %llx: %s\n", static_cast<unsigned long long>(pc), m.fail);
                    if (matched && m.absolute) {
                        // Label tables: the entries while they are guest code (within the bound, if
                        // any); a computed goto usually has no bound check at all.
                        const unsigned limit = m.count ? m.count : kMaxTableEntries;
                        unsigned k = 0;
                        std::uint32_t tbl_word = 0;
                        // A byte index can bound a tiny computed-goto table at
                        // 256. Adjacent arrays of function pointers also look
                        // like labels. Keep a compact cluster around the BR if
                        // the next pointer is separated by a large gap. Target
                        // dispatch still checks the loaded PC and falls back
                        // to the normal lookup for any omitted case.
                        // A compare against the entry count (Go's switches)
                        // leaves no doubt about the size: there, a cluster of
                        // under half the entries is only the first few cases,
                        // and the whole table is kept.
                        const bool sized = m.compared && m.index_live && !overrides.no_wide_switch;
                        unsigned cluster = 0;   // entries before the first large gap (0: none)
                        std::uint64_t lo = pc, hi = pc;
                        for (std::uint64_t t = 0; k < limit; ++k) {
                            if (!table_target(code, m, k, t) || (t & 3) != 0 || !code.read(t, tbl_word)) break;
                            if (cluster == 0 && k >= 2 && hi - lo <= kInlineCaseSpan &&
                                ((t > hi && t - hi > kInlineCaseSpan) || (t < lo && lo - t > kInlineCaseSpan))) {
                                cluster = k;
                                if (!sized) break;
                            }
                            lo = std::min(lo, t);
                            hi = std::max(hi, t);
                        }
                        if (cluster != 0 && (k != m.count || cluster * 2 >= m.count)) k = cluster;
                        m.count = k >= 2 ? k : 0;
                        if (trace_tables && m.count == 0)
                            std::fprintf(stderr, "table: br %llx: label table without code entries\n", static_cast<unsigned long long>(pc));
                    } else if (matched && m.count == 0 && bound_end != ~0ULL && m.table >= bound_begin && m.table < bound_end) {
                        // No bound in sight (checked elsewhere): MSVC places the
                        // tables after the function's code, so entries run while
                        // they point into the function below the table.
                        unsigned k = 0;
                        for (std::uint64_t t = 0; k < kMaxTableEntries; ++k)
                            if (!table_target(code, m, k, t) || (t & 3) != 0 || t < bound_begin || t >= m.table) break;
                        m.count = k >= 2 ? k : 0;
                    }
                    if (matched && m.count != 0) {
                        const auto first = static_cast<std::uint32_t>(found_pcs.size());
                        unsigned inside = 0, bounded = 0;
                        bool ok = true;
                        const bool image_unbounded = !function_bounded && code.image_code(pc);
                        for (unsigned k = 0; k < m.count && ok; ++k) {
                            std::uint64_t t = 0;
                            ok = table_target(code, m, k, t);
                            found_pcs.push_back(t);
                            if (!ok || (t & 3) != 0) continue;
                            const bool in_bounds = t >= bound_begin && t < bound_end;
                            const bool in_image_near =
                                image_unbounded && code.image_code(t) && (t >= pc ? t - pc : pc - t) < (256u << 10);
                            if (in_bounds || in_image_near) ++inside;
                            if (in_bounds) ++bounded;
                        }
                        if (!ok || inside * 2 < m.count) {   // not a table of this function
                            if (trace_tables)
                                std::fprintf(stderr, "table: br %llx: %s\n", static_cast<unsigned long long>(pc),
                                             ok ? "cases outside the function" : "table unreadable");
                            found_pcs.resize(first);
                            break;
                        }
                        thread_local std::vector<std::uint64_t> uniq_cases;
                        uniq_cases.clear();
                        uniq_cases.reserve(m.count);
                        for (unsigned k = 0; k < m.count; ++k)
                            if (const auto t = found_pcs[first + k]; (t & 3) == 0) uniq_cases.push_back(t);
                        std::sort(uniq_cases.begin(), uniq_cases.end());
                        uniq_cases.erase(std::unique(uniq_cases.begin(), uniq_cases.end()), uniq_cases.end());
                        const std::uint64_t case_span = uniq_cases.empty() ? 0 : uniq_cases.back() - uniq_cases.front();
                        // Large interpreter switches can recur in many regions.
                        // A table plus one linkable exit per distinct handler
                        // costs several KiB each time. Such a switch goes through
                        // the thread's table shadow (WideSwitch), or, with
                        // nowideswitch, is an ordinary BR on the computed guest PC.
                        // Small target sets and compact in-region loops still
                        // benefit from the table, even with many repeated entries.
                        const bool wide = case_span > kInlineCaseSpan;
                        const bool many = wide && uniq_cases.size() > kMaxWideCaseExits;
                        // by_target: the dense host table spans the aligned case pcs.
                        const bool too_far = m.by_target && (uniq_cases.empty() || case_span >= kMaxTargetSpan);
                        const bool shadowed = m.index_live && !overrides.no_wide_switch;
                        // No .pdata, and every case inside the synthetic window: that
                        // already limits the walk, and stands in for the function.
                        const bool in_window = !function_bounded && bound_end != ~0ULL && bounded == m.count;
                        // An interpreter function: one tier-2 region for all of it
                        // (Plan::whole_switch). The index form has no span limit and,
                        // as it compares the target too, fits any table whose index
                        // is still there, scaled or not.
                        const bool indexed = m.index_live && !m.byte_index;
                        if (many && inside == m.count && (indexed || !too_far) && tier2 && (function_bounded || in_window) &&
                            !overrides.no_whole_switch && !overrides.table_exits && !overrides.old_cap &&
                            full_insts >= 1024 && (bound_end - bound_begin) / 4 <= kMaxWholeSwitch) {
                            plan.whole_switch = true;
                            if (trace_tables)
                                std::fprintf(stderr, "table: br %llx: %zu handlers over %llu bytes: whole function%s\n",
                                             static_cast<unsigned long long>(pc), uniq_cases.size(),
                                             static_cast<unsigned long long>(case_span),
                                             plan.optimize ? "" : " at tier 2");
                            if (plan.optimize) {
                                found_tables.push_back({pc, first, m.count, m.index_reg, !indexed, m.straight_bound,
                                                        m.need_zext32, m.table_reg, m.table, m.bound_pc, true});
                                switch_table_begin = m.table;
                                switch_table_end = m.table + (std::uint64_t{m.count} << m.size);
                                // The start last: calls enter there, whichever handler got hot first.
                                // (A window's first address starts nothing.)
                                if (function_bounded) stack.push_back(bound_begin | kCheckEntry);
                                else insn_limit = function_limit();
                                for (auto k = uniq_cases.size(); k-- > 0;) stack.push_back(uniq_cases[k] | kCheckEntry);
                                break;
                            }
                        }
                        if (too_far || (many && !overrides.table_exits && (!m.by_target || shadowed))) {
                            if (trace_tables)
                                std::fprintf(stderr, "table: br %llx: %zu handlers over %llu bytes: %s\n",
                                             static_cast<unsigned long long>(pc), uniq_cases.size(),
                                             static_cast<unsigned long long>(case_span),
                                             shadowed ? "table shadow" : "no host table");
                            // Without its index at the BR (the load overwrote it) a switch
                            // with this many handlers still skips the inline cache.
                            if (!overrides.no_wide_switch && !uniq_cases.empty() && (m.index_live || many))
                                found_wide.push_back({pc, static_cast<std::int8_t>(m.index_live ? m.index_reg : -1),
                                                      static_cast<std::uint8_t>(m.byte_index ? 3 : 0),
                                                      {m.table, m.count, static_cast<std::uint32_t>(uniq_cases.size())}});
                            found_pcs.resize(first);
                            break;
                        }
                        found_tables.push_back({pc, first, m.count, m.index_reg, m.by_target, m.straight_bound,
                                                m.need_zext32, m.table_reg, m.table, m.bound_pc, false});
                        if (overrides.table_exits) break;   // every entry a linkable direct exit (cases are own regions)
                        std::uint64_t max_case_gap = 0;
                        for (std::size_t k = 1; k < uniq_cases.size(); ++k)
                            max_case_gap = std::max(max_case_gap, uniq_cases[k] - uniq_cases[k - 1]);
                        // Inline compact switches (e.g. tight dispatch loops) directly into
                        // the region; keep wide/deep C++ switches or switches with large arms
                        // as linkable direct exits so cold arms do not bloat L1i or dilute
                        // loop register-pin weights.
                        const bool deep_switch = pc > guest_pc && (pc - guest_pc) > 256;
                        const bool compact = plan.insts.size() < 64 && !deep_switch && max_case_gap <= 256 && !wide;
                        // A case left out becomes a region of its own, with its own
                        // copy of the code after the switch: in gofmt (no .pdata) such
                        // functions were translated up to 3 times over. With the cases
                        // in the window, follow them like any other branch target.
                        if (!compact && !(in_window && whole_function)) break;
                        if (compact)
                            insn_limit = std::max<std::size_t>(insn_limit, std::min(kTableRegionMax, kTableRegionScale * max_insts));
                        // Pushed in reverse: the depth-first walk then lays out low cases first.
                        for (unsigned k = m.count; k-- > 0;) {
                            const auto t = found_pcs[first + k];
                            if ((t & 3) == 0 && t >= bound_begin && t < bound_end) stack.push_back(t | kCheckEntry);
                        }
                    }
                }
                break;
            case Flow::trap: break;
            }
            break;
        }
    }

    if (lazy) {
        // Cut short: a larger translation would cover more. The region is
        // tier 0 (counted, replaced once hot).
        bool truncated = !stack.empty() && max_insts < full_insts;
        if (!truncated && skipped_continuation) {
            for (const auto& pi : plan.insts) {
                if (pi.flow != Flow::call) continue;
                const auto next = pi.pc + 4;
                if (next < bound_begin || next >= bound_end || visited.contains(next)) continue;
                if (code.has_entry(next)) continue;   // covered by another region either way
                truncated = true;
                break;
            }
        }
        // TRANSMUTE_FX_CORE=inlinehot: a region that would inline calls is
        // tier 0 (counted); its tier-1 translation inlines them.
        plan.truncated = truncated || deferred_inline;
    }
    // Complete first-tier regions (including loop-free final handlers such as
    // V8 LoadIC/Call): enable fast single-pass dead-store elimination and
    // zero-cost GPR copy aliases without 2-pass re-JIT overhead.
    if (tier2 && !fast_tier0 && !plan.optimize && !plan.truncated) {
        if (!overrides.t2_no_dead && plan.insts.size() <= 2048) plan.t2_dead = true;
        if (!overrides.t2_no_galias && !overrides.no_galias) plan.t2_galias = true;
    }

    // Layout in guest address order. Regions are mostly dense in their pc
    // range: place instructions by (pc - min) / 4, which also gives O(1) pc ->
    // index lookups below. Sparse ones sort (pc, index) pairs, then permute
    // once (PlanInst is large; sorting it directly is dominated by moves).
    thread_local std::vector<std::int32_t> slot_of;   // (pc - min_pc) / 4 -> index (dense layout)
    const auto count = plan.insts.size();
    const std::uint64_t span = count ? (max_pc - min_pc) / 4 + 1 : 0;
    const bool dense = count != 0 && (min_pc & 3) == 0 && (max_pc & 3) == 0 && span <= 4 * count + 64;
    if (dense) {
        slot_of.assign(static_cast<std::size_t>(span), -1);
        for (std::uint32_t i = 0; i < count; ++i)
            slot_of[static_cast<std::size_t>((plan.insts[i].pc - min_pc) / 4)] = static_cast<std::int32_t>(i);
        bool in_order = true;
        std::int32_t next = 0;
        for (const auto i : slot_of) {
            if (i < 0) continue;
            in_order &= i == next;
            ++next;
        }
        if (!in_order) {
            sorted.resize(count);
            auto* dst = sorted.data();
            const auto* src = plan.insts.data();
            std::size_t out_i = 0;
            for (const auto i : slot_of)
                if (i >= 0) dst[out_i++] = src[static_cast<std::size_t>(i)];
            plan.insts.swap(sorted);
        }
        std::int32_t k = 0;
        for (auto& i : slot_of)
            if (i >= 0) i = k++;
    } else {
        order.clear();
        for (std::uint32_t i = 0; i < count; ++i) order.emplace_back(plan.insts[i].pc, i);
        bool in_order = true;
        for (std::size_t i = 1; i < order.size() && in_order; ++i) in_order = order[i - 1].first < order[i].first;
        if (!in_order) {
            std::sort(order.begin(), order.end());
            sorted.resize(count);
            auto* dst = sorted.data();
            const auto* src = plan.insts.data();
            for (std::size_t k = 0; k < count; ++k) dst[k] = src[order[k].second];
            plan.insts.swap(sorted);
        }
    }
    // Inlined callee copies follow their BL (segment k = k-th copy); main
    // indices are remapped. Each copy is sorted by unsigned distance from its start.
    thread_local std::vector<std::int32_t> remap;          // main index -> final index
    thread_local std::vector<std::uint64_t> main_pcs;      // sparse layout: main pcs (sorted)
    struct Segment {
        std::int32_t begin, count;
    };
    thread_local std::vector<Segment> segments;            // segments[k - 1]: copy k
    remap.clear();
    segments.clear();
    if (inlined_total + fast_total != 0) {
        if (!dense) {
            main_pcs.clear();
            for (const auto& pi : plan.insts) main_pcs.push_back(pi.pc);
        }
        sorted.resize(count + inlined_total + fast_total);
        auto* dst = sorted.data();
        std::size_t out_i = 0;
        remap.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            remap[i] = static_cast<std::int32_t>(out_i);
            dst[out_i++] = plan.insts[i];
            if (!plan.insts[i].inline_call) continue;
            const auto& body = body_list[static_cast<std::size_t>(plan.insts[i].inline_body)];
            const auto seg = static_cast<std::uint16_t>(segments.size() + 1);
            segments.push_back({static_cast<std::int32_t>(out_i), static_cast<std::int32_t>(body.count)});
            for (std::uint32_t k = 0; k < body.count; ++k) {
                PlanInst& copy = dst[out_i++];
                copy = bodies[body.first + k];
                copy.segment = seg;
                if (copy.inst.kind == Kind::ret && copy.flow == Flow::indirect) {
                    copy.inline_ret = true;
                    copy.link_pc = plan.insts[i].link_pc;
                    if (!body.fast) copy.reads = 0;   // whole leaf: LR is unchanged throughout
                    copy.may_fault = false;
                } else if (copy.inst.kind == Kind::branch_reg && copy.flow == Flow::indirect) {
                    copy.link_pc = plan.insts[i].link_pc;
                    copy.reads |= 1u << 30;
                }
            }
            ++plan.inlined_calls;
            plan.inlined_insts += body.count;
        }
        plan.insts.swap(sorted);
    }
    const auto find_index = [&](std::uint64_t pc) -> std::int32_t {
        std::int32_t k;
        if (!dense) {
            if (remap.empty()) return plan.find(pc);
            const auto it = std::lower_bound(main_pcs.begin(), main_pcs.end(), pc);
            if (it == main_pcs.end() || *it != pc) return -1;
            k = static_cast<std::int32_t>(it - main_pcs.begin());
        } else {
            if (pc < min_pc || pc > max_pc || (pc & 3) != 0) return -1;
            k = slot_of[static_cast<std::size_t>((pc - min_pc) / 4)];
        }
        return k < 0 || remap.empty() ? k : remap[static_cast<std::size_t>(k)];
    };
    // Branch target inside segment `seg` (0: the main region).
    const auto find_in = [&](std::uint16_t seg, std::uint64_t pc) -> std::int32_t {
        if (seg == 0) return find_index(pc);
        const auto& s = segments[seg - 1u];
        const auto start = plan.insts[s.begin].pc;
        std::int32_t lo = s.begin, hi = s.begin + s.count;
        while (lo < hi) {
            const auto mid = (lo + hi) / 2;
            if (plan.insts[static_cast<std::size_t>(mid)].pc - start < pc - start) lo = mid + 1;
            else hi = mid;
        }
        return lo < s.begin + s.count && plan.insts[static_cast<std::size_t>(lo)].pc == pc ? lo : -1;
    };
    const auto n = static_cast<std::int32_t>(plan.insts.size());
    plan.words.resize(plan.insts.size());
    for (std::int32_t i = 0; i < n; ++i) plan.words[i] = plan.insts[i].inst.word;
    plan.uses.resize(plan.insts.size());   // filled once leaders are known (below)

    const auto add_entry = [&](std::int32_t index) {
        if (index < 0 || plan.insts[index].entry) return;
        plan.insts[index].entry = true;
        plan.insts[index].leader = true;
        plan.insts[index].entry_slot = static_cast<std::int32_t>(plan.entries.size());
        plan.entries.push_back({index});
    };
    add_entry(find_index(guest_pc));

    // Jump tables: attach to their BR, resolve targets to instruction indices.
    for (const auto& ft : found_tables) {
        const auto br = find_index(ft.br_pc);
        if (br < 0) continue;
        auto& pi = plan.insts[static_cast<std::size_t>(br)];
        pi.table = static_cast<std::int32_t>(plan.tables.size());
        plan.tables.push_back({static_cast<std::uint32_t>(plan.table_pcs.size()), ft.count, ft.index_reg, ft.by_target,
                               ft.straight_bound, false, false, ft.table_reg, ft.table_addr, ft.whole});
        for (std::uint32_t k = 0; k < ft.count; ++k) {
            const auto t = found_pcs[ft.first + k];
            plan.table_pcs.push_back(t);
            plan.table_targets.push_back((t & 3) == 0 ? find_index(t) : -1);
        }
    }
    for (const auto& fs : found_shadows) {
        const auto br = find_index(fs.br_pc);
        if (br < 0) continue;
        auto& pi = plan.insts[static_cast<std::size_t>(br)];
        if (pi.table >= 0) continue;
        pi.shadow_base = fs.base;
        pi.shadow_index = fs.index;
        pi.shadow_index32 = fs.index32;
        pi.shadow_rshift = fs.rshift;
        pi.shadow_sub_stride = fs.sub_stride;
    }
    for (const auto& fw : found_wide) {   // over a shadow found for the same load (its key is a register)
        const auto br = find_index(fw.br_pc);
        if (br < 0) continue;
        auto& pi = plan.insts[static_cast<std::size_t>(br)];
        pi.wide_switch = static_cast<std::int16_t>(plan.wide_switches.size());
        plan.wide_switches.push_back(fw.info);
        pi.shadow_base = -1;
        pi.shadow_index = fw.index;
        pi.shadow_index32 = false;   // only the slot bits are used
        pi.shadow_rshift = fw.rshift;
        pi.shadow_sub_stride = 0;
    }

    thread_local std::vector<BackEdge> backward;
    backward.clear();
    const auto add_edge = [&](std::int32_t from, std::int32_t to) {
        auto& t = plan.insts[to];
        if (t.first_pred < 0) { t.first_pred = from; t.preds = 1; }
        else if (t.first_pred != from && t.preds < 2) t.preds = 2;
        if (from >= to) backward.emplace_back(from, to);
    };
    for (std::int32_t i = 0; i < n; ++i) {
        auto& pi = plan.insts[i];
        const auto target = static_cast<std::uint64_t>(pi.inst.imm);
        const auto next = (i + 1 < n && plan.insts[i + 1].pc == pi.pc + 4 && plan.insts[i + 1].segment == pi.segment)
                              ? i + 1 : -1;
        if (pi.inline_call) {
            pi.fall = i + 1;   // the callee copy (its first instruction is the target)
            // An uncopied slow arm can RET through the dispatcher. Publish
            // only the main-segment return PC, if discovered. The copied
            // RET still falls straight into it past the cold entry stub.
            if (const auto& body = body_list[static_cast<std::size_t>(pi.inline_body)]; body.partial) {
                const auto resume = find_index(pi.link_pc);
                add_entry(resume);
                for (std::uint32_t k = 1; k <= body.count; ++k) plan.insts[static_cast<std::size_t>(i) + k].resume = resume;
            }
        } else if (pi.segment && pi.inst.kind == Kind::branch_reg) {
            pi.continuation = find_index(pi.link_pc);
        } else if (pi.inline_ret) {
            // The continuation (main region): straight-line when laid out next.
            const auto c = find_index(pi.link_pc);
            if (pi.reads != 0) {   // x30 is compared first
                if (c < 0) {
                    pi.inline_ret = false;   // an ordinary RET
                } else {
                    pi.flow = Flow::cond;
                    pi.taken = c;
                }
            } else if (c == i + 1) {
                pi.flow = Flow::normal;
                pi.fall = c;
            } else {
                pi.flow = Flow::jump;
                pi.taken = c;   // -1: a direct exit to link_pc
            }
        } else {
            switch (pi.flow) {
            case Flow::normal: pi.fall = next; break;
            case Flow::jump: pi.taken = find_in(pi.segment, target); break;
            case Flow::cond:
                pi.taken = find_in(pi.segment, target);
                pi.fall = next;
                break;
            case Flow::call:
            case Flow::svc:
            case Flow::interpret:
                pi.continuation = next;
                break;
            default: break;
            }
        }
        if (pi.taken >= 0) {
            plan.insts[pi.taken].leader = true;
            add_edge(i, pi.taken);
        }
        if (pi.fall >= 0) add_edge(i, pi.fall);
        if (pi.table >= 0) {
            const auto& t = plan.tables[static_cast<std::size_t>(pi.table)];
            for (std::uint32_t k = 0; k < t.count; ++k) {
                const auto s = plan.table_targets[t.first + k];
                if (s < 0) continue;
                plan.insts[static_cast<std::size_t>(s)].leader = true;
                add_edge(i, s);
            }
        }
    }
    // Plan::whole_switch: the entries of the first-tier regions this one takes over.
    const auto switch_slots_begin = static_cast<std::int32_t>(plan.entries.size());
    for (const auto& ft : found_tables) {
        if (!ft.whole) continue;
        auto dispatch = find_index(ft.br_pc);
        while (!plan.insts[dispatch].leader && dispatch > 0 && plan.insts[dispatch - 1].fall == dispatch) --dispatch;
        add_entry(dispatch);
        if (function_bounded) add_entry(find_index(bound_begin));
        for (std::uint32_t k = 0; k < ft.count; ++k) add_entry(find_index(found_pcs[ft.first + k]));
    }
    const auto switch_slots_end = static_cast<std::int32_t>(plan.entries.size());
    for (std::int32_t i = 0; i < n; ++i) {
        if (plan.insts[i].continuation >= 0) add_entry(plan.insts[i].continuation);
        if (i > 0 && plan.insts[i - 1].fall != i) plan.insts[i].leader = true;
    }
    if (n > 0) plan.insts[0].leader = true;
    if (options.interrupt_checks && plan.entries.size() == 1 && (peer_end || epilogue_end)) {
        // Folding a previously external tail can turn the caller into a
        // pure RET leaf, which has no entry poll. Preserve a safe point on
        // that path: the peer may even return to the wrapper itself.
        const auto closed = [](const PlanInst& p) {
            if (p.flow == Flow::normal) return p.fall >= 0;
            if (p.flow == Flow::jump) return p.taken >= 0;
            if (p.flow == Flow::cond) return p.taken >= 0 && p.fall >= 0;
            return p.flow == Flow::indirect && p.inst.kind == Kind::ret && p.inst.rn == 30;
        };
        if (std::all_of(plan.insts.begin(), plan.insts.end(), closed))
            for (auto& p : plan.insts)
                if (!p.segment && p.inst.kind == Kind::ret && (p.pc + 4 == peer_end || p.pc + 4 == epilogue_end))
                    p.return_poll = true;
    } else if (options.interrupt_checks && plan.entries.size() > 1) {
        // A continuation is independently callable, even through an RSB
        // hit from another region. Follow all internal edges (including
        // switch cases and checked inline returns), never a call itself.
        // A return that has popped its frame needs no check: each one
        // raises SP, so a run of them ends with the stack. `BL f; RET`
        // without a frame returns to itself forever and keeps it.
        // rise: the least SP at an instruction, relative to those entries.
        constexpr std::int64_t kUnreached = std::numeric_limits<std::int64_t>::max();
        constexpr std::int64_t kUnknown = -(std::int64_t{1} << 48);
        constexpr unsigned kMaxPasses = 8;
        thread_local std::vector<std::int64_t> rise;
        rise.assign(static_cast<std::size_t>(n), kUnreached);
        for (std::size_t k = 1; k < plan.entries.size(); ++k) rise[static_cast<std::size_t>(plan.entries[k].index)] = 0;
        bool again = true;
        for (unsigned pass = 0; again && pass < kMaxPasses; ++pass) {
            again = false;
            for (std::int32_t i = 0; i < n; ++i) {
                if (rise[static_cast<std::size_t>(i)] == kUnreached) continue;
                std::int64_t step = 0;
                const auto out = sp_step(plan.insts[i], step) ? rise[static_cast<std::size_t>(i)] + step : kUnknown;
                plan.for_each_successor(i, [&](std::int32_t s) {
                    auto& r = rise[static_cast<std::size_t>(s)];
                    if (out >= r) return;
                    r = out;
                    again |= s <= i;
                });
            }
        }
        for (std::int32_t i = 0; i < n; ++i) {
            const auto r = rise[static_cast<std::size_t>(i)];
            if (r != kUnreached && (again || r <= 0)) plan.insts[i].return_poll = true;   // again: a loop lowers SP
        }
    }
    const bool back_edges = !backward.empty();   // dataflow needs iteration only with back edges
    plan.has_back_edges = back_edges;
    plan.min_back_target = n;
    plan.max_back_source = -1;
    if (back_edges) {
        for (const auto& [from, to] : backward) {
            plan.insts[static_cast<std::size_t>(to)].back_target = true;
            if (to < plan.min_back_target) plan.min_back_target = to;
            if (from > plan.max_back_source) plan.max_back_source = from;
        }
        mark_loop_headers(plan, backward);
    }
    // A handler's region usually has no loop to count (the loop is the
    // interpreter's, through the shadow): count its entries, so that the
    // hottest one brings the whole function in and replaces the others.
    if (plan.whole_switch && plan.count_hot &&
        std::none_of(plan.insts.begin(), plan.insts.end(), [](const PlanInst& pi) { return pi.loop_header; }))
        plan.truncated = true;
    // A handler can also be entered with unrelated values in the copy
    // destinations. Give the table edge its own short, straight-line prefix
    // and join the ordinary entry at a real block boundary. Never skip an
    // interrupt check, cross a leader, or duplicate calls, flags or families.
    if (plan.whole_switch && plan.optimize && plan.carry && plan.reg_cache && plan.write_back &&
        plan.fault_maps && plan.wb_fault_flush && plan.cold_layout) {
        for (std::int32_t br = 0; br < n; ++br) {
            if (plan.insts[br].table < 0) continue;
            auto& tbl = plan.tables[plan.insts[br].table];
            if (!tbl.whole) continue;
            tbl.carry = std::all_of(plan.table_targets.begin() + tbl.first,
                                    plan.table_targets.begin() + tbl.first + tbl.count,
                                    [](auto target) { return target >= 0; });
            if (!tbl.carry || !plan.t2_galias || overrides.no_pins) continue;
            bool copies = false;
            for (auto j = br; j > 0 && !plan.insts[j].leader; --j) {
                const auto& d = plan.insts[j - 1].inst;
                if (d.kind == Kind::logic_shift && d.sf && d.op == 1 && !d.invert && d.rn == 31 && !d.amount) {
                    copies = true;
                    break;
                }
            }
            if (!copies) continue;
            for (std::uint32_t k = 0; k < tbl.count; ++k) {
                const auto t = plan.table_targets[tbl.first + k];
                auto& first = plan.insts[t];
                if (t <= br || first.loop_header || first.switch_prefix) continue;
                auto j = t;
                while (j < n && j - t < 8) {
                    const auto& p = plan.insts[j];
                    if ((j != t && p.leader) || p.flow != Flow::normal || p.fall != j + 1 || p.inline_call ||
                        p.inline_ret || p.reads_flags || p.writes_flags || p.inst.kind == Kind::unknown ||
                        p.conservative_writes || p.vreads || p.vwrites) break;
                    ++j;
                }
                if (j == t) continue;
                first.switch_prefix = static_cast<std::uint8_t>(j - t);
                plan.insts[j].leader = true;
            }
        }
    }
    bool has_vec = false;
    for (std::int32_t i = 0; i < n; ++i) {
        auto& pi = plan.insts[i];
        // A block whose only predecessor precedes it in layout inherits the
        // predecessor's exact flags state (no materialization on the edge).
        pi.inherit_flags = pi.leader && !pi.entry && pi.preds == 1 && pi.first_pred < i;
        if (pi.leader) ++plan.blocks;
        if ((pi.vreads | pi.vwrites) != 0) has_vec = true;
        const auto bits = static_cast<std::uint8_t>(
            (pi.leader ? kUseLeader : 0) | (pi.flow == Flow::interpret || pi.conservative_writes ? kUseOpaque : 0) |
            (pi.flow == Flow::normal || pi.flow == Flow::cond ? kUseStraight : 0) |
            (pi.flow == Flow::normal ? kUseNormal : 0));
        plan.uses[static_cast<std::size_t>(i)] = {pi.reads, pi.writes, pi.vreads, pi.vwrites, bits};
    }
    plan.has_vec = has_vec;

    // Verify JumpTable::proven_bounded after leaders/entries are finalized:
    // no entry or branch target may land between the bound check and the BR,
    // and every table entry must be representable in the host jump table.
    for (std::size_t ti = 0; ti < found_tables.size(); ++ti) {
        const auto& ft = found_tables[ti];
        const auto br = find_index(ft.br_pc);
        if (br < 0) continue;
        const auto tbl_idx = plan.insts[static_cast<std::size_t>(br)].table;
        if (tbl_idx < 0) continue;
        auto& tbl = plan.tables[static_cast<std::size_t>(tbl_idx)];
        if (!tbl.proven_bounded) continue;
        const auto bidx = find_index(ft.bound_pc);
        bool ok = bidx >= 0 && bidx < br;
        bool need_guard64 = false;
        if (ok && ft.need_zext32 && !(ext_facts(plan, br, ft.index_reg) & ext_zero32)) {
            if (!tbl.by_target && tbl.count <= 0x7fffffffu) need_guard64 = true;
            else ok = false;
        }
        for (std::int32_t j = bidx; ok && j < br; ++j) {
            const auto& pj = plan.insts[static_cast<std::size_t>(j)];
            const auto& nxt = plan.insts[static_cast<std::size_t>(j + 1)];
            if (pj.fall != j + 1 || nxt.entry || nxt.leader || nxt.pc != pj.pc + 4 || pj.conservative_writes) ok = false;
            if (!code.image_code(pj.pc)) ok = false;
        }
        for (std::uint32_t k = 0; ok && k < tbl.count; ++k) {
            const auto tpc = plan.table_pcs[tbl.first + k];
            if ((tpc & 3) != 0) ok = false;
            if (!tbl.by_target) {
                const auto rel = static_cast<std::int64_t>(tpc - plan.start);
                if (rel != static_cast<std::int32_t>(rel)) ok = false;
            }
        }
        tbl.proven_bounded = ok;
        tbl.guard_index64 = ok && need_guard64;
    }

    // Flags liveness (backward). Exits treat flags as live, except calls and
    // returns: AAPCS64 leaves NZCV undefined on entry to and return from a
    // public interface, so compiled code never passes flags through BL/BLR or
    // RET (TranslateOptions::abi_flags; PlanOverrides::exact_flags restores
    // the strict model).
    // (Fields start false/0 from construction. Without back edges every
    // successor follows in layout, so one pass in the right direction is the
    // fixed point.)
    // TRANSMUTE_FX_CORE=abiflags (opt-in measurement knob, core_isel.hpp) turns
    // the AAPCS64 model on without TranslateOptions.
    const bool strict_flags = overrides.exact_flags ||
                              !(options.abi_flags || (core::codegen_p2_knob_bits() & core::knob_abi_flags) != 0);
    // TRANSMUTE_FX_CORE=brdeadflags (opt-in, core_isel.hpp): a BR that does
    // not look intra-function is flag-dead too. Tail calls, veneers and
    // interpreter dispatch enter code that cannot assume incoming flags; a
    // recognised switch table or an ADR/ADRP in the BR's block (clang switch
    // tables, computed gotos) keeps them live.
    const bool br_flags_dead = !strict_flags && (core::codegen_p2_knob_bits() & core::knob_br_flags_dead) != 0;
    const auto br_live = [&](std::int32_t i) {
        if (!br_flags_dead || plan.insts[i].table >= 0 || plan.insts[i].wide_switch >= 0) return true;
        for (std::int32_t j = i; j >= 0; --j) {
            if (plan.insts[j].inst.kind == Kind::adr) return true;
            if (plan.insts[j].leader) break;
        }
        return false;
    };
    // An exit to a known target that writes NZCV before reading it
    // (target_flags_dead: p1's scan of image code) is flag-dead, also under
    // exact flags. Each target is asked once (the loop revisits exits).
    // TRANSMUTE_FX_CORE=nodeadtargets (core_isel.hpp) keeps every such exit live.
    const bool dead_targets = (core::codegen_p2_knob_bits() & core::knob_no_dead_targets) == 0;
    thread_local std::vector<std::pair<std::uint64_t, bool>> dead_memo;
    dead_memo.clear();
    const auto exit_live = [&](std::uint64_t target) {
        if (!dead_targets) return true;
        if (!is_image_cached(target)) return true;
        for (const auto& [pc, dead] : dead_memo)
            if (pc == target) return !dead;
        const bool dead = target_flags_dead(code, target, plan);
        dead_memo.emplace_back(target, dead);
        return !dead;
    };
    const auto direct = [](const PlanInst& pi) {
        const auto k = pi.inst.kind;
        return k == Kind::branch || k == Kind::branch_cond || k == Kind::compare_branch || k == Kind::test_branch;
    };
    // The out-of-region side of a jump, conditional branch or region cut.
    const auto taken_exit = [&](const PlanInst& pi) {
        return direct(pi) ? exit_live(static_cast<std::uint64_t>(pi.inst.imm)) : true;
    };
    // (A checked RET of an inlined callee returns there instead.)
    const auto fall_exit = [&](const PlanInst& pi) { return pi.inline_ret ? strict_flags : exit_live(pi.pc + 4); };
    for (std::int32_t pass_start = n - 1, pass = 0;; ++pass) {
        bool back_changed = false;
        for (std::int32_t i = pass_start; i >= 0; --i) {
            auto& pi = plan.insts[i];
            bool out = false;
            switch (pi.flow) {
            case Flow::normal: out = pi.fall < 0 ? fall_exit(pi) : plan.insts[pi.fall].flags_live_in; break;
            case Flow::jump: out = pi.taken < 0 ? taken_exit(pi) : plan.insts[pi.taken].flags_live_in; break;
            case Flow::cond:
                out = (pi.taken < 0 ? taken_exit(pi) : plan.insts[pi.taken].flags_live_in) ||
                      (pi.fall < 0 ? fall_exit(pi) : plan.insts[pi.fall].flags_live_in);
                break;
            case Flow::call:
                out = strict_flags && (pi.inst.kind != Kind::branch_link || exit_live(static_cast<std::uint64_t>(pi.inst.imm)));
                break;
            case Flow::indirect:
                if (pi.table >= 0) {
                    auto& tbl = plan.tables[static_cast<std::size_t>(pi.table)];
                    bool cases_live = false;
                    for (std::uint32_t k = 0; k < tbl.count && !cases_live; ++k) {
                        const auto s = plan.table_targets[tbl.first + k];
                        cases_live = s >= 0 ? plan.insts[static_cast<std::size_t>(s)].flags_live_in
                                            : exit_live(plan.table_pcs[tbl.first + k]);
                    }
                    tbl.cases_flags_dead = !cases_live;
                    // Both dispatch forms in e_table_branch can miss even for
                    // a proven index bound. The dynamic target may read NZCV.
                    out = true;
                } else {
                    out = strict_flags || (pi.inst.kind != Kind::ret && br_live(i));
                }
                break;
            default: out = true; break;
            }
            const bool in = pi.reads_flags || (out && !pi.writes_flags);
            if (in != pi.flags_live_in || out != pi.flags_live_out) {
                if (pi.back_target && in != pi.flags_live_in) back_changed = true;
                pi.flags_live_in = in;
                pi.flags_live_out = out;
            }
        }
        if (!back_changed || !back_edges) break;
        if (pass == 0) pass_start = plan.max_back_source;
    }

    // Possibly-dirty guest registers (forward). Entries start clean.
    // Skipped in fast_tier0: only global convention registers are pinned,
    // which are never loaded/flushed on intra-region exits and always
    // included in interrupt/tier-up flushes.
    if (!fast_tier0) {
        for (std::int32_t pass_start = 0, pass = 0;; ++pass) {
            bool back_changed = false;
            for (std::int32_t i = pass_start; i < n; ++i) {
                const auto& pi = plan.insts[i];
                const auto out = pi.dirty_in | pi.writes;
                const auto vout = pi.vdirty_in | pi.vwrites;
                if ((out | vout) == 0) continue;
                const auto prop = [&](std::int32_t s) {
                    auto& t = plan.insts[static_cast<std::size_t>(s)];
                    if ((t.dirty_in | out) != t.dirty_in || (t.vdirty_in | vout) != t.vdirty_in) {
                        t.dirty_in |= out;
                        t.vdirty_in |= vout;
                        if (s <= i) back_changed = true;
                    }
                };
                if (pi.fall >= 0) prop(pi.fall);
                if (pi.taken >= 0) prop(pi.taken);
                if (pi.table >= 0) {
                    const auto& tbl = plan.tables[static_cast<std::size_t>(pi.table)];
                    for (std::uint32_t k = 0; k < tbl.count; ++k)
                        if (const auto s = plan.table_targets[tbl.first + k]; s >= 0) prop(s);
                }
            }
            if (!back_changed || !back_edges) break;
            if (pass == 0) pass_start = plan.min_back_target;
        }
    }

    // Region-static pinning: hottest guest registers (loop-weighted).
    std::fill(std::begin(plan.pin_host), std::end(plan.pin_host), static_cast<std::int8_t>(-1));
    std::fill(std::begin(plan.vpin_host), std::end(plan.vpin_host), static_cast<std::int8_t>(-1));
    plan.pinned = 0;
    plan.pin_hosts = 0;
    plan.extra_pins = false;
    plan.vpinned = 0;
    plan.vpin_hosts = 0;
    const auto& conv = translator_register_convention();
    plan.globals = 0;
    plan.evicted = conv.guest_mask;   // without pins: every convention register lives in the context
    plan.vglobals = 0;
    plan.vevicted = conv.vector_mask;
    if (!overrides.no_pins && overrides.vector_pin_limit != 0 && n > 0) {
        plan.vglobals = plan.vpinned = conv.vector_mask;
        plan.vevicted = 0;
        for (auto m = conv.vector_mask; m; m &= m - 1) {
            const auto v = static_cast<unsigned>(std::countr_zero(m));
            plan.vpin_host[v] = conv.vector_host[v];
            plan.vpin_hosts |= 1u << static_cast<unsigned>(conv.vector_host[v]);
        }
    }
    if (fast_tier0 && !overrides.no_pins && n > 0) {
        // Fast Tier-0: keep the cross-region convention registers pinned in
        // their convention hosts with zero entry/exit pin spills, plus up to
        // two read-only non-global GPRs (e.g. V8's x28/x26) in the idle
        // callee-saved pin hosts, then in the volatile ones (r11, r10; see
        // kPinHosts). Read-only pins never become dirty, so they need zero exit
        // flushes and zero helper-call spills (volatile ones are reloaded).
        plan.globals = conv.guest_mask;
        plan.evicted = 0;
        plan.pinned = conv.guest_mask;
        for (unsigned g = 0; g < 32; ++g) {
            if ((conv.guest_mask >> g) & 1u) {
                plan.pin_host[g] = conv.host[g];
                plan.pin_hosts |= 1u << static_cast<unsigned>(conv.host[g]);
            }
        }
        bool family_free = true;
        for (const auto& pi : plan.insts) family_free &= pi.family < 0 && !pi.try_family;
        const unsigned max_pins = !overrides.no_extra_pins && family_free ? std::size(kPinHosts) : kCalleeSavedPins;
        int free_hosts[2];
        unsigned free_count = 0;
        for (unsigned i = 0; i < max_pins && free_count < std::size(free_hosts); ++i)
            if (!((plan.pin_hosts >> kPinHosts[i]) & 1u)) free_hosts[free_count++] = kPinHosts[i];
        if (free_count > 0) {
            std::uint32_t all_writes = conv.guest_mask | (1u << 18);   // exclude globals & platform reg x18
            bool unsafe = false;
            std::uint32_t read_score[32]{};
            if (plan.has_back_edges) {
                depth.assign(static_cast<std::size_t>(n) + 1, 0);
                for (std::int32_t h = 0; h < n; ++h)
                    if (const auto e = plan.insts[static_cast<std::size_t>(h)].loop_end; e >= 0) {
                        ++depth[static_cast<std::size_t>(h)];
                        --depth[static_cast<std::size_t>(e) + 1];
                    }
            }
            std::int32_t lv = 0;
            for (std::int32_t i = 0; i < n; ++i) {
                if (plan.has_back_edges) lv += depth[static_cast<std::size_t>(i)];
                const auto& pi = plan.insts[static_cast<std::size_t>(i)];
                if (pi.conservative_writes) {
                    unsafe = true;
                    break;
                }
                all_writes |= pi.writes;
                if (pi.flow == Flow::interpret || pi.flow == Flow::svc) continue;
                const std::uint32_t w = lv > 0 ? 4u : 1u;
                for (std::uint32_t rm = pi.reads & ~all_writes; rm; rm &= rm - 1)
                    read_score[std::countr_zero(rm)] += w;
            }
            if (!unsafe) {
                const std::uint32_t min_score =
                    std::max<std::uint32_t>(2u, static_cast<std::uint32_t>(plan.entries.size()) + 1u);
                for (unsigned slot = 0; slot < free_count; ++slot) {
                    int best = -1;
                    std::uint32_t best_score = 0;
                    for (unsigned g = 0; g < 32; ++g) {
                        if ((all_writes >> g) & 1u) continue;
                        if (read_score[g] < min_score) continue;
                        const std::uint32_t score = read_score[g] + ((g == 28 || g == 26) ? 1u : 0u);
                        if (score >= best_score) {   // ties: x28 before x26
                            best = static_cast<int>(g);
                            best_score = score;
                        }
                    }
                    if (best < 0) break;
                    const unsigned g = static_cast<unsigned>(best);
                    all_writes |= 1u << g;
                    plan.pinned |= 1u << g;
                    plan.pin_host[g] = static_cast<std::int8_t>(free_hosts[slot]);
                    plan.pin_hosts |= 1u << static_cast<unsigned>(free_hosts[slot]);
                }
                plan.extra_pins = (plan.pin_hosts & ((1u << 10) | (1u << 11))) != 0;
            }
        }
    } else if (!overrides.no_pins && n > 0) {
        bool family_free = true;
        if (overrides.family_pins7)
            for (const auto& pi : plan.insts) family_free &= pi.family < 0 && !pi.try_family;
        const unsigned max_pins = !overrides.no_extra_pins && family_free ? std::size(kPinHosts) : kCalleeSavedPins;
        // In counted first-tier regions (plan.count_loop_headers), check whether
        // entry 0 can reach an unconditional region exit without entering any
        // loop. If so, bypassable cold loops (e.g. slow-path arg-copy or proxy
        // loops in dispatch stubs) keep weight 1 until their loop counter proves
        // them hot and tiers the region up to tier 2, preventing cold loops from
        // evicting cross-region convention registers on every fast-path call.
        bool bypass_cold_loops = false;
        if (plan.count_loop_headers && !plan.insts[0].loop_header) {
            thread_local std::vector<std::uint8_t> vis;
            thread_local std::vector<std::int32_t> q;
            vis.assign(static_cast<std::size_t>(n), 0);
            q.clear();
            q.push_back(0);
            vis[0] = 1;
            while (!q.empty() && !bypass_cold_loops) {
                const auto u = q.back();
                q.pop_back();
                const auto& pu = plan.insts[static_cast<std::size_t>(u)];
                if ((pu.flow == Flow::indirect && pu.table < 0) || (pu.flow == Flow::jump && pu.taken < 0) ||
                    (pu.flow == Flow::normal && pu.fall < 0)) {
                    bypass_cold_loops = true;
                    break;
                }
                plan.for_each_successor(u, [&](std::int32_t s) {
                    if (s >= 0 && !vis[static_cast<std::size_t>(s)] && !plan.insts[static_cast<std::size_t>(s)].loop_header) {
                        vis[static_cast<std::size_t>(s)] = 1;
                        q.push_back(s);
                    }
                });
            }
        }
        bool has_loops = false;
        thread_local std::vector<std::uint8_t> call_free;
        thread_local std::vector<std::uint8_t> loop_free_fast;
        thread_local std::vector<std::int32_t> lq;
        bool has_fast_exit = false;
        std::int32_t loop_free_count = 0;
        if (plan.has_back_edges && !bypass_cold_loops) {
            const bool check_call_free = !plan.insts[0].loop_header && !continuations.empty();
            if (check_call_free) {
                call_free.assign(static_cast<std::size_t>(n), 0);
                lq.clear();
                lq.push_back(0);
                call_free[0] = 1;
                while (!lq.empty()) {
                    const auto u = lq.back();
                    lq.pop_back();
                    plan.for_each_successor(u, [&](std::int32_t s) {
                        if (s >= 0 && !call_free[static_cast<std::size_t>(s)]) {
                            call_free[static_cast<std::size_t>(s)] = 1;
                            lq.push_back(s);
                        }
                    });
                }
            }
            depth.assign(static_cast<std::size_t>(n) + 1, 0);
            for (std::int32_t h = 0; h < n; ++h) {
                if (const auto e = plan.insts[static_cast<std::size_t>(h)].loop_end; e >= 0) {
                    // Loops only reachable after a non-inlined BL call (post-call
                    // slow-path continuations) stay at level 0 so they do not crush
                    // fast-path entry/exit costs or evict convention globals.
                    if (check_call_free && !call_free[static_cast<std::size_t>(h)]) continue;
                    ++depth[static_cast<std::size_t>(h)];
                    --depth[static_cast<std::size_t>(e) + 1];
                    has_loops = true;
                }
            }
            // When entry 0 can reach an unconditional exit without entering any
            // counted loop (e.g. AllocInline or V8 Call fast paths alongside a
            // cold slow-path loop), track the loop-free fast path so its entry,
            // uses, and exits keep full lw[0] weight instead of being crushed to 1.
            if (has_loops && !plan.insts[0].loop_header) {
                loop_free_fast.assign(static_cast<std::size_t>(n), 0);
                lq.clear();
                lq.push_back(0);
                loop_free_fast[0] = 1;
                loop_free_count = 1;
                while (!lq.empty()) {
                    const auto u = lq.back();
                    lq.pop_back();
                    const auto& pu = plan.insts[static_cast<std::size_t>(u)];
                    if ((pu.flow == Flow::indirect && pu.table < 0) || (pu.flow == Flow::jump && pu.taken < 0) ||
                        (pu.flow == Flow::normal && pu.fall < 0)) {
                        has_fast_exit = true;
                    }
                    plan.for_each_successor(u, [&](std::int32_t s) {
                        if (s >= 0 && !loop_free_fast[static_cast<std::size_t>(s)] &&
                            plan.insts[static_cast<std::size_t>(s)].loop_end < 0) {
                            loop_free_fast[static_cast<std::size_t>(s)] = 1;
                            ++loop_free_count;
                            lq.push_back(s);
                        }
                    });
                }
            }
        }
        // Fast-path reachability from entry 0 without crossing a non-inlined
        // call/SVC/interpret exit. In non-loop (or cold-loop-bypassed) regions
        // with cold post-call continuations (e.g. V8 LoadIC with 100+ miss/stub
        // BL continuations), weighting the call-free fast path 2x prioritizes
        // hot fast-path registers (like x28) over cold slow-path temps.
        thread_local std::vector<std::uint8_t> fast_path;
        thread_local std::vector<std::int32_t> fq;
        bool fast_path_boost = false;
        if (!has_loops && n > 1 && !continuations.empty()) {
            fast_path.assign(static_cast<std::size_t>(n), 0);
            fq.clear();
            fq.push_back(0);
            fast_path[0] = 1;
            std::int32_t fast_count = 1;
            while (!fq.empty()) {
                const auto u = fq.back();
                fq.pop_back();
                plan.for_each_successor(u, [&](std::int32_t s) {
                    if (s >= 0 && !fast_path[static_cast<std::size_t>(s)]) {
                        fast_path[static_cast<std::size_t>(s)] = 1;
                        ++fast_count;
                        fq.push_back(s);
                    }
                });
            }
            fast_path_boost = fast_count < n;
        }
        // benefit: loop-weighted uses. cost: a load at every entry and a store
        // at every exit where the register may be dirty. Unconditional exits
        // inside loops (calls, returns) are weighted like their instruction;
        // conditional exits are assumed rare.
        // All weights are scaled by kPinScale = 4 so repeated intra-block uses
        // truly count as a quarter (1 vs 4) even at level 0.
        constexpr std::int32_t kPinScale = 4;
        std::int32_t benefit[32]{};
        std::int32_t vbenefit[32]{};
        std::int32_t level = 0;
        // The register cache serves repeated uses within a block, so only a
        // block's first read and first write of a register count fully;
        // other uses count a quarter (evictions under pressure).
        // PlanOverrides::old_pins: every use counts fully.
        std::uint32_t seen = 0, wseen = 0, vseen = 0, vwseen = 0;
        std::uint32_t vexposed = 0, vused = 0, vfast_used = 0;
        const auto add_to = [](std::int32_t* b, std::uint32_t mask, std::int32_t w) {
            while (mask) {
                const auto r = static_cast<unsigned>(std::countr_zero(mask));
                mask &= mask - 1;
                b[r] += w;
            }
        };
        const auto add = [&](std::uint32_t mask, std::int32_t w) { add_to(benefit, mask, w); };
        const auto vadd = [&](std::uint32_t mask, std::int32_t w) { add_to(vbenefit, mask, w); };
        // Entries charge every register alike, and exit masks (all registers
        // possibly dirty there) are dense: sum entries as a scalar and count
        // exit masks per weight in bit-sliced counters (O(1) per mask), then
        // fold both into the benefits after the walk. Same totals as adding
        // each mask's bits one by one.
        struct BitCounter {
            std::uint32_t plane[24]{};
            unsigned planes = 0;
            void add(std::uint32_t m) {
                for (unsigned k = 0; m; ++k) {
                    const auto carry = plane[k] & m;
                    plane[k] ^= m;
                    m = carry;
                    if (k >= planes) planes = k + 1;
                }
            }
            void fold(std::int32_t* b, std::int32_t w) const {
                for (unsigned k = 0; k < planes; ++k) add_bits(b, plane[k], w * (std::int32_t{1} << k));
            }
            static void add_bits(std::int32_t* b, std::uint32_t mask, std::int32_t w) {
                while (mask) {
                    b[std::countr_zero(mask)] += w;
                    mask &= mask - 1;
                }
            }
        };
        // classes 0..4: lw[level]; class 5: conditional exit (kPinScale);
        // class 6: fast-path level-0 exit (2*kPinScale); class 7: off-fast-path or loop-region level-0 exit (1)
        BitCounter exits[8], vexits[8];
        // Loop weights (scaled by kPinScale = 4): 1 + 8 * level; tier 2: 8^level.
        static constexpr std::int32_t kLinear[5] = {4, 36, 68, 100, 132}, kExp[5] = {4, 32, 256, 2048, 16384};
        const std::int32_t* lw = plan.optimize ? kExp : kLinear;
        const auto exit_weight = [&](int c) -> std::int32_t {
            if (c == 5) return kPinScale;
            if (c == 6) return lw[0] * 2;
            if (c == 7) return 1;
            return lw[c];
        };
        std::int32_t entry_sum = 0;
        std::int32_t exit_sum = 0;        // all exits, weighted (reloads of evicted convention registers)
        // Identify cold deopt-table BL stubs / interpret metadata outside loops so
        // they do not inflate entry_sum / exit_sum and block pinning hot registers
        // like V8's x28/x26. A back-to-back BL chain (`BL; BL; ...`) is V8's
        // noreturn deopt exit table.
        const auto is_cold_deopt_call = [&](std::int32_t idx) -> bool {
            const auto& p = plan.insts[static_cast<std::size_t>(idx)];
            if (p.flow != Flow::call || !p.leader) return false;
            const bool next_call_or_interp =
                p.continuation == idx + 1 && idx + 1 < n &&
                (plan.insts[static_cast<std::size_t>(idx + 1)].flow == Flow::call ||
                 plan.insts[static_cast<std::size_t>(idx + 1)].flow == Flow::interpret);
            const bool prev_call = idx > 0 && plan.insts[static_cast<std::size_t>(idx - 1)].flow == Flow::call &&
                                   plan.insts[static_cast<std::size_t>(idx - 1)].continuation == idx;
            return next_call_or_interp || prev_call;
        };
        // Pre-scan Tier-2 FP by-element (.4S/.2D FMUL/FMULX/FMLA/FMLS) reads
        // whose broadcast will be hoisted by vec_derived (outer-depth def or
        // >= 3 uses of the same (rm, lane)). Those consumers read the derived
        // context slot directly rather than Vm, so exclude Vm from their
        // vbenefit to keep hoisted vectors from stealing pinned XMMs.
        std::uint8_t fp_elem_hoisted[32][6]{};
        const auto decode_fp_elem_q = [](std::uint32_t w, unsigned& rm, unsigned& slot, unsigned& rn, unsigned& rd,
                                         bool& acc) -> bool {
            if ((w & 0xdf000400u) != 0x4f000000u) return false;
            const bool u = ((w >> 29) & 1u) != 0;
            const unsigned size = (w >> 22) & 3u;
            const unsigned opc = (w >> 12) & 15u;
            if (!((!u && (opc == 1 || opc == 5 || opc == 9)) || (u && opc == 9))) return false;
            const unsigned l = (w >> 21) & 1u, h = (w >> 11) & 1u;
            if (size == 2) {
                slot = (h << 1) | l;
            } else if (size == 3 && l == 0) {
                slot = 4u + h;
            } else {
                return false;
            }
            rm = (w >> 16) & 31u;
            rn = (w >> 5) & 31u;
            rd = w & 31u;
            acc = !u && (opc == 1 || opc == 5);
            return true;
        };
        if (plan.t2_derived) {
            std::int32_t max_vwrite_depth[32];
            std::fill(std::begin(max_vwrite_depth), std::end(max_vwrite_depth), -1);
            std::uint16_t elem_count[32][6]{};
            std::uint8_t elem_max_depth[32][6]{};
            std::int32_t scan_level = 0;
            for (std::int32_t i = 0; i < n; ++i) {
                if (has_loops) scan_level += depth[i];
                const auto& pi = plan.insts[static_cast<std::size_t>(i)];
                if (pi.flow == Flow::interpret || pi.conservative_writes) continue;
                for (auto vm = pi.vwrites; vm; vm &= vm - 1) {
                    const auto r = static_cast<unsigned>(std::countr_zero(vm));
                    if (scan_level > max_vwrite_depth[r]) max_vwrite_depth[r] = scan_level;
                }
                unsigned rm, slot, rn, rd;
                bool acc;
                if (decode_fp_elem_q(pi.inst.word, rm, slot, rn, rd, acc)) {
                    if (elem_count[rm][slot] < 255) ++elem_count[rm][slot];
                    if (static_cast<unsigned>(scan_level) > elem_max_depth[rm][slot])
                        elem_max_depth[rm][slot] = static_cast<std::uint8_t>(std::min(scan_level, 255));
                }
            }
            for (unsigned r = 0; r < 32; ++r) {
                for (unsigned s = 0; s < 6; ++s) {
                    if (elem_count[r][s] >= 3 ||
                        (elem_count[r][s] > 0 && max_vwrite_depth[r] >= 0 &&
                         max_vwrite_depth[r] < static_cast<std::int32_t>(elem_max_depth[r][s]))) {
                        fp_elem_hoisted[r][s] = 1;
                    }
                }
            }
        }
        bool recursive = false;
        thread_local std::vector<std::int32_t> frequency;
        const bool by_frequency = plan.whole_switch && plan.optimize;
        std::int32_t exit_cost[32]{}, vexit_cost[32]{};   // by_frequency: instead of the exit classes
        if (by_frequency) switch_weights(plan, frequency);
        for (std::int32_t i = 0; i < n; ++i) {
            if (has_loops) level += depth[i];
            const auto& pi = plan.insts[i];
            const auto clamped = std::min(level, 4);
            const bool on_fast = fast_path_boost && level == 0 && fast_path[static_cast<std::size_t>(i)] != 0;
            const bool on_loop_free_fast = has_loops && has_fast_exit && level == 0 && loop_free_fast[static_cast<std::size_t>(i)] != 0;
            const bool off_fast = (fast_path_boost && level == 0 && !on_fast) || (has_loops && level == 0 && !on_loop_free_fast);
            const auto w = by_frequency ? frequency[i] : on_fast ? (lw[0] * 2) : off_fast ? 1 : lw[clamped];
            const bool cold_cont =
                level == 0 && pi.entry && pi.entry_slot > 0 && i > 0 &&
                (plan.insts[static_cast<std::size_t>(i - 1)].flow == Flow::interpret ||
                 is_cold_deopt_call(i - 1));
            // Taken once per hand-over from a first-tier region, not per iteration.
            const bool switch_entry = pi.entry_slot >= switch_slots_begin && pi.entry_slot < switch_slots_end;
            if (by_frequency && pi.entry_slot > 0) {
                // Entered as often as the call before it returns, though the
                // code there may also be where the paths around the call meet;
                // after a partly inlined call, only from the slow arm.
                if (!switch_entry) entry_sum -= plan.insts[i - 1].continuation == i ? frequency[i - 1] : w / 8;
            } else if (pi.entry && !cold_cont)
                entry_sum += pi.entry_slot == 0 ? (on_fast ? -lw[0] * 2 : (has_loops && !has_fast_exit ? -1 : -kPinScale)) : -w;   // the region start runs once per entry
            const auto dirty_out = pi.dirty_in | pi.writes;
            const auto vdirty_out = pi.vdirty_in | pi.vwrites;
            int exit_class = -1;   // exits[] index
            const int normal_class = on_fast ? 6 : off_fast ? 7 : clamped;
            switch (pi.flow) {
            case Flow::indirect:
                if (pi.table >= 0) break;   // switch dispatch: stays in the region (the fallback is rare)
                exit_class = normal_class;
                break;
            case Flow::call:
                if (pi.inst.kind == Kind::branch_link && static_cast<std::uint64_t>(pi.inst.imm) == plan.start &&
                    pi.continuation >= 0)
                    recursive = true;
                if (level == 0 && is_cold_deopt_call(i)) break;
                exit_class = normal_class;
                break;
            case Flow::trap:
            case Flow::interpret:
                if (level == 0) break;   // cold trap/metadata exit outside loops
                exit_class = normal_class;
                break;
            case Flow::svc: exit_class = normal_class; break;
            case Flow::jump: if (pi.taken < 0) exit_class = normal_class; break;
            case Flow::normal: if (pi.fall < 0) exit_class = normal_class; break;
            case Flow::cond: if (pi.taken < 0 || pi.fall < 0) exit_class = off_fast ? 7 : 5; break;
            }
            if (exit_class >= 0 && by_frequency) {
                const auto cost = pi.flow == Flow::cond ? w / 8 : w;
                add_to(exit_cost, dirty_out, cost);
                add_to(vexit_cost, vdirty_out, cost);
                exit_sum += cost;
            } else if (exit_class >= 0) {
                exits[exit_class].add(dirty_out);
                vexits[exit_class].add(vdirty_out);
                exit_sum += exit_weight(exit_class);
            }
            if (pi.leader) seen = wseen = vseen = vwseen = 0;
            if (pi.flow == Flow::interpret || pi.conservative_writes) continue;
            std::uint32_t eff_vreads = pi.vreads;
            if (plan.t2_derived && eff_vreads) {
                unsigned rm, slot, rn, rd;
                bool acc;
                if (decode_fp_elem_q(pi.inst.word, rm, slot, rn, rd, acc) && fp_elem_hoisted[rm][slot] &&
                    rm != rn && (!acc || rm != rd)) {
                    eff_vreads &= ~(1u << rm);
                }
            }
            vexposed |= eff_vreads & ~vwseen;
            // A fault can observe the previous iteration's result even when
            // the first explicit access in the block overwrites it. Pin such
            // values so the back edge need not flush them to guest memory.
            if (plan.optimize && level > 0 && pi.may_fault)
                vexposed |= pi.vdirty_in & ~vwseen;
            vused |= eff_vreads | pi.vwrites;
            if (on_loop_free_fast) vfast_used |= eff_vreads | pi.vwrites;
            if (!overrides.old_pins) {
                const auto first = (pi.reads & ~seen) | (pi.writes & ~wseen);
                const auto vfirst = (eff_vreads & ~vseen) | (pi.vwrites & ~vwseen);
                const auto rest_w = std::max<std::int32_t>(1, w / 4);
                add(first, w);
                add((pi.reads | pi.writes) & ~first, rest_w);
                vadd(vfirst, w);
                vadd((eff_vreads | pi.vwrites) & ~vfirst, rest_w);
                seen |= pi.reads | pi.writes;
                wseen |= pi.writes;
                vseen |= eff_vreads | pi.vwrites;
                vwseen |= pi.vwrites;
            } else {
                add(pi.reads | pi.writes, w);
                vadd(eff_vreads | pi.vwrites, w);
            }
        }
        std::int32_t use_benefit[32];   // uses only (convention registers pay nothing at entries and exits)
        std::copy(std::begin(benefit), std::end(benefit), std::begin(use_benefit));
        // Tier 2's loop weights (8 per level) assume that the loops run, but
        // many are skipped or run once per call. Giving up a convention
        // register (a store at every entry, a reload at every exit) or pinning
        // a vector (a load and a store) must pay even then: charge their
        // entries and exits 16 times. Other GPR pins are cheap enough as they
        // are. Not with switch_weights(), which estimates real frequencies.
        const std::int32_t boundary = plan.optimize && !by_frequency ? 16 : 1;
        for (int c = 0; c < 8; ++c) {
            const std::int32_t cw = -exit_weight(c);
            exits[c].fold(benefit, cw);
            vexits[c].fold(vbenefit, cw * boundary);
        }
        for (unsigned r = 0; r < 32; ++r) {
            benefit[r] += entry_sum - exit_cost[r];
            vbenefit[r] += (entry_sum - vexit_cost[r]) * boundary;
        }
        std::int32_t weight[32];
        for (unsigned r = 0; r < 32; ++r) weight[r] = benefit[r];
        // A self-call can reuse the argument/result pin on both edges.
        // Allow a positive score below the usual one-instruction threshold.
        if (recursive && weight[0] > 0) weight[0] = std::max(weight[0], kPinScale);
        unsigned rank[32];
        for (unsigned r = 0; r < 32; ++r) {   // insertion sort by weight (stable, no allocation)
            unsigned j = r;
            while (j > 0 && weight[rank[j - 1]] < weight[r]) {
                rank[j] = rank[j - 1];
                --j;
            }
            rank[j] = r;
        }
        if (conv.guest_mask == 0) {
            unsigned used = 0;
            bool sp_pinned = false;
            for (unsigned k = 0; k < 32 && used < max_pins; ++k) {
                const auto r = rank[k];
                if (weight[r] < kPinScale) break;
                if (r == 18) continue;   // platform register (TEB): rarely hot, keep in context
                plan.pinned |= 1u << r;
                ++used;
                if (r == 31) sp_pinned = true;
            }
            // SP takes rbx when pinned (most common base register).
            unsigned next = 0;
            if (sp_pinned) { plan.pin_host[31] = static_cast<std::int8_t>(kPinHosts[0]); next = 1; }
            for (unsigned k = 0; k < 32; ++k) {
                const auto r = rank[k];
                if (!(plan.pinned & (1u << r)) || r == 31) continue;
                plan.pin_host[r] = static_cast<std::int8_t>(kPinHosts[next++]);
            }
        } else {
            // Cross-region convention: its registers stay pinned in their
            // hosts (no entry loads, no exit stores). Other registers take
            // the remaining callee-saved hosts, then r11/r10, then evict the
            // convention register cheapest to give up: its uses plus a store
            // at every entry and a reload at every exit.
            std::uint32_t kept = conv.guest_mask, host_used = 0;
            for (unsigned g = 0; g < 32; ++g)
                if ((kept >> g) & 1u) {
                    plan.pin_host[g] = conv.host[g];
                    host_used |= 1u << static_cast<unsigned>(conv.host[g]);
                }
            const std::int32_t evict_cost = (exit_sum - entry_sum) * boundary;
            // Diagnostics: TRANSMUTE_FX_TRACE_PINS=<hex region start> prints the weights.
            static const std::uint64_t trace_pc = [] {
                const char* v = std::getenv("TRANSMUTE_FX_TRACE_PINS");
                return v ? std::strtoull(v, nullptr, 16) : ~std::uint64_t{0};
            }();
            if (trace_pc == guest_pc || trace_pc == 1) {
                std::fprintf(stderr, "pins %llx: entries %d exits %d evict %d;", static_cast<unsigned long long>(guest_pc),
                             entry_sum, exit_sum, evict_cost);
                for (unsigned k = 0; k < 32; ++k)
                    if (weight[rank[k]] > 0 || ((conv.guest_mask >> rank[k]) & 1u))
                        std::fprintf(stderr, " x%u=%d/%d", rank[k], weight[rank[k]], use_benefit[rank[k]]);
                std::fprintf(stderr, "\n");
            }
            for (unsigned k = 0; k < 32; ++k) {
                const auto r = rank[k];
                if (weight[r] < kPinScale) break;
                if (r == 18 || ((conv.guest_mask >> r) & 1u)) continue;
                int host = -1;
                for (unsigned i = 0; i < max_pins && host < 0; ++i)
                    if (!((host_used >> kPinHosts[i]) & 1u)) host = kPinHosts[i];
                if (host < 0) {
                    int victim = -1;
                    std::int32_t loss = 0;
                    for (auto m = kept; m; m &= m - 1) {
                        const auto g = static_cast<unsigned>(std::countr_zero(m));
                        const auto l = std::max<std::int32_t>(0, use_benefit[g]) + evict_cost;
                        if (victim < 0 || l < loss) { victim = static_cast<int>(g); loss = l; }
                    }
                    if (victim < 0 || weight[r] <= loss) break;
                    host = plan.pin_host[victim];
                    plan.pin_host[victim] = -1;
                    kept &= ~(1u << victim);
                }
                plan.pin_host[r] = static_cast<std::int8_t>(host);
                host_used |= 1u << static_cast<unsigned>(host);
            }
            plan.globals = kept;
            plan.evicted = conv.guest_mask & ~kept;
            for (unsigned r = 0; r < 32; ++r)
                if (plan.pin_host[r] >= 0) plan.pinned |= 1u << r;
        }
        for (unsigned r = 0; r < 32; ++r)
            if (plan.pin_host[r] >= 0) plan.pin_hosts |= 1u << plan.pin_host[r];
        plan.extra_pins = (plan.pin_hosts & ((1u << 10) | (1u << 11))) != 0;

        // Vector pins in host callee-saved xmm6..xmm15 (they survive helper and host calls).
        unsigned vorder[32];
        for (unsigned r = 0; r < 32; ++r) {
            unsigned j = r;
            while (j > 0 && vbenefit[vorder[j - 1]] < vbenefit[r]) {
                vorder[j] = vorder[j - 1];
                --j;
            }
            vorder[j] = r;
        }
        const unsigned vlimit = std::min(overrides.vector_pin_limit, 12u);
        const bool vpressure = std::popcount(vused) > 12;
        const bool integer_fast_path =
            has_loops && has_fast_exit && plan.entries.size() > 2 && loop_free_count > 16 && vfast_used == 0;
        // The convention's vectors are pinned already and count towards the limit.
        unsigned vhost = 15;   // xmm15 downwards, around the convention's hosts
        for (unsigned k = 0, used_v = static_cast<unsigned>(std::popcount(plan.vpinned)); k < 32 && used_v < vlimit; ++k) {
            const auto r = vorder[k];
            if (vbenefit[r] < kPinScale) break;
            // Pure integer fast paths (e.g. V8 Call builtins with a cold SIMD
            // stack-fill slow-path loop) should not load/spill XMM pins at entry.
            if (integer_fast_path) break;
            // Pure block-local vector temps (never read before written in any
            // basic block) waste entry loads and exit stores when the block-local
            // vector cache already has ample free XMMs.
            if (!vpressure && !((vexposed >> r) & 1u)) continue;
            if ((plan.vpinned >> r) & 1u) continue;
            while ((plan.vpin_hosts >> vhost) & 1u) --vhost;
            plan.vpinned |= 1u << r;
            plan.vpin_host[r] = static_cast<std::int8_t>(vhost);
            plan.vpin_hosts |= 1u << vhost;
            ++used_v;
        }
    }
}

} // namespace core
} // namespace transmute::fx
