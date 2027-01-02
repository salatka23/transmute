#include "fx/translator/core_decode.hpp"

#include <array>
#include <bit>

namespace transmute::fx::core {
namespace {

constexpr std::uint32_t bits(std::uint32_t w, unsigned hi, unsigned lo) {
    return (w >> lo) & ((1u << (hi - lo + 1)) - 1u);
}
constexpr std::int64_t sext(std::uint64_t value, unsigned width) {
    const auto shift = 64 - width;
    return static_cast<std::int64_t>(value << shift) >> shift;
}

constexpr std::array<std::uint32_t, 32> make_bit_sp() {
    std::array<std::uint32_t, 32> t{};
    for (unsigned i = 0; i < 32; ++i) t[i] = 1u << i;
    return t;
}
constexpr std::array<std::uint32_t, 32> make_bit_zr() {
    std::array<std::uint32_t, 32> t{};
    for (unsigned i = 0; i < 31; ++i) t[i] = 1u << i;
    return t;
}
constexpr std::array<std::uint32_t, 32> kBitSp = make_bit_sp();
constexpr std::array<std::uint32_t, 32> kBitZr = make_bit_zr();

// Slow-path sub-classes (~10% of instructions in real ARM64 code).
enum class SlowCls : std::uint8_t {
    none = 0,
    udf,
    adr,
    logic_imm,
    bitfield,
    extr,
    test_branch,
    exception,
    branch_reg,
    load_store_imm9,
    load_store_reg,
    load_store_reg_pac,
    add_sub_ext,
    adc,
    ccmp,
    csel,
    dp2,
    dp1,
    dp3,
};

struct LsClass {
    MemOp mem;
    bool sf;
};

// Indexed by (size << 2) | opc.
constexpr LsClass kLsClass[16] = {
    {MemOp::store, false},        {MemOp::load, false},        {MemOp::load_signed64, true}, {MemOp::load_signed32, false},
    {MemOp::store, false},        {MemOp::load, false},        {MemOp::load_signed64, true}, {MemOp::load_signed32, false},
    {MemOp::store, false},        {MemOp::load, false},        {MemOp::load_signed64, true}, {MemOp::store, false},
    {MemOp::store, true},         {MemOp::load, true},         {MemOp::prefetch, false},     {MemOp::store, false},
};

// Packed metadata inside the 32-byte `Inst` template's `word` and `imm` slots
// (both are always overwritten before decode() returns):
// - tpl.imm bytes 0..5: rd/rn/rm/ra/cond/amt6 bitmasks (0 or 31/15/63)
// - tpl.imm byte 6 (`fl`):
//     0           -> unknown (FP/NEON/system/unallocated)
//     fl_ok (1)   -> branchless fast path (| fl_fail6 (2) for 32-bit shift_reg)
//     cls << 2    -> slow path (SlowCls in bits 7..2, bit 0 == 0)
// - tpl.word: packed immediate extraction parameters (lsh, rsh, sh, unsigned, add_pc).
constexpr std::uint8_t fl_ok = 1u;
constexpr std::uint8_t fl_fail6 = 2u;

constexpr std::uint64_t pack_meta(std::uint8_t rd_m, std::uint8_t rn_m, std::uint8_t rm_m, std::uint8_t ra_m,
                                  std::uint8_t cond_m, std::uint8_t amt_m, std::uint8_t fl) {
    return std::uint64_t{rd_m} | (std::uint64_t{rn_m} << 8) | (std::uint64_t{rm_m} << 16) |
           (std::uint64_t{ra_m} << 24) | (std::uint64_t{cond_m} << 32) | (std::uint64_t{amt_m} << 40) |
           (std::uint64_t{fl} << 48);
}

constexpr std::int64_t pack_slow(SlowCls cls) {
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(static_cast<std::uint8_t>(cls) << 2) << 48);
}

constexpr std::uint32_t pack_imm(unsigned lsh, unsigned rsh, unsigned sh, unsigned is_unsigned, unsigned add_pc) {
    return lsh | (rsh << 6) | (sh << 12) | (is_unsigned << 16) | (add_pc << 17);
}

constexpr bool inst_equal(const Inst& a, const Inst& b) {
    return a.word == b.word && a.kind == b.kind && a.rd == b.rd && a.rn == b.rn && a.rm == b.rm && a.ra == b.ra &&
           a.op == b.op && a.cond == b.cond && a.shift == b.shift && a.amount == b.amount && a.imms == b.imms &&
           a.size == b.size && a.sf == b.sf && a.s == b.s && a.invert == b.invert && a.imm_form == b.imm_form &&
           a.mem == b.mem && a.mode == b.mode && a.imm == b.imm;
}

constexpr Inst make_template(unsigned top11) {
    Inst d{};
    d.word = pack_imm(0, 63, 0, 1, 0);
    const std::uint32_t w = static_cast<std::uint32_t>(top11) << 21;
    if (top11 == 0) {
        d.imm = pack_slow(SlowCls::udf);
        return d;
    }
    const unsigned op0 = bits(w, 28, 25);
    const bool sf = (w >> 31) != 0;
    if ((op0 & 0b1110u) == 0b1000u) {   // data processing immediate
        if ((w & 0x1f000000u) == 0x10000000u) {
            d.kind = Kind::adr;
            d.sf = true;
            d.op = static_cast<std::uint8_t>(sf);   // 1 = ADRP, 0 = ADR (cleared in decode_slow)
            d.imm = pack_slow(SlowCls::adr);
            return d;
        }
        switch (w & 0x1f800000u) {
        case 0x11000000u:   // ADD/SUB immediate
            d.kind = Kind::add_sub_imm;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 30, 30));
            d.s = bits(w, 29, 29) != 0;
            d.word = pack_imm(41, 51, bits(w, 22, 22) ? 12u : 0u, 1, 0);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 31, 0, 0, 0, 0, fl_ok));
            return d;
        case 0x12000000u:
            if (sf || bits(w, 22, 22) == 0) {
                d.kind = Kind::logic_imm;
                d.sf = sf;
                d.op = static_cast<std::uint8_t>(bits(w, 30, 29));
                d.s = d.op == 3;
                d.imm = pack_slow(SlowCls::logic_imm);
            }
            return d;
        case 0x12800000u: {   // move wide
            const auto opc = bits(w, 30, 29), hw = bits(w, 22, 21);
            if (opc == 1 || (!sf && hw >= 2)) return d;
            d.kind = Kind::move_wide;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(opc);
            d.amount = static_cast<std::uint8_t>(hw * 16u);
            d.word = pack_imm(42, 47, 0, 1, 0);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 31, 0, 0, 0, 0, fl_ok));
            return d;
        }
        case 0x13000000u: {
            const auto opc = bits(w, 30, 29);
            const bool n = bits(w, 22, 22) != 0;
            if (opc != 3 && n == sf) {
                d.kind = Kind::bitfield;
                d.sf = sf;
                d.op = static_cast<std::uint8_t>(opc);
                d.imm = pack_slow(SlowCls::bitfield);
            }
            return d;
        }
        case 0x13800000u: {
            const bool n = bits(w, 22, 22) != 0;
            if (bits(w, 30, 29) == 0 && bits(w, 21, 21) == 0 && n == sf) d.imm = pack_slow(SlowCls::extr);
            return d;
        }
        default: return d;
        }
    }
    if ((op0 & 0b1110u) == 0b1010u) {   // branches & exception generation
        if ((w & 0x7c000000u) == 0x14000000u) {   // B / BL
            d.kind = sf ? Kind::branch_link : Kind::branch;
            d.word = pack_imm(38, 38, 2, 0, 1);
            d.imm = static_cast<std::int64_t>(pack_meta(0, 0, 0, 0, 0, 0, fl_ok));
            return d;
        }
        if ((w & 0x7e000000u) == 0x34000000u) {   // CBZ / CBNZ
            d.kind = Kind::compare_branch;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 24, 24));
            d.word = pack_imm(40, 45, 2, 0, 1);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 0, 0, 0, 0, 0, fl_ok));
            return d;
        }
        if ((w & 0x7e000000u) == 0x36000000u) {
            d.kind = Kind::test_branch;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 24, 24));
            // TBZ/TBNZ share all five low bit-number bits. Extract them
            // together below instead of replicating each template eight times.
            d.amount = sf ? 32u : 0u;
            d.imm = pack_slow(SlowCls::test_branch);
            return d;
        }
        if ((w & 0xff000000u) == 0x54000000u) {   // B.cond
            d.kind = Kind::branch_cond;
            d.word = pack_imm(40, 45, 2, 0, 1);
            d.imm = static_cast<std::int64_t>(pack_meta(0, 0, 0, 0, 15, 0, fl_ok));
            return d;
        }
        if ((w & 0xff000000u) == 0xd4000000u) {
            if (bits(w, 23, 21) <= 2) d.imm = pack_slow(SlowCls::exception);
            return d;
        }
        if ((w & 0xfe000000u) == 0xd6000000u) {
            const auto hi = w & 0xffe00000u;
            if (hi == 0xd6000000u || hi == 0xd6200000u || hi == 0xd6400000u ||
                hi == 0xd7000000u || hi == 0xd7200000u)
                d.imm = pack_slow(SlowCls::branch_reg);
            return d;
        }
        return d;
    }
    if ((op0 & 0b0101u) == 0b0100u && (w & 0x04000000u) == 0) {   // integer loads/stores (V = 0)
        if ((w & 0x3f000000u) == 0x18000000u) {   // load literal
            const auto opc = bits(w, 31, 30);
            switch (opc) {
            case 0: d.kind = Kind::load_literal; d.size = 2; d.mem = MemOp::load; d.sf = false; break;
            case 1: d.kind = Kind::load_literal; d.size = 3; d.mem = MemOp::load; d.sf = true; break;
            case 2: d.kind = Kind::load_literal; d.size = 2; d.mem = MemOp::load_signed64; d.sf = true; break;
            default: d.kind = Kind::nop; break;
            }
            d.word = pack_imm(40, 45, 2, 0, 1);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 31, 0, 0, 0, 0, fl_ok));
            return d;
        }
        if ((w & 0x3e000000u) == 0x28000000u) {   // load/store pair
            const auto opc = bits(w, 31, 30), type = bits(w, 24, 23);
            const bool load = bits(w, 22, 22) != 0;
            if (opc == 3 || (opc == 1 && (!load || type == 0))) return d;
            d.kind = Kind::load_store_pair;
            d.size = opc == 2 ? 3 : 2;
            d.sf = opc != 0;
            d.mem = !load ? MemOp::store : opc == 1 ? MemOp::load_signed64 : MemOp::load;
            d.mode = type == 1 ? AddrMode::post : type == 3 ? AddrMode::pre : AddrMode::offset;
            d.word = pack_imm(42, 57, d.size, 0, 0);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 31, 0, 31, 0, 0, fl_ok));
            return d;
        }
        const auto size = bits(w, 31, 30), opc = bits(w, 23, 22);
        if ((w & 0x3f000000u) == 0x39000000u) {   // unsigned offset
            if (opc == 3 && size >= 2) return d;
            const auto info = kLsClass[(size << 2) | opc];
            d.kind = info.mem == MemOp::prefetch ? Kind::nop : Kind::load_store;
            d.size = static_cast<std::uint8_t>(size);
            d.mem = info.mem;
            d.sf = info.sf;
            d.mode = AddrMode::offset;
            d.word = pack_imm(41, 51, size, 1, 0);
            d.imm = static_cast<std::int64_t>(pack_meta(31, 31, 0, 0, 0, 0, fl_ok));
            return d;
        }
        if ((w & 0x3f200000u) == 0x38000000u) {
            if (!(opc == 3 && size >= 2)) {
                const auto info = kLsClass[(size << 2) | opc];
                d.kind = info.mem == MemOp::prefetch ? Kind::nop : Kind::load_store;
                d.size = static_cast<std::uint8_t>(size);
                d.mem = info.mem;
                d.sf = info.sf;
                d.imm = pack_slow(SlowCls::load_store_imm9);
            }
            return d;
        }
        if ((w & 0x3f200000u) == 0x38200000u) {
            if ((w & 0xff200000u) == 0xf8200000u) d.imm = pack_slow(SlowCls::load_store_reg_pac);
            else if (!(opc == 3 && size >= 2)) d.imm = pack_slow(SlowCls::load_store_reg);
            return d;
        }
        return d;
    }
    if ((op0 & 0b0111u) == 0b0101u) {   // data processing register
        if ((w & 0x1f000000u) == 0x0a000000u) {   // logical shifted register
            d.kind = Kind::logic_shift;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 30, 29));
            d.s = d.op == 3;
            d.invert = bits(w, 21, 21) != 0;
            d.shift = static_cast<std::uint8_t>(bits(w, 23, 22));
            d.imm = static_cast<std::int64_t>(
                pack_meta(31, 31, 31, 0, 0, 63, static_cast<std::uint8_t>(fl_ok | (sf ? 0u : fl_fail6))));
            return d;
        }
        if ((w & 0x1f200000u) == 0x0b000000u) {   // add/sub shifted register
            const auto type = bits(w, 23, 22);
            if (type == 3) return d;
            d.kind = Kind::add_sub_shift;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 30, 30));
            d.s = bits(w, 29, 29) != 0;
            d.shift = static_cast<std::uint8_t>(type);
            d.imm = static_cast<std::int64_t>(
                pack_meta(31, 31, 31, 0, 0, 63, static_cast<std::uint8_t>(fl_ok | (sf ? 0u : fl_fail6))));
            return d;
        }
        if ((w & 0x1fe00000u) == 0x0b200000u) {
            d.kind = Kind::add_sub_ext;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 30, 30));
            d.s = bits(w, 29, 29) != 0;
            d.imm = pack_slow(SlowCls::add_sub_ext);
            return d;
        }
        if ((w & 0x1fe00000u) == 0x1a000000u) { d.imm = pack_slow(SlowCls::adc); return d; }
        if ((w & 0x3fe00000u) == 0x3a400000u) { d.imm = pack_slow(SlowCls::ccmp); return d; }
        if ((w & 0x3fe00000u) == 0x1a800000u) {
            d.kind = Kind::csel;
            d.sf = sf;
            d.op = static_cast<std::uint8_t>(bits(w, 30, 30) << 1);
            d.imm = pack_slow(SlowCls::csel);
            return d;
        }
        if ((w & 0x7fe00000u) == 0x1ac00000u) { d.imm = pack_slow(SlowCls::dp2); return d; }
        if ((w & 0x7fe00000u) == 0x5ac00000u) { d.imm = pack_slow(SlowCls::dp1); return d; }
        if ((w & 0x1f000000u) == 0x1b000000u) {
            if (bits(w, 30, 29) == 0) {
                const auto op31 = bits(w, 23, 21);
                if (op31 == 0 || (sf && (op31 == 1 || op31 == 2 || op31 == 5 || op31 == 6)))
                    d.imm = pack_slow(SlowCls::dp3);
            }
            return d;
        }
    }
    return d;
}

struct CompactDecodeTable {
    std::array<std::uint8_t, 2048> index{};
    std::array<Inst, 256> tpls{};
    unsigned count{};
};

constexpr CompactDecodeTable make_compact_table() {
    CompactDecodeTable t{};
    for (unsigned i = 0; i < 2048; ++i) {
        const Inst d = make_template(i);
        unsigned found = t.count;
        for (unsigned j = 0; j < t.count; ++j) {
            if (inst_equal(t.tpls[j], d)) { found = j; break; }
        }
        if (found == t.count) t.tpls[t.count++] = d;
        t.index[i] = static_cast<std::uint8_t>(found);
    }
    return t;
}

// Keep the spare slots of the compile-time interning table out of .rdata.
constexpr auto kDecodeTable = [] {
    constexpr auto table = make_compact_table();
    static_assert(table.count <= 256);
    struct Table {
        std::array<std::uint8_t, 2048> index;
        std::array<Inst, table.count> tpls;
    };
    Table compact{table.index, {}};
    for (unsigned i = 0; i < table.count; ++i) compact.tpls[i] = table.tpls[i];
    return compact;
}();

// Replication multipliers for 64-bit element widths 2^len (len = 1..6).
constexpr std::uint64_t kBitMaskRep[7] = {
    0ULL,
    0x5555555555555555ULL,
    0x1111111111111111ULL,
    0x0101010101010101ULL,
    0x0001000100010001ULL,
    0x0000000100000001ULL,
    0x0000000000000001ULL,
};

// Branchless condition truth table: bit (nzcv >> 28) is 1 iff condition holds.
constexpr std::uint16_t kCondMask[14] = {
    0xf0f0u,   // 0: EQ (Z)
    0x0f0fu,   // 1: NE (!Z)
    0xccccu,   // 2: CS/HS (C)
    0x3333u,   // 3: CC/LO (!C)
    0xff00u,   // 4: MI (N)
    0x00ffu,   // 5: PL (!N)
    0xaaaau,   // 6: VS (V)
    0x5555u,   // 7: VC (!V)
    0x0c0cu,   // 8: HI (C && !Z)
    0xf3f3u,   // 9: LS (!C || Z)
    0xaa55u,   // 10: GE (N == V)
    0x55aau,   // 11: LT (N != V)
    0x0a05u,   // 12: GT (N == V && !Z)
    0xf5fau,   // 13: LE (N != V || Z)
};

bool decode_slow(SlowCls cls, const Inst& tpl, std::uint32_t w, std::uint64_t pc, Inst& out) {
    switch (cls) {
    case SlowCls::none:
        out = Inst{};
        out.word = w;
        return false;
    case SlowCls::adr: {
        out = tpl;
        out.word = w;
        const bool is_adrp = out.op != 0;
        out.op = 0;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        const auto imm = sext(((w >> 3) & 0x1ffffcu) | ((w >> 29) & 3u), 21);
        out.imm = is_adrp ? static_cast<std::int64_t>((pc & ~0xfffULL) + (static_cast<std::uint64_t>(imm) << 12))
                          : static_cast<std::int64_t>(pc + static_cast<std::uint64_t>(imm));
        return true;
    }
    case SlowCls::branch_reg: {
        out = Inst{};
        out.word = w;
        if (w == 0xd65f03c0u) [[likely]] {
            out.kind = Kind::ret;
            out.rn = 30;
            return true;
        }
        const auto plain = w & 0xfffffc1fu;
        if (plain == 0xd61f0000u || (w & 0xfffff81fu) == 0xd61f081fu || (w & 0xfffff800u) == 0xd71f0800u) {
            out.kind = Kind::branch_reg;
            out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
            return true;
        }
        if (plain == 0xd63f0000u || (w & 0xfffff81fu) == 0xd63f081fu || (w & 0xfffff800u) == 0xd73f0800u) {
            out.kind = Kind::branch_link_reg;
            out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
            return true;
        }
        if (plain == 0xd65f0000u) {
            out.kind = Kind::ret;
            out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
            return true;
        }
        if ((w & 0xfffffbffu) == 0xd65f0bffu) {
            out.kind = Kind::ret;
            out.rn = 30;
            return true;
        }
        return false;
    }
    case SlowCls::load_store_imm9: {
        const auto type = (w >> 10) & 3u;
        if (tpl.mem == MemOp::prefetch && type != 0) [[unlikely]] {
            out = Inst{};
            out.word = w;
            return false;
        }
        static constexpr AddrMode kModes[4] = {AddrMode::offset, AddrMode::post, AddrMode::offset, AddrMode::pre};
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        out.mode = kModes[type];
        out.imm = sext((w >> 12) & 0x1ffu, 9);
        return true;
    }
    case SlowCls::test_branch:
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.amount = static_cast<std::uint8_t>(tpl.amount | ((w >> 19) & 31u));
        out.imm = static_cast<std::int64_t>(pc + (static_cast<std::uint64_t>(sext((w >> 5) & 0x3fffu, 14)) << 2));
        return true;
    case SlowCls::bitfield: {
        const auto immr = (w >> 16) & 63u, imms = (w >> 10) & 63u;
        if (!tpl.sf && ((immr | imms) >= 32u)) [[unlikely]] {
            out = Inst{};
            out.word = w;
            return false;
        }
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        out.amount = static_cast<std::uint8_t>(immr);
        out.imms = static_cast<std::uint8_t>(imms);
        out.imm = 0;
        return true;
    }
    case SlowCls::csel:
        if ((w & 0x800u) != 0) [[unlikely]] {
            out = Inst{};
            out.word = w;
            return false;
        }
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        out.rm = static_cast<std::uint8_t>((w >> 16) & 31u);
        out.op = static_cast<std::uint8_t>(tpl.op | ((w >> 10) & 1u));
        out.cond = static_cast<std::uint8_t>((w >> 12) & 15u);
        out.imm = 0;
        return true;
    case SlowCls::add_sub_ext: {
        const auto imm3 = (w >> 10) & 7u;
        if (imm3 > 4u) [[unlikely]] {
            out = Inst{};
            out.word = w;
            return false;
        }
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        out.rm = static_cast<std::uint8_t>((w >> 16) & 31u);
        out.shift = static_cast<std::uint8_t>((w >> 13) & 7u);
        out.amount = static_cast<std::uint8_t>(imm3);
        out.imm = 0;
        return true;
    }
    case SlowCls::logic_imm: {
        std::uint64_t mask;
        if (!decode_bit_masks((w >> 22) & 1u, (w >> 10) & 63u, (w >> 16) & 63u, tpl.sf, mask)) [[unlikely]] {
            out = Inst{};
            out.word = w;
            return false;
        }
        out = tpl;
        out.word = w;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>((w >> 5) & 31u);
        out.imm = static_cast<std::int64_t>(mask);
        return true;
    }
    default: break;
    }
    out = Inst{};
    out.word = w;
    switch (cls) {
    case SlowCls::udf:
        if ((w & 0xffff0000u) != 0) return false;
        out.kind = Kind::udf;
        out.imm = w & 0xffffu;
        return true;
    case SlowCls::extr: {
        const bool sf = (w >> 31) != 0;
        const auto imms = bits(w, 15, 10);
        if (!sf && imms >= 32u) return false;
        out.kind = Kind::extr;
        out.sf = sf;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.amount = static_cast<std::uint8_t>(imms);
        return true;
    }
    case SlowCls::exception: {
        const auto opc = bits(w, 23, 21), op2 = bits(w, 4, 2), ll = bits(w, 1, 0);
        if (op2 != 0) return false;
        Kind k;
        if (opc == 0 && ll == 1) k = Kind::svc;
        else if (opc == 1 && ll == 0) k = Kind::brk;
        else if (opc == 2 && ll == 0) k = Kind::hlt;
        else return false;
        out.kind = k;
        out.imm = bits(w, 20, 5);
        return true;
    }
    case SlowCls::load_store_reg_pac: {
        if ((w & 0x400u) != 0) {   // LDRAA/LDRAB (PAC disabled: plain loads)
            out.kind = Kind::load_store;
            out.rd = static_cast<std::uint8_t>(w & 31u);
            out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
            out.size = 3;
            out.mem = MemOp::load;
            out.sf = true;
            out.imm = sext((bits(w, 22, 22) << 9) | bits(w, 20, 12), 10) * 8;
            out.mode = bits(w, 11, 11) ? AddrMode::pre : AddrMode::offset;
            return true;
        }
        const auto opc = bits(w, 23, 22);
        if (opc == 3 || (w & 0xc00u) != 0x800u) return false;
        const auto option = bits(w, 15, 13);
        if ((option & 2u) == 0) return false;
        const auto info = kLsClass[(3u << 2) | opc];
        out.kind = info.mem == MemOp::prefetch ? Kind::nop : Kind::load_store;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.size = 3;
        out.mem = info.mem;
        out.sf = info.sf;
        out.mode = AddrMode::reg;
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.shift = static_cast<std::uint8_t>(option);
        out.amount = static_cast<std::uint8_t>(bits(w, 12, 12) ? 3u : 0u);
        return true;
    }
    case SlowCls::load_store_reg: {
        if ((w & 0xc00u) != 0x800u) return false;
        const auto option = bits(w, 15, 13);
        if ((option & 2u) == 0) return false;
        const auto size = bits(w, 31, 30), opc = bits(w, 23, 22);
        const auto info = kLsClass[(size << 2) | opc];
        out.kind = info.mem == MemOp::prefetch ? Kind::nop : Kind::load_store;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.size = static_cast<std::uint8_t>(size);
        out.mem = info.mem;
        out.sf = info.sf;
        out.mode = AddrMode::reg;
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.shift = static_cast<std::uint8_t>(option);
        out.amount = static_cast<std::uint8_t>(bits(w, 12, 12) ? size : 0u);
        return true;
    }
    case SlowCls::adc:
        if ((w & 0xfc00u) != 0) return false;
        out.kind = Kind::adc;
        out.sf = (w >> 31) != 0;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.op = static_cast<std::uint8_t>(bits(w, 30, 30));
        out.s = bits(w, 29, 29) != 0;
        return true;
    case SlowCls::ccmp:
        if ((w & 0x410u) != 0) return false;
        out.kind = Kind::ccmp;
        out.sf = (w >> 31) != 0;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.op = static_cast<std::uint8_t>(bits(w, 30, 30));
        out.imm_form = bits(w, 11, 11) != 0;
        out.imm = out.rm;
        out.cond = static_cast<std::uint8_t>(bits(w, 15, 12));
        out.imms = static_cast<std::uint8_t>(w & 15u);
        out.s = true;
        return true;
    case SlowCls::dp2: {
        std::uint8_t op;
        switch (bits(w, 15, 10)) {
        case 2: op = dp2_udiv; break;
        case 3: op = dp2_sdiv; break;
        case 8: op = dp2_lslv; break;
        case 9: op = dp2_lsrv; break;
        case 10: op = dp2_asrv; break;
        case 11: op = dp2_rorv; break;
        default: return false;
        }
        out.kind = Kind::dp2;
        out.sf = (w >> 31) != 0;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.op = op;
        return true;
    }
    case SlowCls::dp1: {
        const bool sf = (w >> 31) != 0;
        const auto opcode2 = bits(w, 20, 16), opcode = bits(w, 15, 10);
        const auto rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        if (opcode2 == 0) {
            std::uint8_t op;
            switch (opcode) {
            case 0: op = dp1_rbit; break;
            case 1: op = dp1_rev16; break;
            case 2: op = sf ? dp1_rev32 : dp1_rev; break;
            case 3: if (!sf) return false; op = dp1_rev; break;
            case 4: op = dp1_clz; break;
            case 5: op = dp1_cls; break;
            default: return false;
            }
            out.kind = Kind::dp1;
            out.sf = sf;
            out.rd = static_cast<std::uint8_t>(w & 31u);
            out.rn = rn;
            out.rm = 0;
            out.op = op;
            return true;
        }
        if (opcode2 == 1 && sf && (opcode <= 7u || (opcode <= 17u && rn == 31u))) {
            out.kind = Kind::nop;
            out.sf = true;
            out.rd = static_cast<std::uint8_t>(w & 31u);
            out.rn = rn;
            out.rm = 1;
            return true;
        }
        return false;
    }
    case SlowCls::dp3: {
        const auto op31 = bits(w, 23, 21), o0 = bits(w, 15, 15);
        std::uint8_t op;
        switch (op31) {
        case 0: op = o0 ? dp3_msub : dp3_madd; break;
        case 1: op = o0 ? dp3_smsubl : dp3_smaddl; break;
        case 2: if (o0) return false; op = dp3_smulh; break;
        case 5: op = o0 ? dp3_umsubl : dp3_umaddl; break;
        case 6: if (o0) return false; op = dp3_umulh; break;
        default: return false;
        }
        out.kind = Kind::dp3;
        out.sf = (w >> 31) != 0;
        out.rd = static_cast<std::uint8_t>(w & 31u);
        out.rn = static_cast<std::uint8_t>(bits(w, 9, 5));
        out.rm = static_cast<std::uint8_t>(bits(w, 20, 16));
        out.ra = static_cast<std::uint8_t>(bits(w, 14, 10));
        out.op = op;
        return true;
    }
    default:
        return false;
    }
}

} // namespace

bool decode_bit_masks(unsigned n, unsigned imms, unsigned immr, bool sf, std::uint64_t& mask) {
    if (n > static_cast<unsigned>(sf)) return false;
    const unsigned pattern = (n << 6) | (~imms & 0x3fu);
    if (pattern < 2u) return false;
    const unsigned len = static_cast<unsigned>(std::bit_width(pattern)) - 1u;
    const unsigned levels = (1u << len) - 1u;
    const unsigned s = imms & levels;
    if (s == levels) return false;
    const std::uint64_t welem = (1ULL << (s + 1u)) - 1ULL;
    const std::uint64_t rotated = std::rotr(welem * kBitMaskRep[len], static_cast<int>(immr & levels));
    mask = sf ? rotated : static_cast<std::uint32_t>(rotated);
    return true;
}

bool condition_holds(unsigned cond, std::uint32_t nzcv) {
    if (cond >= 14u) return true;
    return ((kCondMask[cond] >> (nzcv >> 28)) & 1u) != 0;
}

bool decode(std::uint32_t w, std::uint64_t pc, Inst& out) {
    const Inst& tpl = kDecodeTable.tpls[kDecodeTable.index[w >> 21]];
    const std::uint64_t m = static_cast<std::uint64_t>(tpl.imm);
    const std::uint8_t fl = static_cast<std::uint8_t>(m >> 48);
    if ((fl & fl_ok) == 0) {
        if (fl == 0) {
            out = Inst{};
            out.word = w;
            return false;
        }
        return decode_slow(static_cast<SlowCls>(fl >> 2), tpl, w, pc, out);
    }
    if ((fl & fl_fail6) && (w & 0x8000u)) [[unlikely]] {
        out = Inst{};
        out.word = w;
        return false;
    }
    const std::uint32_t ip = tpl.word;
    out = tpl;
    out.word = w;
    out.rd = static_cast<std::uint8_t>(w & m);
    out.rn = static_cast<std::uint8_t>((w >> 5) & (m >> 8));
    out.rm = static_cast<std::uint8_t>((w >> 16) & (m >> 16));
    out.ra = static_cast<std::uint8_t>((w >> 10) & (m >> 24));
    out.cond = static_cast<std::uint8_t>(w & (m >> 32));
    out.amount = static_cast<std::uint8_t>(tpl.amount | ((w >> 10) & (m >> 40)));
    const std::uint64_t top_mask = ~0ULL >> ((ip >> 16) & 1u);
    const std::int64_t raw =
        static_cast<std::int64_t>((static_cast<std::uint64_t>(w) << (ip & 63u)) & top_mask) >> ((ip >> 6) & 63u);
    const std::uint64_t base = pc & (0ULL - static_cast<std::uint64_t>((ip >> 17) & 1u));
    out.imm = static_cast<std::int64_t>(base + (static_cast<std::uint64_t>(raw) << ((ip >> 12) & 15u)));
    return true;
}

Use usage(const Inst& d) {
    Use u{};
    switch (d.kind) {
    case Kind::unknown:
    case Kind::nop:
    case Kind::udf:
    case Kind::brk:
    case Kind::hlt:
    case Kind::svc:
    case Kind::branch:
        break;
    case Kind::add_sub_imm:
        u.read = kBitSp[d.rn & 31u];
        u.write = d.s ? kBitZr[d.rd & 31u] : kBitSp[d.rd & 31u];
        u.writes_flags = d.s;
        break;
    case Kind::logic_imm:
        u.read = kBitZr[d.rn & 31u];
        u.write = d.s ? kBitZr[d.rd & 31u] : kBitSp[d.rd & 31u];
        u.writes_flags = d.s;
        break;
    case Kind::move_wide:
        u.read = d.op == 3 ? kBitZr[d.rd & 31u] : 0;
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::adr:
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::bitfield:
        u.read = kBitZr[d.rn & 31u] | (d.op == 1 ? kBitZr[d.rd & 31u] : 0);
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::extr:
    case Kind::dp2:
        u.read = kBitZr[d.rn & 31u] | kBitZr[d.rm & 31u];
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::add_sub_shift:
    case Kind::logic_shift:
        u.read = kBitZr[d.rn & 31u] | kBitZr[d.rm & 31u];
        u.write = kBitZr[d.rd & 31u];
        u.writes_flags = d.s;
        break;
    case Kind::add_sub_ext:
        u.read = kBitSp[d.rn & 31u] | kBitZr[d.rm & 31u];
        u.write = d.s ? kBitZr[d.rd & 31u] : kBitSp[d.rd & 31u];
        u.writes_flags = d.s;
        break;
    case Kind::adc:
        u.read = kBitZr[d.rn & 31u] | kBitZr[d.rm & 31u];
        u.write = kBitZr[d.rd & 31u];
        u.reads_flags = true;
        u.writes_flags = d.s;
        break;
    case Kind::ccmp:
        u.read = kBitZr[d.rn & 31u] | (d.imm_form ? 0 : kBitZr[d.rm & 31u]);
        u.reads_flags = d.cond < 14;
        u.writes_flags = true;
        break;
    case Kind::csel:
        u.read = kBitZr[d.rn & 31u] | kBitZr[d.rm & 31u];
        u.write = kBitZr[d.rd & 31u];
        u.reads_flags = d.cond < 14;
        break;
    case Kind::dp1:
        u.read = kBitZr[d.rn & 31u];
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::dp3:
        u.read = kBitZr[d.rn & 31u] | kBitZr[d.rm & 31u] | (d.op <= dp3_umsubl ? kBitZr[d.ra & 31u] : 0);
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::load_store:
        u.may_fault = true;
        u.read = kBitSp[d.rn & 31u] | (d.mode == AddrMode::reg ? kBitZr[d.rm & 31u] : 0);
        if (d.mem == MemOp::store) u.read |= kBitZr[d.rd & 31u];
        else u.write |= kBitZr[d.rd & 31u];
        if (d.mode == AddrMode::pre || d.mode == AddrMode::post) u.write |= kBitSp[d.rn & 31u];
        break;
    case Kind::load_store_pair:
        u.may_fault = true;
        u.read = kBitSp[d.rn & 31u];
        if (d.mem == MemOp::store) u.read |= kBitZr[d.rd & 31u] | kBitZr[d.ra & 31u];
        else u.write |= kBitZr[d.rd & 31u] | kBitZr[d.ra & 31u];
        if (d.mode == AddrMode::pre || d.mode == AddrMode::post) u.write |= kBitSp[d.rn & 31u];
        break;
    case Kind::load_literal:
        u.may_fault = true;
        u.write = kBitZr[d.rd & 31u];
        break;
    case Kind::branch_link:
        u.write = 1u << 30;
        break;
    case Kind::branch_cond:
        u.reads_flags = d.cond < 14;
        break;
    case Kind::compare_branch:
    case Kind::test_branch:
        u.read = kBitZr[d.rd & 31u];
        break;
    case Kind::branch_reg:
    case Kind::ret:
        u.read = kBitZr[d.rn & 31u];
        break;
    case Kind::branch_link_reg:
        u.read = kBitZr[d.rn & 31u];
        u.write = 1u << 30;
        break;
    }
    return u;
}

} // namespace transmute::fx::core
