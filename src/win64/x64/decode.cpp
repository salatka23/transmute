#include "win64/x64/x64.hpp"
#include "win64/x64/x87.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <sstream>

namespace transmute::win64 {
namespace {

using Word = std::uint64_t;
using Byte = std::uint8_t;
constexpr std::array alu{Op::Add, Op::Or, Op::Adc, Op::Sbb, Op::And, Op::Sub, Op::Xor, Op::Cmp};
constexpr std::array shifts{Op::Rol, Op::Ror, Op::Rcl, Op::Rcr, Op::Shl, Op::Shr, Op::Shl, Op::Sar};
constexpr std::array bitops{Op::Bt, Op::Bts, Op::Btr, Op::Btc};

inline Operand literal(Word value, unsigned width) {
    Operand o;
    o.kind = Kind::Imm;
    o.width = static_cast<std::uint16_t>(width);
    o.imm = value & (UINT64_MAX >> (64 - width));
    return o;
}

inline void init_imm(Operand& o, Word value, unsigned width) {
    o.kind = Kind::Imm;
    o.width = static_cast<std::uint16_t>(width);
    o.imm = value & (UINT64_MAX >> (64 - width));
}

consteval std::array<bool, 128> make_lockable_table() {
    std::array<bool, 128> t{};
    for (Op op : {Op::Add, Op::Adc, Op::Sub, Op::Sbb, Op::And, Op::Or, Op::Xor, Op::Xadd,
                  Op::Cmpxchg, Op::CmpxchgPair, Op::Inc, Op::Dec, Op::Not, Op::Neg,
                  Op::Bts, Op::Btr, Op::Btc, Op::Xchg}) {
        t[static_cast<unsigned>(op)] = true;
    }
    return t;
}
constexpr auto lockable_table = make_lockable_table();

inline bool lockable(Op op) {
    const auto idx = static_cast<unsigned>(op);
    return idx < lockable_table.size() && lockable_table[idx];
}

// Unified 1-byte opcode table (2 bytes/entry = 512 bytes total, 8 cache lines)
// for the prefix-free / single-REX fast path.
enum class PrimaryKind : Byte {
    BinaryRM = 0, // MOV 88..8B, ALU 00..3B, TEST 84..85, XCHG 86..87, LEA 8D, MOVSXD 63 (~44%)
    RelBranch,    // Jcc8 70..7F, CALL E8, JMP E9/EB (~15%)
    Simple,       // C3 RET, CC INT3, C9 LEAVE, 90..97 NOP/XCHG, 98/99 CBW/CWD, C2 RET imm16 (~11%)
    Esc0F,        // 0F ... (~7%)
    AluImm,       // 80, 81, 83 (~7%)
    PushPop,      // PUSH/POP r64 50..5F (~5%)
    OtherFast,    // 04..3D, A8/A9, 68/6A, 69/6B, C0/C1/D0..D3, F6/F7, FE/FF (~4%)
    MovImmReg,    // B0..BF (~3%)
    MovImmRM,     // C6, C7 (~1.3%)
    Slow,         // prefixes, VEX, x87, strings, invalid (~4.8%)
};

// Low 4 bits of PrimaryEntry::meta = PrimaryKind, high 4 bits = kind-specific flags.
constexpr Byte F_TO_REG  = 1u << 4; // BinaryRM: ModRM.reg is dst (else src)
constexpr Byte F_BYTE    = 1u << 5; // BinaryRM: 8-bit operand width
constexpr Byte F_LEA     = 1u << 6; // BinaryRM: LEA (mode==3 -> #UD)
constexpr Byte F_MOVSXD  = 1u << 7; // BinaryRM: rm is 32-bit, reg is w
constexpr Byte F_REL32   = 1u << 4; // RelBranch: 32-bit disp (else 8-bit)
constexpr Byte F_HAS_CC  = 1u << 5; // RelBranch: set d.cc = b & 15

struct PrimaryEntry {
    Byte meta; // low 4 bits = PrimaryKind, high 4 bits = flags
    Byte op;   // static_cast<Byte>(Op)
    constexpr PrimaryKind kind() const { return static_cast<PrimaryKind>(meta & 0x0fu); }
};
static_assert(sizeof(PrimaryEntry) == 2);

consteval PrimaryEntry pe(PrimaryKind k, Byte flags, Op op) {
    return {static_cast<Byte>(static_cast<Byte>(k) | flags), static_cast<Byte>(op)};
}

consteval std::array<PrimaryEntry, 256> make_primary_table() {
    std::array<PrimaryEntry, 256> t{};
    for (auto& e : t) e = pe(PrimaryKind::Slow, 0, Op::Nop);
    for (unsigned b = 0; b < 0x40; ++b) {
        const unsigned lo = b & 7;
        const Op op = alu[b >> 3];
        if (lo <= 3) {
            const Byte fl = ((lo & 2) ? F_TO_REG : 0) | ((lo & 1) ? 0 : F_BYTE);
            t[b] = pe(PrimaryKind::BinaryRM, fl, op);
        } else if (lo <= 5) {
            t[b] = pe(PrimaryKind::OtherFast, 0, op);
        }
    }
    for (unsigned b = 0x50; b <= 0x5f; ++b)
        t[b] = pe(PrimaryKind::PushPop, 0, (b & 8) ? Op::Pop : Op::Push);
    t[0x63] = pe(PrimaryKind::BinaryRM, F_TO_REG | F_MOVSXD, Op::Movsx);
    t[0x68] = t[0x6a] = pe(PrimaryKind::OtherFast, 0, Op::Push);
    t[0x69] = t[0x6b] = pe(PrimaryKind::OtherFast, 0, Op::Imul);
    for (unsigned b = 0x70; b <= 0x7f; ++b)
        t[b] = pe(PrimaryKind::RelBranch, F_HAS_CC, Op::Jcc);
    t[0x80] = t[0x81] = t[0x83] = pe(PrimaryKind::AluImm, 0, Op::Add);
    t[0x84] = pe(PrimaryKind::BinaryRM, F_BYTE, Op::Test);
    t[0x85] = pe(PrimaryKind::BinaryRM, 0, Op::Test);
    t[0x86] = pe(PrimaryKind::BinaryRM, F_BYTE, Op::Xchg);
    t[0x87] = pe(PrimaryKind::BinaryRM, 0, Op::Xchg);
    t[0x88] = pe(PrimaryKind::BinaryRM, F_BYTE, Op::Mov);
    t[0x89] = pe(PrimaryKind::BinaryRM, 0, Op::Mov);
    t[0x8a] = pe(PrimaryKind::BinaryRM, F_TO_REG | F_BYTE, Op::Mov);
    t[0x8b] = pe(PrimaryKind::BinaryRM, F_TO_REG, Op::Mov);
    t[0x8d] = pe(PrimaryKind::BinaryRM, F_TO_REG | F_LEA, Op::Lea);
    for (unsigned b = 0x90; b <= 0x97; ++b) t[b] = pe(PrimaryKind::Simple, 0, Op::Nop);
    t[0x98] = pe(PrimaryKind::Simple, 0, Op::Cbw);
    t[0x99] = pe(PrimaryKind::Simple, 0, Op::Cwd);
    t[0xa8] = t[0xa9] = pe(PrimaryKind::OtherFast, 0, Op::Test);
    for (unsigned b = 0xb0; b <= 0xbf; ++b) t[b] = pe(PrimaryKind::MovImmReg, 0, Op::Mov);
    t[0xc0] = t[0xc1] = t[0xd0] = t[0xd1] = t[0xd2] = t[0xd3] = pe(PrimaryKind::OtherFast, 0, Op::Shl);
    t[0xc2] = pe(PrimaryKind::Simple, 0, Op::Ret);
    t[0xc3] = pe(PrimaryKind::Simple, 0, Op::Ret);
    t[0xc6] = t[0xc7] = pe(PrimaryKind::MovImmRM, 0, Op::Mov);
    t[0xc9] = pe(PrimaryKind::Simple, 0, Op::Leave);
    t[0xcc] = pe(PrimaryKind::Simple, 0, Op::Int3);
    t[0xe8] = pe(PrimaryKind::RelBranch, F_REL32, Op::Call);
    t[0xe9] = pe(PrimaryKind::RelBranch, F_REL32, Op::Jmp);
    t[0xeb] = pe(PrimaryKind::RelBranch, 0, Op::Jmp);
    t[0xf6] = t[0xf7] = pe(PrimaryKind::OtherFast, 0, Op::Test);
    t[0xfe] = t[0xff] = pe(PrimaryKind::OtherFast, 0, Op::Inc);
    t[0x0f] = pe(PrimaryKind::Esc0F, 0, Op::Nop);
    return t;
}
constexpr auto primary_table = make_primary_table();

// 256-byte ModRM classification table (4 cache lines) for branchless memory decode.
// bits 0..2: disp_len (0, 1, 4; exact for non-SIB and SIB with mode != 0)
// bit 4: has_sib (mod < 0xc0 && (mod & 7) == 4)
// bit 5: rip_rel ((mod & 0xc7) == 0x05)
// bit 6: mode0_sib (mod < 0x40 && (mod & 7) == 4)
constexpr Byte M_HAS_SIB   = 1u << 4;
constexpr Byte M_RIP_REL   = 1u << 5;
constexpr Byte M_MODE0_SIB = 1u << 6;

consteval std::array<Byte, 256> make_modrm_table() {
    std::array<Byte, 256> t{};
    for (unsigned m = 0; m < 256; ++m) {
        const unsigned mode = m >> 6;
        const unsigned rm = m & 7;
        if (mode != 3) {
            Byte v = 0;
            if (rm == 4) {
                v |= M_HAS_SIB;
                if (mode == 0) v |= M_MODE0_SIB;
                else v |= static_cast<Byte>(mode == 1 ? 1u : 4u);
            } else if (mode == 0 && rm == 5) {
                v |= M_RIP_REL | 4u;
            } else if (mode == 1) {
                v |= 1u;
            } else if (mode == 2) {
                v |= 4u;
            }
            t[m] = v;
        }
    }
    return t;
}
constexpr auto modrm_table = make_modrm_table();

// Unified 0x0F 2-byte fast table (2 bytes/entry = 512 bytes total).
enum class Esc0FKind : Byte {
    Slow = 0,
    BinaryRM,
    Jcc32,
    Setcc,
    HintNop,
    Bswap,
    BitImm,
    DoubleShift,
};

constexpr Byte E0F_TO_REG = 1u << 3;
constexpr Byte E0F_BYTE   = 1u << 4;
constexpr Byte E0F_RM8    = 1u << 5;
constexpr Byte E0F_RM16   = 1u << 6;
constexpr Byte E0F_HAS_CC = 1u << 7;

struct Esc0FEntry {
    Byte meta; // low 3 bits = Esc0FKind, high 5 bits = flags
    Byte op;
    constexpr Esc0FKind kind() const { return static_cast<Esc0FKind>(meta & 7u); }
};
static_assert(sizeof(Esc0FEntry) == 2);

consteval Esc0FEntry e0f(Esc0FKind k, Byte flags, Op op) {
    return {static_cast<Byte>(static_cast<Byte>(k) | flags), static_cast<Byte>(op)};
}

consteval std::array<Esc0FEntry, 256> make_0f_table() {
    std::array<Esc0FEntry, 256> t{};
    t[0x18] = t[0x1e] = t[0x1f] = e0f(Esc0FKind::HintNop, 0, Op::Nop);
    for (unsigned b = 0x40; b <= 0x4f; ++b)
        t[b] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG | E0F_HAS_CC, Op::Cmov);
    for (unsigned b = 0x80; b <= 0x8f; ++b)
        t[b] = e0f(Esc0FKind::Jcc32, E0F_HAS_CC, Op::Jcc);
    for (unsigned b = 0x90; b <= 0x9f; ++b)
        t[b] = e0f(Esc0FKind::Setcc, E0F_HAS_CC, Op::Setcc);
    t[0xa3] = e0f(Esc0FKind::BinaryRM, 0, Op::Bt);
    t[0xab] = e0f(Esc0FKind::BinaryRM, 0, Op::Bts);
    t[0xb3] = e0f(Esc0FKind::BinaryRM, 0, Op::Btr);
    t[0xbb] = e0f(Esc0FKind::BinaryRM, 0, Op::Btc);
    t[0xa4] = t[0xa5] = e0f(Esc0FKind::DoubleShift, 0, Op::Shld);
    t[0xac] = t[0xad] = e0f(Esc0FKind::DoubleShift, 0, Op::Shrd);
    t[0xaf] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG, Op::Imul);
    t[0xb0] = e0f(Esc0FKind::BinaryRM, E0F_BYTE, Op::Cmpxchg);
    t[0xb1] = e0f(Esc0FKind::BinaryRM, 0, Op::Cmpxchg);
    t[0xb6] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG | E0F_RM8, Op::Movzx);
    t[0xb7] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG | E0F_RM16, Op::Movzx);
    t[0xbe] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG | E0F_RM8, Op::Movsx);
    t[0xbf] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG | E0F_RM16, Op::Movsx);
    t[0xba] = e0f(Esc0FKind::BitImm, 0, Op::Bt);
    t[0xbc] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG, Op::Bsf);
    t[0xbd] = e0f(Esc0FKind::BinaryRM, E0F_TO_REG, Op::Bsr);
    t[0xc0] = e0f(Esc0FKind::BinaryRM, E0F_BYTE, Op::Xadd);
    t[0xc1] = e0f(Esc0FKind::BinaryRM, 0, Op::Xadd);
    for (unsigned b = 0xc8; b <= 0xcf; ++b)
        t[b] = e0f(Esc0FKind::Bswap, 0, Op::Bswap);
    return t;
}
constexpr auto esc0f_table = make_0f_table();

// Compact VEX validation rules (Intel SDM Vol. 2).
enum class VexRule : Byte {
    Ok = 0,
    M1_Mov1011,
    M1_Mov1216,
    M1_NoWideNoExtra,
    M1_NoWide,
    M1_ScalarExtra,
    M1_NoExtra,
    M2_Perm,
    M2_NoW,
    M2_NoExtra,
    M3_NoExtra,
    M3_NoExtraNoWide,
    M3_NoWide,
};

consteval std::array<std::array<VexRule, 256>, 3> make_vex_rules() {
    std::array<std::array<VexRule, 256>, 3> t{};
    auto& m1 = t[0];
    m1[0x10] = m1[0x11] = VexRule::M1_Mov1011;
    m1[0x12] = m1[0x16] = VexRule::M1_Mov1216;
    for (unsigned b : {0x13u, 0x17u, 0x6eu, 0x7eu, 0xc5u, 0xd6u}) m1[b] = VexRule::M1_NoWideNoExtra;
    m1[0xc4] = VexRule::M1_NoWide;
    for (unsigned b : {0x51u, 0x52u, 0x53u, 0x5au}) m1[b] = VexRule::M1_ScalarExtra;
    for (unsigned b : {0x28u, 0x29u, 0x2bu, 0x2cu, 0x2du, 0x2eu, 0x2fu, 0x50u, 0x5bu,
                       0x6fu, 0x70u, 0x77u, 0x7fu, 0xd7u, 0xe6u, 0xe7u, 0xf0u}) {
        m1[b] = VexRule::M1_NoExtra;
    }
    auto& m2 = t[1];
    m2[0x16] = m2[0x36] = VexRule::M2_Perm;
    for (unsigned b : {0x0cu, 0x0du, 0x0eu, 0x0fu, 0x46u}) m2[b] = VexRule::M2_NoW;
    for (unsigned b = 0x1c; b <= 0x1e; ++b) m2[b] = VexRule::M2_NoExtra;
    for (unsigned b = 0x20; b <= 0x25; ++b) m2[b] = VexRule::M2_NoExtra;
    for (unsigned b = 0x30; b <= 0x35; ++b) m2[b] = VexRule::M2_NoExtra;
    auto& m3 = t[2];
    m3[0x08] = m3[0x09] = VexRule::M3_NoExtra;
    for (unsigned b = 0x14; b <= 0x17; ++b) m3[b] = VexRule::M3_NoExtraNoWide;
    for (unsigned b = 0x20; b <= 0x22; ++b) m3[b] = VexRule::M3_NoWide;
    return t;
}
constexpr auto vex_rules = make_vex_rules();

consteval std::array<bool, 256> make_map1_packed_int() {
    std::array<bool, 256> t{};
    for (unsigned b = 0x60; b <= 0x6d; ++b) t[b] = true;
    for (unsigned b = 0x74; b <= 0x76; ++b) t[b] = true;
    for (unsigned b = 0xd1; b <= 0xd5; ++b) t[b] = true;
    for (unsigned b = 0xd8; b <= 0xe5; ++b) t[b] = true;
    for (unsigned b = 0xe8; b <= 0xef; ++b) t[b] = true;
    for (unsigned b = 0xf1; b <= 0xf6; ++b) t[b] = true;
    for (unsigned b = 0xf8; b <= 0xfe; ++b) t[b] = true;
    return t;
}
constexpr auto map1_packed_int = make_map1_packed_int();

consteval std::array<bool, 256> make_map1_scalar_fp() {
    std::array<bool, 256> t{};
    for (unsigned b : {0x10u, 0x11u, 0x2au, 0x2cu, 0x2du, 0x51u, 0x58u, 0x59u, 0x5au,
                       0x5cu, 0x5du, 0x5eu, 0x5fu, 0xc2u}) {
        t[b] = true;
    }
    return t;
}
constexpr auto map1_scalar_fp = make_map1_scalar_fp();

enum class Map2Kind : Byte {
    Invalid = 0, FullVec, LegacyFull, VexFull, VexMaskTest, Movntdqa,
    Phminposuw, Vcvtph2ps, Vmaskmov, Fma3, Broadcast, PmovExtend,
};

consteval std::array<Map2Kind, 256> make_map2_table() {
    std::array<Map2Kind, 256> t{};
    for (unsigned b = 0x00; b <= 0x0b; ++b) t[b] = Map2Kind::FullVec;
    for (unsigned b : {0x17u, 0x1cu, 0x1du, 0x1eu, 0x28u, 0x29u, 0x2bu, 0x37u}) t[b] = Map2Kind::FullVec;
    for (unsigned b = 0x38; b <= 0x40; ++b) t[b] = Map2Kind::FullVec;
    t[0x10] = t[0x14] = t[0x15] = Map2Kind::LegacyFull;
    for (unsigned b : {0x0cu, 0x0du, 0x16u, 0x36u, 0x45u, 0x46u, 0x47u}) t[b] = Map2Kind::VexFull;
    t[0x0e] = t[0x0f] = Map2Kind::VexMaskTest;
    t[0x2a] = Map2Kind::Movntdqa;
    t[0x41] = Map2Kind::Phminposuw;
    t[0x13] = Map2Kind::Vcvtph2ps;
    for (unsigned b : {0x2cu, 0x2du, 0x2eu, 0x2fu, 0x8cu, 0x8eu}) t[b] = Map2Kind::Vmaskmov;
    for (unsigned b = 0x96; b <= 0xbf; ++b) if ((b & 15) >= 6) t[b] = Map2Kind::Fma3;
    for (unsigned b : {0x18u, 0x19u, 0x1au, 0x58u, 0x59u, 0x5au, 0x78u, 0x79u}) t[b] = Map2Kind::Broadcast;
    for (unsigned b = 0x20; b <= 0x25; ++b) t[b] = Map2Kind::PmovExtend;
    for (unsigned b = 0x30; b <= 0x35; ++b) t[b] = Map2Kind::PmovExtend;
    return t;
}
constexpr auto map2_table = make_map2_table();

enum class Map3Kind : Byte {
    Invalid = 0, Plain, RoundScalar, BlendLegacy, VexPermImm, VexPerm2,
    VexBlend, PcmpStr, Pextr, Lane128, Vcvtps2ph, Insertps, Pinsr,
};

consteval std::array<Map3Kind, 256> make_map3_table() {
    std::array<Map3Kind, 256> t{};
    for (unsigned b : {0x08u, 0x09u, 0x0fu, 0x40u, 0x41u, 0x42u}) t[b] = Map3Kind::Plain;
    t[0x0a] = t[0x0b] = Map3Kind::RoundScalar;
    t[0x0c] = t[0x0d] = t[0x0e] = Map3Kind::BlendLegacy;
    for (unsigned b : {0x00u, 0x01u, 0x04u, 0x05u}) t[b] = Map3Kind::VexPermImm;
    t[0x06] = t[0x46] = Map3Kind::VexPerm2;
    for (unsigned b : {0x02u, 0x4au, 0x4bu, 0x4cu}) t[b] = Map3Kind::VexBlend;
    for (unsigned b = 0x60; b <= 0x63; ++b) t[b] = Map3Kind::PcmpStr;
    for (unsigned b = 0x14; b <= 0x17; ++b) t[b] = Map3Kind::Pextr;
    for (unsigned b : {0x18u, 0x19u, 0x38u, 0x39u}) t[b] = Map3Kind::Lane128;
    t[0x1d] = Map3Kind::Vcvtps2ph;
    t[0x21] = Map3Kind::Insertps;
    t[0x20] = t[0x22] = Map3Kind::Pinsr;
    return t;
}
constexpr auto map3_table = make_map3_table();

consteval std::array<bool, 256> make_mmx_packed() {
    std::array<bool, 256> t{};
    for (unsigned b = 0x60; b <= 0x6b; ++b) t[b] = true;
    for (unsigned b = 0x6f; b <= 0x76; ++b) t[b] = true;
    for (unsigned b = 0xd1; b <= 0xd5; ++b) t[b] = true;
    for (unsigned b = 0xd7; b <= 0xe5; ++b) t[b] = true;
    for (unsigned b = 0xe8; b <= 0xef; ++b) t[b] = true;
    for (unsigned b = 0xf1; b <= 0xfe; ++b) t[b] = true;
    return t;
}
constexpr auto mmx_packed_table = make_mmx_packed();

[[gnu::always_inline]] inline std::int32_t load_s32(const Byte* p) {
    std::int32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

[[gnu::always_inline]] inline std::uint16_t load_u16(const Byte* p) {
    std::uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

[[gnu::always_inline]] inline Word load_u64(const Byte* p) {
    Word v;
    std::memcpy(&v, p, 8);
    return v;
}

template<bool Maybe8 = true>
[[gnu::always_inline]] inline void fast_set_reg(Operand& o, unsigned index, unsigned bits, Byte rex) {
    o.kind = Kind::Reg;
    o.width = static_cast<std::uint16_t>(bits);
    if constexpr (Maybe8) {
        const bool hi = !rex && bits == 8 && (index & ~3u) == 4;
        o.high = hi;
        o.reg = static_cast<Byte>(index - (hi ? 4u : 0u));
    } else {
        o.reg = static_cast<Byte>(index);
    }
}

// Table-driven ModRM/SIB/displacement fast decoder. Uses a 256-byte ModRM
// lookup table + branchless displacement load. Caller guarantees >= 15 bytes
// at instruction start and cur <= start + 4.
template<bool Maybe8 = true>
[[gnu::always_inline]] inline const Byte* fast_rm(Operand& out, const Byte* cur, Byte mod, unsigned bits, Byte rex) {
    const unsigned rm = mod & 7;
    // Register operands need no table lookup. Test the mode directly so
    // its branch does not depend on a second load after the ModRM byte.
    if (mod >= 0xc0) {
        fast_set_reg<Maybe8>(out, rm | ((rex & 1) << 3), bits, rex);
        return cur;
    }
    const Byte meta = modrm_table[mod];
    out.kind = Kind::Mem;
    out.width = static_cast<std::uint16_t>(bits);
    auto& a = out.mem;
    unsigned disp_len = meta & 7u;
    const unsigned rip_rel = (meta >> 5) & 1u;
    Byte base_reg = static_cast<Byte>(rm | ((rex & 1) << 3));
    if (meta & M_HAS_SIB) {
        const Byte sib = *cur++;
        a.scale = static_cast<Byte>(1u << (sib >> 6));
        const Byte idx = static_cast<Byte>(((sib >> 3) & 7) | ((rex & 2) << 2));
        a.index = idx == Rsp ? no_reg : idx;
        const bool no_base = ((meta & M_MODE0_SIB) != 0) & ((sib & 7) == 5);
        base_reg = no_base ? no_reg : static_cast<Byte>((sib & 7) | ((rex & 1) << 3));
        if (no_base) disp_len = 4;
    }
    a.rip_relative = rip_rel != 0;
    a.base = rip_rel ? no_reg : base_reg;
    const std::int32_t raw32 = load_s32(cur);
    const std::int64_t d1 = static_cast<std::int8_t>(raw32);
    a.disp = (disp_len == 1) ? d1 : (disp_len ? std::int64_t{raw32} : std::int64_t{0});
    return cur + disp_len;
}

[[gnu::always_inline]] inline const Byte* skip_rm(const Byte* cur, Byte mod) {
    const Byte meta = modrm_table[mod];
    unsigned disp_len = meta & 7u;
    if (meta & M_HAS_SIB) {
        const Byte sib = *cur++;
        if (((meta & M_MODE0_SIB) != 0) & ((sib & 7) == 5)) disp_len = 4;
    }
    return cur + disp_len;
}

[[gnu::always_inline]] inline const Byte* fast_imm_alu(Operand& o, const Byte* cur, unsigned width, bool imm8) {
    o.kind = Kind::Imm;
    o.width = static_cast<std::uint16_t>(width);
    if (imm8) {
        const auto s = static_cast<std::int64_t>(static_cast<std::int8_t>(*cur));
        o.imm = static_cast<Word>(s) & (UINT64_MAX >> (64 - width));
        return cur + 1;
    }
    if (width == 8) {
        o.imm = *cur;
        return cur + 1;
    }
    const auto s = static_cast<std::int64_t>(load_s32(cur));
    o.imm = width == 64 ? static_cast<Word>(s) : static_cast<Word>(static_cast<std::uint32_t>(s));
    return cur + 4;
}

// Secondary fast path for less-frequent integer opcodes (kept out-of-line from
// the top BinaryRM/Branch/PushPop/AluImm paths so decode() stays tiny).
[[gnu::noinline]] bool fast_decode_other(Decoded& d, Word rip, const Byte* start, const Byte* cur,
                                         Byte b, Byte rex, unsigned w) {
    switch (b) {
    case 0x04: case 0x05: case 0x0c: case 0x0d: case 0x14: case 0x15: case 0x1c: case 0x1d:
    case 0x24: case 0x25: case 0x2c: case 0x2d: case 0x34: case 0x35: case 0x3c: case 0x3d: {
        const unsigned bw = (b & 1) ? w : 8u;
        d.op = alu[b >> 3];
        d.dst.kind = Kind::Reg;
        d.dst.width = static_cast<std::uint16_t>(bw);
        d.dst.reg = Rax;
        cur = fast_imm_alu(d.src, cur, bw, false);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case 0xa8: case 0xa9: {
        const unsigned bw = (b & 1) ? w : 8u;
        d.op = Op::Test;
        d.dst.kind = Kind::Reg;
        d.dst.width = static_cast<std::uint16_t>(bw);
        d.dst.reg = Rax;
        cur = fast_imm_alu(d.src, cur, bw, false);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case 0x68: case 0x6a:
        d.op = Op::Push;
        cur = fast_imm_alu(d.dst, cur, 64, b == 0x6a);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    case 0x69: case 0x6b: {
        const Byte mod = *cur++;
        d.op = Op::Imul;
        fast_set_reg(d.dst, ((mod >> 3) & 7) | ((rex & 4) << 1), w, rex);
        cur = fast_rm(d.src, cur, mod, w, rex);
        cur = fast_imm_alu(d.aux, cur, w, b == 0x6b);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
        const Byte mod = *cur++;
        const unsigned bw = (b & 1) ? w : 8u;
        d.op = shifts[(mod >> 3) & 7];
        cur = fast_rm(d.dst, cur, mod, bw, rex);
        if (b < 0xd0) {
            d.src.kind = Kind::Imm;
            d.src.width = 8;
            d.src.imm = *cur++;
        } else if (b & 2) {
            d.src.kind = Kind::Reg;
            d.src.width = 8;
            d.src.reg = Rcx;
        } else {
            d.src.kind = Kind::Imm;
            d.src.width = 8;
            d.src.imm = 1;
        }
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case 0xf6: case 0xf7: {
        const Byte mod = *cur++;
        const Byte grp = (mod >> 3) & 7;
        const unsigned bw = (b & 1) ? w : 8u;
        constexpr std::array g3ops{Op::Test, Op::Test, Op::Not, Op::Neg, Op::Mul, Op::Imul, Op::Div, Op::Idiv};
        d.op = g3ops[grp];
        cur = fast_rm(grp >= 4 ? d.src : d.dst, cur, mod, bw, rex);
        if (grp <= 1) cur = fast_imm_alu(d.src, cur, bw, false);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case 0xfe: case 0xff: {
        const Byte mod = *cur++;
        const Byte grp = (mod >> 3) & 7;
        if (grp < 2) {
            d.op = grp ? Op::Dec : Op::Inc;
            cur = fast_rm(d.dst, cur, mod, (b & 1) ? w : 8u, rex);
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (b == 0xfe || grp == 7) {
            cur = skip_rm(cur, mod);
            d.op = Op::Ud2;
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (grp == 2 || grp == 4 || grp == 6) {
            d.op = grp == 2 ? Op::Call : grp == 4 ? Op::Jmp : Op::Push;
            cur = fast_rm(d.dst, cur, mod, 64, rex);
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (mod >= 0xc0) {
            d.op = Op::Ud2;
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false; // far branch fail path
    }
    default:
        return false;
    }
}

// Legacy map-1 SSE/SSE2 fast decoder for prefix in {0, 0x66, 0xf2, 0xf3}.
// Keeps Decoder's slow path out of hot floating-point / vector code without
// mutating `d` unless the opcode is committed.
[[gnu::noinline]] bool fast_decode_sse1(Decoded& d, Word rip, const Byte* start, const Byte* cur,
                                        Byte b2, Byte prefix, Byte rex) {
    bool to_rm = false, immediate = false, reg_gpr = false, rm_gpr = false;
    unsigned reg_bits = 128, rm_bits = 128;
    const unsigned integer = (rex & 8) ? 64u : 32u;
    if (prefix == 0) {
        switch (b2) {
        case 0x10: case 0x11: case 0x28: case 0x29:
        case 0x14: case 0x15:
        case 0x51: case 0x54: case 0x55: case 0x56: case 0x57:
        case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
            to_rm = (b2 == 0x11 || b2 == 0x29);
            break;
        case 0x2e: case 0x2f:
            reg_bits = rm_bits = 32;
            break;
        default:
            return false;
        }
    } else if (prefix == 0x66) {
        switch (b2) {
        case 0x10: case 0x11: case 0x28: case 0x29:
        case 0x14: case 0x15:
        case 0x51: case 0x54: case 0x55: case 0x56: case 0x57:
        case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f:
        case 0x6f: case 0x7f:
            to_rm = (b2 == 0x11 || b2 == 0x29 || b2 == 0x7f);
            break;
        case 0x2e: case 0x2f:
            reg_bits = rm_bits = 64;
            break;
        case 0x6e: case 0x7e:
            rm_gpr = true;
            rm_bits = integer;
            to_rm = (b2 == 0x7e);
            break;
        case 0x70:
            immediate = true;
            break;
        case 0xd6:
            rm_bits = 64;
            to_rm = true;
            break;
        case 0xd7: {
            const Byte mod = *cur;
            if (mod < 0xc0) return false;
            reg_gpr = true;
            reg_bits = 32;
            break;
        }
        default:
            if (!map1_packed_int[b2]) return false;
            break;
        }
    } else {
        // 0xf2 (double scalar) or 0xf3 (single scalar + movdqu/movq)
        const bool single = (prefix == 0xf3);
        const unsigned fpbits = single ? 32u : 64u;
        switch (b2) {
        case 0x10: case 0x11:
            reg_bits = rm_bits = fpbits;
            to_rm = (b2 == 0x11);
            break;
        case 0x51: case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2:
            reg_bits = rm_bits = fpbits;
            immediate = (b2 == 0xc2);
            break;
        case 0x2a:
            rm_gpr = true;
            rm_bits = integer;
            break;
        case 0x2c: case 0x2d:
            reg_gpr = true;
            reg_bits = integer;
            rm_bits = fpbits;
            break;
        case 0x5a:
            reg_bits = 96u - fpbits;
            rm_bits = fpbits;
            break;
        case 0x70:
            immediate = true;
            break;
        case 0x6f: case 0x7f:
            if (!single) return false;
            to_rm = (b2 == 0x7f);
            break;
        case 0x7e:
            if (!single) return false;
            rm_bits = 64;
            break;
        default:
            return false;
        }
    }
    const Byte mod = *cur++;
    d.op = Op::Simd;
    if (prefix >= 0xf2) d.rep = prefix;
    d.variant = static_cast<std::uint16_t>((unsigned(prefix) << 8) | b2);
    d.rex_w = (rex & 8) != 0;
    Operand& reg_op = to_rm ? d.src : d.dst;
    Operand& rm_op = to_rm ? d.dst : d.src;
    reg_op.kind = reg_gpr ? Kind::Reg : Kind::Xmm;
    reg_op.width = static_cast<std::uint16_t>(reg_bits);
    reg_op.reg = static_cast<Byte>(((mod >> 3) & 7) | ((rex & 4) << 1));
    cur = fast_rm<false>(rm_op, cur, mod, rm_bits, rex);
    if (!rm_gpr && rm_op.kind == Kind::Reg) rm_op.kind = Kind::Xmm;
    if (immediate) {
        d.aux.kind = Kind::Imm;
        d.aux.width = 8;
        d.aux.imm = *cur++;
    }
    d.next = rip + static_cast<Word>(cur - start);
    return true;
}

inline bool fast_decode_0f(Decoded& d, Word rip, const Byte* start, const Byte* cur,
                           Byte rex, unsigned w) {
    const Byte b2 = *cur++;
    const auto e = esc0f_table[b2];
    const auto kind = e.kind();
    if (kind == Esc0FKind::BinaryRM) {
        const Byte mod = *cur++;
        d.op = static_cast<Op>(e.op);
        d.cc = (e.meta & E0F_HAS_CC) ? (b2 & 15) : 0;
        const bool to_reg = (e.meta & E0F_TO_REG) != 0;
        const unsigned reg_bits = (e.meta & E0F_BYTE) ? 8u : w;
        const unsigned rm_bits = (e.meta & (E0F_BYTE | E0F_RM8)) ? 8u : (e.meta & E0F_RM16) ? 16u : w;
        fast_set_reg(to_reg ? d.dst : d.src, ((mod >> 3) & 7) | ((rex & 4) << 1), reg_bits, rex);
        cur = fast_rm(to_reg ? d.src : d.dst, cur, mod, rm_bits, rex);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    if (kind == Esc0FKind::Jcc32) {
        const auto off = static_cast<std::int64_t>(load_s32(cur));
        cur += 4;
        d.op = Op::Jcc;
        d.cc = b2 & 15;
        d.dst.kind = Kind::Imm;
        d.dst.width = 64;
        const Word next = rip + static_cast<Word>(cur - start);
        d.dst.imm = next + static_cast<Word>(off);
        d.next = next;
        return true;
    }
    switch (kind) {
    case Esc0FKind::Setcc: {
        const Byte mod = *cur++;
        d.op = Op::Setcc;
        d.cc = b2 & 15;
        cur = fast_rm(d.dst, cur, mod, 8, rex);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case Esc0FKind::HintNop: {
        const Byte mod = *cur++;
        cur = skip_rm(cur, mod);
        d.op = Op::Nop;
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case Esc0FKind::Bswap:
        d.op = Op::Bswap;
        fast_set_reg<false>(d.dst, (b2 & 7) | ((rex & 1) << 3), w, rex);
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    case Esc0FKind::BitImm: {
        const Byte mod = *cur++;
        const Byte grp = (mod >> 3) & 7;
        if (grp < 4) {
            cur = skip_rm(cur, mod);
            d.op = Op::Ud2;
        } else {
            d.op = bitops[grp - 4];
            cur = fast_rm<false>(d.dst, cur, mod, w, rex);
            d.src.kind = Kind::Imm;
            d.src.width = 8;
            d.src.imm = *cur++;
        }
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    case Esc0FKind::DoubleShift: {
        const Byte mod = *cur++;
        d.op = static_cast<Op>(e.op);
        fast_set_reg<false>(d.src, ((mod >> 3) & 7) | ((rex & 4) << 1), w, rex);
        cur = fast_rm<false>(d.dst, cur, mod, w, rex);
        if (b2 & 1) {
            d.aux.kind = Kind::Reg;
            d.aux.width = 8;
            d.aux.reg = Rcx;
        } else {
            d.aux.kind = Kind::Imm;
            d.aux.width = 8;
            d.aux.imm = *cur++;
        }
        d.next = rip + static_cast<Word>(cur - start);
        return true;
    }
    default:
        return fast_decode_sse1(d, rip, start, cur, b2, 0, rex);
    }
}

// Fast path for high-frequency legacy prefixes (66, F2, F3, 65/GS, F0/LOCK,
// 2E alignment NOPs) when no REX preceded the prefix (`rex == 0`, `cur == start + 1`).
[[gnu::noinline]] bool fast_decode_prefixed(Decoded& d, Word rip, const Byte* start, const Byte* cur, Byte b) {
    switch (b) {
    case 0x66: {
        Byte b1 = *cur++;
        if (b1 == 0x90) {
            d.op = Op::Nop;
            d.next = rip + 2;
            return true;
        }
        // Multi-prefix alignment NOPs (e.g. `66 2e 0f 1f ...`, `66 66 2e 0f 1f ...`).
        if (b1 == 0x66 || b1 == 0x2e || b1 == 0x3e || b1 == 0x26 || b1 == 0x36) {
            const Byte* p = cur;
            while (p < start + 7 && (*p == 0x66 || *p == 0x2e || *p == 0x3e || *p == 0x26 || *p == 0x36)) ++p;
            if (p < start + 7 && (*p & 0xf0) == 0x40) ++p;
            if (p <= start + 7 && p[0] == 0x0f && p[1] == 0x1f) {
                // Leave room for ModRM, SIB and a full displacement in the
                // 15 bytes known to be executable on this page.
                const Byte* end = skip_rm(p + 3, p[2]);
                d.op = Op::Nop;
                d.next = rip + static_cast<Word>(end - start);
                return true;
            }
            return false;
        }
        Byte rex2 = 0;
        if ((b1 & 0xf0) == 0x40) {
            rex2 = b1;
            b1 = *cur++;
        }
        if (b1 == 0x0f) {
            const Byte b2 = *cur++;
            if (b2 == 0x1f || b2 == 0x18 || b2 == 0x1e) {
                const Byte mod = *cur++;
                cur = skip_rm(cur, mod);
                d.op = Op::Nop;
                d.next = rip + static_cast<Word>(cur - start);
                return true;
            }
            return fast_decode_sse1(d, rip, start, cur, b2, 0x66, rex2);
        }
        const auto e2 = primary_table[b1];
        const unsigned w2 = (rex2 & 8) ? 64u : 16u;
        if (e2.kind() == PrimaryKind::BinaryRM) {
            const Byte mod = *cur++;
            if ((e2.meta & F_LEA) && mod >= 0xc0) {
                d.op = Op::Ud2;
                d.next = rip + static_cast<Word>(cur - start);
                return true;
            }
            d.op = static_cast<Op>(e2.op);
            const bool to_reg = (e2.meta & F_TO_REG) != 0;
            Operand& reg_op = to_reg ? d.dst : d.src;
            Operand& rm_op = to_reg ? d.src : d.dst;
            const unsigned reg_idx = ((mod >> 3) & 7) | ((rex2 & 4) << 1);
            if (!(e2.meta & F_BYTE)) {
                const unsigned rm_bits = (e2.meta & F_MOVSXD) ? std::min(w2, 32u) : w2;
                fast_set_reg<false>(reg_op, reg_idx, w2, rex2);
                cur = fast_rm<false>(rm_op, cur, mod, rm_bits, rex2);
            } else {
                fast_set_reg<true>(reg_op, reg_idx, 8, rex2);
                cur = fast_rm<true>(rm_op, cur, mod, 8, rex2);
            }
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (b1 == 0x81 || b1 == 0x83) {
            const Byte mod = *cur++;
            d.op = alu[(mod >> 3) & 7];
            cur = fast_rm<false>(d.dst, cur, mod, w2, rex2);
            if (b1 == 0x83) {
                cur = fast_imm_alu(d.src, cur, w2, true);
            } else if (w2 == 16) {
                d.src.kind = Kind::Imm;
                d.src.width = 16;
                d.src.imm = load_u16(cur);
                cur += 2;
            } else {
                cur = fast_imm_alu(d.src, cur, 64, false);
            }
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (b1 == 0xc7) {
            const Byte mod = *cur++;
            if (mod == 0xf8) return false;
            if ((mod >> 3) & 7) {
                cur = skip_rm(cur, mod);
                d.op = Op::Ud2;
            } else {
                d.op = Op::Mov;
                cur = fast_rm<false>(d.dst, cur, mod, w2, rex2);
                if (w2 == 16) {
                    d.src.kind = Kind::Imm;
                    d.src.width = 16;
                    d.src.imm = load_u16(cur);
                    cur += 2;
                } else {
                    cur = fast_imm_alu(d.src, cur, 64, false);
                }
            }
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (b1 >= 0xb8 && b1 <= 0xbf) {
            d.op = Op::Mov;
            fast_set_reg<false>(d.dst, (b1 & 7) | ((rex2 & 1) << 3), w2, rex2);
            d.src.kind = Kind::Imm;
            d.src.width = static_cast<std::uint16_t>(w2);
            if (w2 == 16) {
                d.src.imm = load_u16(cur);
                cur += 2;
            } else {
                d.src.imm = load_u64(cur);
                cur += 8;
            }
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false;
    }
    case 0xf3: {
        Byte b1 = *cur++;
        if (b1 == 0x90) {
            d.rep = 0xf3;
            d.op = Op::Nop;
            d.next = rip + 2;
            return true;
        }
        if (b1 == 0xc3) {
            d.rep = 0xf3;
            d.op = Op::Ret;
            d.next = rip + 2;
            return true;
        }
        Byte rex2 = 0;
        if ((b1 & 0xf0) == 0x40) {
            rex2 = b1;
            b1 = *cur++;
        }
        if (b1 == 0x0f) {
            const Byte b2 = *cur++;
            if (b2 == 0x1e || b2 == 0x1f || b2 == 0x18) {
                const Byte mod = *cur++;
                cur = skip_rm(cur, mod);
                d.rep = 0xf3;
                d.op = Op::Nop;
                d.next = rip + static_cast<Word>(cur - start);
                return true;
            }
            if (b2 == 0xb8 || b2 == 0xbc || b2 == 0xbd) {
                const Byte mod = *cur++;
                const unsigned w2 = 32u + ((rex2 & 8u) << 2);
                d.rep = 0xf3;
                d.op = b2 == 0xb8 ? Op::Popcnt : b2 == 0xbc ? Op::Tzcnt : Op::Lzcnt;
                fast_set_reg<false>(d.dst, ((mod >> 3) & 7) | ((rex2 & 4) << 1), w2, rex2);
                cur = fast_rm<false>(d.src, cur, mod, w2, rex2);
                d.next = rip + static_cast<Word>(cur - start);
                return true;
            }
            return fast_decode_sse1(d, rip, start, cur, b2, 0xf3, rex2);
        }
        if (b1 == 0xa4 || b1 == 0xa5 || b1 == 0xaa || b1 == 0xab) {
            const unsigned bw = (b1 & 1) ? (32u + ((rex2 & 8u) << 2)) : 8u;
            d.rep = 0xf3;
            d.op = (b1 < 0xaa) ? Op::Movs : Op::Stos;
            d.dst.kind = Kind::Mem;
            d.dst.width = static_cast<std::uint16_t>(bw);
            d.dst.mem.base = Rdi;
            d.dst.mem.segment = SegmentRegister::Es;
            d.src.kind = Kind::Mem;
            d.src.width = static_cast<std::uint16_t>(bw);
            d.src.mem.base = Rsi;
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false;
    }
    case 0xf2: {
        Byte b1 = *cur++;
        Byte rex2 = 0;
        if ((b1 & 0xf0) == 0x40) {
            rex2 = b1;
            b1 = *cur++;
        }
        if (b1 == 0x0f) {
            const Byte b2 = *cur++;
            return fast_decode_sse1(d, rip, start, cur, b2, 0xf2, rex2);
        }
        return false;
    }
    case 0x65: {
        Byte b1 = *cur++;
        Byte rex2 = 0;
        if ((b1 & 0xf0) == 0x40) {
            rex2 = b1;
            b1 = *cur++;
        }
        const auto e2 = primary_table[b1];
        if (e2.kind() == PrimaryKind::BinaryRM && !(e2.meta & F_LEA)) {
            const Byte mod = *cur++;
            d.op = static_cast<Op>(e2.op);
            const bool to_reg = (e2.meta & F_TO_REG) != 0;
            Operand& reg_op = to_reg ? d.dst : d.src;
            Operand& rm_op = to_reg ? d.src : d.dst;
            const unsigned reg_idx = ((mod >> 3) & 7) | ((rex2 & 4) << 1);
            if (!(e2.meta & F_BYTE)) {
                const unsigned w2 = 32u + ((rex2 & 8u) << 2);
                const unsigned rm_bits = (e2.meta & F_MOVSXD) ? 32u : w2;
                fast_set_reg<false>(reg_op, reg_idx, w2, rex2);
                cur = fast_rm<false>(rm_op, cur, mod, rm_bits, rex2);
            } else {
                fast_set_reg<true>(reg_op, reg_idx, 8, rex2);
                cur = fast_rm<true>(rm_op, cur, mod, 8, rex2);
            }
            if (rm_op.kind == Kind::Mem) rm_op.mem.segment = SegmentRegister::Gs;
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false;
    }
    case 0xf0: {
        Byte b1 = *cur++;
        Byte rex2 = 0;
        if ((b1 & 0xf0) == 0x40) {
            rex2 = b1;
            b1 = *cur++;
        }
        const unsigned w2 = 32u + ((rex2 & 8u) << 2);
        if (b1 == 0x0f) {
            const Byte b2 = *cur++;
            if (b2 == 0xb0 || b2 == 0xb1 || b2 == 0xc0 || b2 == 0xc1) {
                const Byte mod = *cur++;
                if (mod >= 0xc0) return false;
                const unsigned bw = (b2 & 1) ? w2 : 8u;
                d.lock = true;
                d.op = (b2 < 0xc0) ? Op::Cmpxchg : Op::Xadd;
                fast_set_reg(d.src, ((mod >> 3) & 7) | ((rex2 & 4) << 1), bw, rex2);
                cur = fast_rm(d.dst, cur, mod, bw, rex2);
                d.next = rip + static_cast<Word>(cur - start);
                return true;
            }
            return false;
        }
        if ((b1 < 0x38 && (b1 & 7) <= 1) || b1 == 0x86 || b1 == 0x87) {
            const Byte mod = *cur++;
            if (mod >= 0xc0) return false;
            const unsigned bw = (b1 & 1) ? w2 : 8u;
            d.lock = true;
            d.op = (b1 >= 0x86) ? Op::Xchg : alu[b1 >> 3];
            fast_set_reg(d.src, ((mod >> 3) & 7) | ((rex2 & 4) << 1), bw, rex2);
            cur = fast_rm(d.dst, cur, mod, bw, rex2);
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        if (b1 == 0x80 || b1 == 0x81 || b1 == 0x83) {
            const Byte mod = *cur++;
            const Byte grp = (mod >> 3) & 7;
            if (mod >= 0xc0 || grp == 7) return false;
            d.lock = true;
            d.op = alu[grp];
            if (b1 == 0x80) {
                cur = fast_rm<true>(d.dst, cur, mod, 8, rex2);
                d.src.kind = Kind::Imm;
                d.src.width = 8;
                d.src.imm = *cur++;
            } else {
                cur = fast_rm<false>(d.dst, cur, mod, w2, rex2);
                cur = fast_imm_alu(d.src, cur, w2, b1 == 0x83);
            }
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false;
    }
    case 0x2e:
        if (cur[0] == 0x0f && cur[1] == 0x1f) {
            cur = skip_rm(cur + 3, cur[2]);
            d.op = Op::Nop;
            d.next = rip + static_cast<Word>(cur - start);
            return true;
        }
        return false;
    default:
        return false;
    }
}

class Decoder {
public:
    Decoder(const Memory& memory, Word rip, Decoded& result, const Byte* direct, unsigned page_left)
        : memory_(memory), d_(result) {
        d_.rip = rip;
        fetched_ = std::min<unsigned>(sizeof(spill_), page_left);
        if (direct) {
            ptr_ = direct;
        } else {
            // Fetch checks Execute (a read window only checks Read). Stay on
            // this page until the instruction actually needs the next one.
            memory_.fetch(rip, spill_, fetched_);
            ptr_ = spill_;
        }
    }

    void run() {
        for (;;) {
            const Byte b = byte();
            if ((b & 0xf0) == 0x40) { rex_ = b; continue; }
            switch (b) {
            case 0x66: short_ = true; break;
            case 0x67: d_.addr32 = true; break;
            case 0x64: segment_ = SegmentRegister::Fs; break;
            case 0x65: segment_ = SegmentRegister::Gs; break;
            case 0x2e: case 0x36: case 0x3e: case 0x26: segment_ = SegmentRegister::Ds; break;
            case 0xf0: d_.lock = true; break;
            case 0xf2: case 0xf3: d_.rep = b; break;
            default:
                primary(b);
                if (d_.lock && (d_.dst.kind != Kind::Mem || !lockable(d_.op))) [[unlikely]] {
                    d_.lock = false;
                    set(Op::Ud2); // architecturally invalid LOCK raises #UD before operand access
                }
                d_.next = d_.rip + offset_;
                return;
            }
            // Only a REX immediately preceding the opcode takes effect.
            rex_ = 0;
        }
    }

private:
    struct ModRM { Byte group; Operand reg, rm; };
    const Memory& memory_;
    Decoded& d_;
    const Byte* ptr_{};
    bool short_{};
    SegmentRegister segment_{SegmentRegister::Ds};
    Byte rex_{};
    unsigned offset_{}, fetched_;
    Byte spill_[15];

    [[noreturn]] void fail(const char* reason = "unsupported opcode") const {
        std::ostringstream s;
        s << "x64 " << reason << " at 0x" << std::hex << d_.rip << " [";
        for (unsigned i = 0; i < offset_; ++i) {
            if (i) s << ' ';
            if (ptr_[i] < 16) s << '0';
            s << unsigned(ptr_[i]);
        }
        throw std::runtime_error(s.str() + "]");
    }

    [[gnu::cold]] void refill(unsigned required) {
        // A split operand can also be overlong. Fetch its in-limit bytes
        // first so a fault on the next page still precedes #GP.
        if (fetched_ < sizeof(spill_)) {
            if (ptr_ != spill_) {
                std::memcpy(spill_, ptr_, fetched_);
                ptr_ = spill_;
            }
            memory_.fetch(d_.rip + fetched_, spill_ + fetched_, sizeof(spill_) - fetched_);
            fetched_ = sizeof(spill_);
        }
        if (required > sizeof(spill_))
            throw CpuFault(0xc0000005,d_.rip,"x64 #GP instruction exceeds 15 bytes");
    }

    Byte byte() {
        if (offset_ == fetched_) [[unlikely]] refill(offset_ + 1);
        return ptr_[offset_++];
    }

    std::int64_t raw_disp(bool is8) {
        const auto n = offset_;
        const auto len = is8 ? 1u : 4u;
        const auto end = n + len;
        if (end > fetched_) [[unlikely]] refill(end);
        offset_ = end;
        return is8 ? static_cast<std::int64_t>(static_cast<std::int8_t>(ptr_[n]))
                   : static_cast<std::int64_t>(load_s32(ptr_ + n));
    }

    Word raw(unsigned bits, bool extend = false) {
        static_assert(std::endian::native == std::endian::little);
        Word result = 0;
        const auto n = offset_;
        const auto end = n + (bits >> 3);
        if (end > fetched_) [[unlikely]] refill(end);
        switch (bits) {
        case 8: result = ptr_[n]; break;
        case 16: std::memcpy(&result, ptr_ + n, 2); break;
        case 32: std::memcpy(&result, ptr_ + n, 4); break;
        case 64: std::memcpy(&result, ptr_ + n, 8); break;
        }
        offset_ = end;
        if (!extend) return result;
        const Word sign = Word{1} << (bits - 1);
        return (result ^ sign) - sign;
    }

    Operand imm(unsigned width, unsigned encoded = 0) {
        // Most 64-bit ALU opcodes have a sign-extended 32-bit immediate.
        const auto bits = encoded ? encoded : std::min(width, 32u);
        return literal(raw(bits, bits < width), width);
    }

    unsigned size() const { return (rex_ & 8) ? 64 : short_ ? 16 : 32; }
    unsigned even_byte(Byte b) const { return (b & 1) ? size() : 8; }
    unsigned stack_width() const { return short_ && !(rex_ & 8) ? 16 : 64; }

    void init_reg(Operand& o, unsigned index, unsigned bits) const {
        o.kind = Kind::Reg;
        o.width = static_cast<std::uint16_t>(bits);
        o.high = !rex_ && bits == 8 && index >= 4 && index < 8;
        o.reg = static_cast<Byte>(index - (o.high ? 4 : 0));
    }

    Operand reg(unsigned index, unsigned bits) const {
        Operand o;
        init_reg(o, index, bits);
        return o;
    }

    Operand opcode_reg(Byte b, unsigned bits) const { return reg((b & 7) | ((rex_ & 1) << 3), bits); }

    void init_mem(Operand& o, unsigned width) const {
        o.kind = Kind::Mem;
        o.width = static_cast<std::uint16_t>(width);
        o.mem.segment = segment_;
        o.mem.addr32 = d_.addr32;
    }

    Operand mem(unsigned width) const {
        Operand o;
        init_mem(o, width);
        return o;
    }

    // Decode addresses symbolically. RIP-relative displacements use d.next
    // after any trailing immediate, and POP [rsp+...] uses the updated RSP.
    void rm_operand(Operand& out, Byte b, unsigned bits, bool vsib = false) {
        const Byte mode = b >> 6, rm = b & 7;
        if (mode == 3) return init_reg(out, rm | ((rex_ & 1) << 3), bits);
        init_mem(out, bits);
        auto& a = out.mem;
        if (rm != 4) {
            if (mode == 0 && rm == 5) {
                a.rip_relative = true;
                a.disp = raw_disp(false);
                return;
            }
            a.base = static_cast<Byte>(rm | ((rex_ & 1) << 3));
            if (mode) a.disp = raw_disp(mode == 1);
            return;
        }
        const Byte sib = byte();
        a.scale = static_cast<Byte>(1u << (sib >> 6));
        const Byte index = static_cast<Byte>(((sib >> 3) & 7) | ((rex_ & 2) << 2));
        if (vsib || index != Rsp) a.index = index;
        if (mode || (sib & 7) != 5) a.base = static_cast<Byte>((sib & 7) | ((rex_ & 1) << 3));
        if (mode || a.base == no_reg) a.disp = raw_disp(mode == 1);
    }

    ModRM modrm(unsigned bits, unsigned reg_bits = 0, bool vsib = false) {
        const Byte b = byte(), group = (b >> 3) & 7;
        ModRM m{group, reg(group | ((rex_ & 4) << 1), reg_bits ? reg_bits : bits), {}};
        rm_operand(m.rm, b, bits, vsib);
        return m;
    }

    void set(Op op, Operand dst = {}, Operand src = {}, Operand aux = {}) {
        d_.op = op;
        d_.dst = dst;
        d_.src = src;
        d_.aux = aux;
    }

    void binary(Op op, unsigned bits, bool to_reg = false) {
        const Byte b = byte();
        d_.op = op;
        init_reg(to_reg ? d_.dst : d_.src, ((b >> 3) & 7) | ((rex_ & 4) << 1), bits);
        rm_operand(to_reg ? d_.src : d_.dst, b, bits);
    }

    void relative(Op op, unsigned bits, Byte cc = 0) {
        const auto offset = raw(bits, true);
        d_.op = op;
        init_imm(d_.dst, d_.rip + offset_ + offset, 64);
        d_.cc = cc;
    }

    void primary(Byte b) {
        if ((b & 0xfc) == 0x88) return binary(Op::Mov, even_byte(b), b & 2);
        if (b == 0x0f) return extended(byte());
        if (b == 0xc4 || b == 0xc5) return vex(b);
        if (b < 0x40 && (b & 7) <= 5) {
            const auto op = alu[b >> 3];
            const auto bw = even_byte(b);
            if (b & 4) set(op, reg(Rax, bw), imm(bw));
            else binary(op, bw, b & 2);
            return;
        }
        if (b >= 0x70 && b <= 0x7f) return relative(Op::Jcc, 8, b & 15);
        if (b >= 0x50 && b <= 0x5f) {
            d_.op = b & 8 ? Op::Pop : Op::Push;
            init_reg(d_.dst, (b & 7) | ((rex_ & 1) << 3), stack_width());
            return;
        }
        other_primary(b);
    }

    void other_primary(Byte b) {
        const auto w = size(), bw = even_byte(b);
        if (b >= 0x90 && b <= 0x97) {
            const auto other = opcode_reg(b, w);
            if (other.reg == Rax) return set(Op::Nop);
            return set(Op::Xchg, reg(Rax, w), other);
        }
        if (b >= 0xb0 && b <= 0xbf) {
            const auto bits = b & 8 ? w : 8;
            return set(Op::Mov, opcode_reg(b, bits), imm(bits, bits));
        }
        if (b >= 0xd8 && b <= 0xdf) return floating_stack(b);
        switch (b) {
        case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f:
        case 0x27: case 0x2f: case 0x37: case 0x3f: case 0x60: case 0x61:
        case 0x9a: case 0xce: case 0xd4: case 0xd5: case 0xea: return set(Op::Ud2);
        case 0x63: {
            const auto m = modrm(std::min(w, 32u), w);
            return set(Op::Movsx, m.reg, m.rm);
        }
        case 0x68: case 0x6a: return set(Op::Push, imm(stack_width(), b == 0x6a ? 8 : 0));
        case 0x69: case 0x6b: {
            const auto m = modrm(w);
            return set(Op::Imul, m.reg, m.rm, imm(w, b == 0x6b ? 8 : 0));
        }
        case 0x80: case 0x81: case 0x83: {
            const Byte mod = byte();
            d_.op = alu[(mod >> 3) & 7];
            rm_operand(d_.dst, mod, bw);
            d_.src = imm(bw, b == 0x83 ? 8 : 0);
            return;
        }
        case 0x84: case 0x85: return binary(Op::Test, bw);
        case 0x86: case 0x87: return binary(Op::Xchg, bw);
        case 0x8c: case 0x8e: {
            auto m = modrm(16);
            if (m.group >= 6 || (b == 0x8e && m.group == 1)) return set(Op::Ud2);
            if (b == 0x8e) fail("unsupported segment register write");
            if (m.rm.kind == Kind::Reg) m.rm.width = static_cast<std::uint16_t>(w);
            const auto selector = guest_selector(static_cast<SegmentRegister>(m.group));
            return set(Op::Mov,m.rm,literal(selector,m.rm.width));
        }
        case 0x8d: {
            binary(Op::Lea, w, true);
            if (d_.src.kind != Kind::Mem) set(Op::Ud2);
            return;
        }
        case 0x8f: {
            const auto m = modrm(stack_width());
            if (m.group) fail();
            return set(Op::Pop, m.rm);
        }
        case 0x98: return set(Op::Cbw, reg(Rax, w), reg(Rax, w / 2));
        case 0x99: return set(Op::Cwd, reg(Rdx, w), reg(Rax, w));
        case 0x9b: return x87_op(x87::Action::Wait);
        case 0x9c: return set(Op::Pushf, literal(0, stack_width()));
        case 0x9d: return set(Op::Popf, literal(0, stack_width()));
        case 0x9e: return set(Op::Sahf);
        case 0x9f: return set(Op::Lahf);
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: {
            auto o = mem(bw);
            o.mem.disp = std::bit_cast<std::int64_t>(raw(d_.addr32 ? 32 : 64));
            if (b & 2) return set(Op::Mov, o, reg(Rax, bw));
            return set(Op::Mov, reg(Rax, bw), o);
        }
        case 0xa8: case 0xa9: return set(Op::Test, reg(Rax, bw), imm(bw));
        case 0xa4: case 0xa5: case 0xa6: case 0xa7: case 0xaa: case 0xab:
        case 0xac: case 0xad: case 0xae: case 0xaf: {
            constexpr std::array ops{Op::Movs, Op::Cmps, Op::Test, Op::Stos, Op::Lods, Op::Scas};
            auto src = mem(bw), dst = mem(bw);
            src.mem.base = Rsi;
            dst.mem.base = Rdi;
            dst.mem.segment = SegmentRegister::Es;
            return set(ops[(b - 0xa4) >> 1], dst, src);
        }
        case 0xc0: case 0xc1: case 0xd0: case 0xd1: case 0xd2: case 0xd3: {
            const auto m = modrm(bw);
            return set(shifts[m.group], m.rm, b < 0xd0 ? imm(8) : b & 2 ? reg(Rcx, 8) : literal(1, 8));
        }
        case 0xc2: return set(Op::Ret, {}, imm(16));
        case 0xc3: return set(Op::Ret);
        case 0xc6: case 0xc7: {
            const Byte mod = byte();
            const Byte group = (mod >> 3) & 7;
            Operand rm;
            rm_operand(rm, mod, bw);
            if (mod == 0xf8) fail("unsupported RTM instruction");
            if (group) return set(Op::Ud2);
            return set(Op::Mov, rm, imm(bw));
        }
        case 0xc8: {
            const auto allocation = imm(16);
            return set(Op::Enter,reg(Rbp,stack_width()),allocation,literal(byte() & 31,8));
        }
        case 0xc9: return set(Op::Leave, reg(Rbp, stack_width()));
        case 0xd7: {
            auto table = mem(8);
            table.mem.base = Rbx;
            table.mem.index = Rax;
            return set(Op::Xlat,reg(Rax,8),table);
        }
        case 0xcc: return set(Op::Int3);
        case 0xcd:
            if (byte() == 0x29) return set(Op::FastFail);
            fail("unsupported software interrupt");
        case 0xe4: case 0xe5: case 0xe6: case 0xe7: byte(); return set(Op::Privileged);
        case 0xec: case 0xed: case 0xee: case 0xef:
        case 0x6c: case 0x6d: case 0x6e: case 0x6f:
        case 0xf4: case 0xfa: case 0xfb: return set(Op::Privileged);
        case 0xe0: case 0xe1: case 0xe2: return relative(Op::Loop, 8, b & 3);
        case 0xe3: return relative(Op::Jcxz, 8);
        case 0xe8: return relative(Op::Call, 32);
        case 0xe9: return relative(Op::Jmp, 32);
        case 0xeb: return relative(Op::Jmp, 8);
        case 0xf5: return set(Op::Cmc);
        case 0xf6: case 0xf7: {
            const auto m = modrm(bw);
            switch (m.group) {
            case 0: case 1: return set(Op::Test, m.rm, imm(bw));
            case 2: return set(Op::Not, m.rm);
            case 3: return set(Op::Neg, m.rm);
            case 4: return set(Op::Mul, {}, m.rm);
            case 5: return set(Op::Imul, {}, m.rm);
            case 6: return set(Op::Div, {}, m.rm);
            case 7: return set(Op::Idiv, {}, m.rm);
            }
            fail();
        }
        case 0xf8: return set(Op::Clc);
        case 0xf9: return set(Op::Stc);
        case 0xfc: return set(Op::Cld);
        case 0xfd: return set(Op::Std);
        case 0xfe: case 0xff: {
            auto m = modrm(bw);
            if (m.group < 2) return set(m.group ? Op::Dec : Op::Inc, m.rm);
            if (b == 0xfe || m.group == 7) return set(Op::Ud2);
            m.rm.width = static_cast<std::uint16_t>(m.group == 6 ? stack_width() : 64);
            if (m.group == 2) return set(Op::Call, m.rm);
            if (m.group == 4) return set(Op::Jmp, m.rm);
            if (m.group == 6) return set(Op::Push, m.rm);
            if (m.rm.kind == Kind::Reg) return set(Op::Ud2);
            fail("unsupported far branch");
        }
        default: fail();
        }
    }

    void vex(Byte escape) {
        if (d_.lock || d_.rep || short_ || rex_) return set(Op::Ud2);
        const auto first = byte();
        const bool three = escape == 0xc4;
        const auto last = three ? byte() : first;
        d_.vex = true;
        d_.vvvv = (~last >> 3) & 15;
        d_.vector_bits = last & 4 ? 256 : 128;
        d_.simd_map = three ? first & 31 : 1;
        if (d_.simd_map < 1 || d_.simd_map > 3) fail("unsupported VEX map");
        rex_ = 0x40 | ((~first >> 5) & (three ? 7 : 4)) | (three && (last & 128) ? 8 : 0);
        short_ = (last & 3) == 1;
        if (last & 2) d_.rep = (last & 1) ? 0xf2 : 0xf3;
        simd(byte());
        if (d_.op == Op::Simd && invalid_vex()) set(Op::Ud2);
    }

    bool invalid_vex() const {
        const auto rule = vex_rules[d_.simd_map - 1][d_.variant & 255];
        if (rule == VexRule::Ok) return false;
        const bool extra = d_.vvvv != 0;
        const bool wide = d_.vector_bits == 256;
        const bool scalar = d_.rep != 0;
        switch (rule) {
        case VexRule::M1_Mov1011:
            return extra && (!scalar || d_.dst.kind == Kind::Mem || d_.src.kind == Kind::Mem);
        case VexRule::M1_Mov1216: return scalar ? extra : wide;
        case VexRule::M1_NoWideNoExtra: return wide || extra;
        case VexRule::M1_NoWide: return wide;
        case VexRule::M1_ScalarExtra: return extra && !scalar;
        case VexRule::M1_NoExtra: return extra;
        case VexRule::M2_Perm: return d_.rex_w || !wide;
        case VexRule::M2_NoW: return d_.rex_w;
        case VexRule::M2_NoExtra: return extra;
        case VexRule::M3_NoExtra: return extra;
        case VexRule::M3_NoExtraNoWide: return extra || wide;
        case VexRule::M3_NoWide: return wide;
        case VexRule::Ok: return false;
        }
        return false;
    }

    void x87_op(x87::Action op, Operand operand = {}, unsigned bits = 0, bool store = false) {
        d_.variant = static_cast<std::uint16_t>(op);
        operand.width = static_cast<std::uint16_t>(bits);
        set(Op::X87,store ? operand : Operand{},store ? Operand{} : operand);
    }

    void floating_stack(Byte opcode) {
        using enum x87::Action;
        const Byte second = byte();
        const Byte group = (second >> 3) & 7;
        Operand rm;
        rm_operand(rm, second, 16);
        constexpr std::array math{Add,Multiply,Compare,ComparePop,Subtract,ReverseSubtract,Divide,ReverseDivide};
        if (!(opcode & 1) && rm.kind == Kind::Mem) {
            const unsigned width = opcode == 0xdc ? 64 : opcode == 0xde ? 16 : 32;
            x87_op(math[group],rm,width);
        } else if (rm.kind == Kind::Mem) {
            const auto key = ((opcode & 7) << 4) | group;
            switch (key) {
            case 0x14: case 0x16: case 0x54: case 0x56: {
                const bool full = opcode == 0xdd, store = group == 6;
                const auto op = full ? (store ? SaveLegacy : RestoreLegacy) :
                                       (store ? StoreEnvironment : LoadEnvironment);
                x87_op(op,rm,8*((short_ ? 14 : 28) + (full ? 80 : 0)),store);
                break;
            }
            case 0x15: x87_op(LoadControl,rm,16); break;
            case 0x17: x87_op(StoreControl,rm,16,true); break;
            case 0x57: x87_op(StoreStatus,rm,16,true); break;
            case 0x10: case 0x50: x87_op(LoadReal,rm,opcode == 0xd9 ? 32 : 64); break;
            case 0x12: case 0x13: case 0x52: case 0x53:
                x87_op(group == 2 ? StoreReal : PopReal,rm,opcode == 0xd9 ? 32 : 64,true);
                break;
            case 0x35: x87_op(LoadReal,rm,80); break;
            case 0x37: x87_op(PopReal,rm,80,true); break;
            case 0x70: case 0x30: x87_op(LoadInteger,rm,opcode == 0xdf ? 16 : 32); break;
            case 0x74: x87_op(LoadDecimal,rm,80); break;
            case 0x75: x87_op(LoadInteger,rm,64); break;
            case 0x76: x87_op(PopDecimal,rm,80,true); break;
            case 0x72: case 0x73: case 0x32: case 0x33:
                x87_op(group == 2 ? StoreInteger : PopInteger,rm,opcode == 0xdf ? 16 : 32,true);
                break;
            case 0x77: x87_op(PopInteger,rm,64,true); break;
            case 0x31: case 0x51: case 0x71:
                x87_op(TruncateInteger,rm,opcode == 0xdb ? 32 : opcode == 0xdd ? 64 : 16,true);
                break;
            default: fail("unsupported x87 memory operation");
            }
        } else if (opcode == 0xd8 || opcode == 0xdc) x87_op(math[group]);
        else if (opcode == 0xde && second == 0xd9) x87_op(ComparePopTwice);
        else if (opcode == 0xde && group != 3) x87_op(group == 2 ? ComparePop : math[group]);
        else if (opcode == 0xda && second == 0xe9) x87_op(CompareQuietPopTwice);
        else if ((opcode == 0xda || opcode == 0xdb) && group < 4) x87_op(ConditionalMove);
        else if (opcode == 0xdb && group == 5) x87_op(CompareQuietFlags);
        else if (opcode == 0xdb && group == 6) x87_op(CompareFlags);
        else if (opcode == 0xdf && group == 0) x87_op(FreePop);
        else if ((opcode == 0xdd || opcode == 0xdf) && group == 1) x87_op(Exchange);
        else if (opcode == 0xdf && (group == 2 || group == 3)) x87_op(PopReg);
        else if (opcode == 0xdf && group == 5) x87_op(CompareQuietFlagsPop);
        else if (opcode == 0xdf && group == 6) x87_op(CompareFlagsPop);
        else if (opcode == 0xdf && second == 0xe0) x87_op(StatusAx);
        else if (opcode == 0xdb && (second == 0xe0 || second == 0xe1 || second == 0xe4))
            return set(Op::Nop);
        else if (opcode == 0xdb && second == 0xe2) x87_op(Clear);
        else if (opcode == 0xdb && second == 0xe3) x87_op(Init);
        else if (opcode == 0xdd && group == 0) x87_op(Free);
        else if (opcode == 0xdd && group == 2) x87_op(StoreReg);
        else if (opcode == 0xdd && group == 3) x87_op(PopReg);
        else if (opcode == 0xdd && group == 4) x87_op(CompareQuiet);
        else if (opcode == 0xdd && group == 5) x87_op(CompareQuietPop);
        else if (opcode == 0xd9) {
            if (second < 0xc8) x87_op(LoadReg);
            else if (second < 0xd0) x87_op(Exchange);
            else if (second == 0xd0) x87_op(Noop);
            else if (group == 3) x87_op(PopReg);
            else if (second == 0xe0) x87_op(ChangeSign);
            else if (second == 0xe1) x87_op(Abs);
            else if (second == 0xe4) x87_op(TestZero);
            else if (second == 0xe5) x87_op(Examine);
            else if (second >= 0xe8 && second <= 0xee) x87_op(LoadConstant);
            else if (second == 0xf0) x87_op(ExpMinusOne);
            else if (second == 0xf1) x87_op(Log);
            else if (second == 0xf2) x87_op(Tangent);
            else if (second == 0xf3) x87_op(Arctangent);
            else if (second == 0xf4) x87_op(Extract);
            else if (second == 0xf5) x87_op(IeeeRemainder);
            else if (second == 0xf6) x87_op(DecTop);
            else if (second == 0xf7) x87_op(IncTop);
            else if (second == 0xf8) x87_op(Remainder);
            else if (second == 0xf9) x87_op(LogOnePlus);
            else if (second == 0xfa) x87_op(SquareRoot);
            else if (second == 0xfb) x87_op(SineCosine);
            else if (second == 0xfc) x87_op(Round);
            else if (second == 0xfd) x87_op(Scale);
            else if (second == 0xfe) x87_op(Sine);
            else if (second == 0xff) x87_op(Cosine);
            else fail("unsupported x87 register operation");
        } else fail("unsupported x87 register operation");
        const auto width = d_.src.width ? d_.src.width : d_.dst.width;
        d_.aux.imm = (width << 12) | ((opcode & 7) << 8) | second;
    }

    void group15() {
        const auto m = modrm(32);
        if (m.rm.kind == Kind::Reg) {
            if (!d_.vex && !d_.rep && !short_ && m.group >= 5)
                return set(Op::Fence);
            return set(Op::Ud2);
        }
        if (d_.rep) return set(Op::Ud2);
        if (!d_.vex && (m.group == 7 || (short_ && m.group == 6))) {
            auto address = m.rm;
            address.width = 8;
            return set(Op::Clflush,{},address);
        }
        if (short_) return set(Op::Ud2);
        if (m.group == 2 || m.group == 3) {
            d_.variant = 0xae;
            d_.cc = m.group;
            if (m.group == 2) return set(Op::Simd,{},m.rm);
            return set(Op::Simd,m.rm);
        }
        if (d_.vex) return set(Op::Ud2);
        if (m.group <= 1) {
            x87_op(m.group ? x87::Action::Restore : x87::Action::Save,m.rm,4096,!m.group);
        } else {
            const bool save = m.group == 4 || m.group == 6;
            x87_op(save ? x87::Action::SaveExtended : x87::Action::RestoreExtended,
                   m.rm,8*x87::xstate_size,save);
            if (m.group == 6) d_.aux.imm |= x87::optimize_init;
        }
        if (rex_ & 8) d_.aux.imm |= x87::wide_pointer;
    }

    bool scalar_vex(Byte b, Byte prefix, unsigned bits) {
        Op op;
        if (d_.simd_map == 3 && b == 0xf0 && prefix == 0xf2) op = Op::Rorx;
        else if (d_.simd_map != 2) return false;
        else if (b == 0xf2 && !prefix) op = Op::Andn;
        else if (b == 0xf3 && !prefix) {
            const auto m = modrm(bits);
            constexpr std::array bls{Op::Ud2,Op::Blsr,Op::Blsmsk,Op::Blsi};
            if (d_.vector_bits != 128 || !m.group || m.group >= bls.size()) set(Op::Ud2);
            else set(bls[m.group],reg(d_.vvvv,bits),m.rm);
            return true;
        } else if (b == 0xf5 && prefix != 0x66) {
            op = !prefix ? Op::Bzhi : prefix == 0xf2 ? Op::Pdep : Op::Pext;
        } else if (b == 0xf6 && prefix == 0xf2) op = Op::Mulx;
        else if (b == 0xf7) {
            op = !prefix ? Op::Bextr : prefix == 0x66 ? Op::Shlx :
                 prefix == 0xf3 ? Op::Sarx : Op::Shrx;
        } else return false;
        const auto m = modrm(bits);
        const auto extra = op == Op::Rorx ? imm(8) : reg(d_.vvvv,bits);
        if (d_.vector_bits != 128 || (op == Op::Rorx && d_.vvvv)) set(Op::Ud2);
        else set(op,m.reg,m.rm,extra);
        return true;
    }

    bool mmx(Byte b, Byte prefix) {
        if (d_.simd_map == 1 && (!prefix || prefix == 0x66) && (b == 0x2a || b == 0x2c || b == 0x2d)) {
            const bool to_xmm = b == 0x2a;
            const auto fp = prefix ? 128 : 64;
            auto m = modrm(to_xmm ? 64 : fp,to_xmm ? fp : 64);
            d_.vector_bits = 64;
            m.reg.kind = to_xmm ? Kind::Xmm : Kind::Mmx;
            if (!to_xmm) m.reg.reg &= 7;
            if (m.rm.kind == Kind::Reg) {
                m.rm.kind = to_xmm ? Kind::Mmx : Kind::Xmm;
                if (to_xmm) m.rm.reg &= 7;
            }
            set(Op::Simd,m.reg,m.rm);
            return true;
        }
        const bool bridge = b == 0xd6 && (prefix == 0xf2 || prefix == 0xf3);
        const bool align = d_.simd_map == 3 && b == 0x0f;
        const bool supplemental = d_.simd_map == 2 && (b <= 0x0b || (b >= 0x1c && b <= 0x1e));
        if (d_.simd_map != 1 && !align && !supplemental) return false;
        if (prefix && !bridge) return false;
        if (b == 0x77) {
            d_.vector_bits = 64;
            set(Op::Simd);
            return true;
        }
        const bool group = b >= 0x71 && b <= 0x73;
        const bool store = b == 0x7e || b == 0x7f || b == 0xe7;
        const bool gpr = b == 0x6e || b == 0x7e;
        const bool result_gpr = b == 0xc5 || b == 0xd7;
        const bool register_only = result_gpr || group || bridge || b == 0xf7;
        const bool immediate = group || align || b == 0x70 || b == 0xc4 || b == 0xc5;
        const bool packed = mmx_packed_table[b];
        if (!packed && !bridge && !gpr && !store && !immediate && !supplemental) return false;
        d_.vector_bits = 64;
        auto m = modrm((gpr && !d_.rex_w) || b == 0xc4 ? 32 : 64,result_gpr ? 32 : 64);
        const auto control = immediate ? imm(8) : Operand{};
        if (m.rm.kind == Kind::Mem ? register_only : b == 0xe7) {
            set(Op::Ud2);
            return true;
        }
        auto select = [](Operand& o, bool xmm) {
            o.kind = xmm ? Kind::Xmm : Kind::Mmx;
            if (!xmm) o.reg &= 7;
        };
        if (!result_gpr) select(m.reg,prefix == 0xf3);
        if (m.rm.kind == Kind::Reg) {
            if (!gpr && b != 0xc4) select(m.rm,prefix == 0xf2);
        } else if (b >= 0x60 && b <= 0x62) m.rm.width = 32;
        else if (b == 0xc4) m.rm.width = 16;
        if (b == 0xf7) {
            auto target = mem(64);
            target.mem.base = Rdi;
            set(Op::Simd,target,m.reg,m.rm);
        } else if (group) {
            d_.cc = m.group;
            if (m.group == 2 || m.group == 6 || (m.group == 4 && b != 0x73))
                set(Op::Simd,m.rm,m.rm,control);
            else set(Op::Ud2);
        } else set(Op::Simd,store ? m.rm : m.reg,store ? m.reg : m.rm,control);
        return true;
    }

    void simd(Byte b) {
        const auto map = d_.simd_map;
        const Byte prefix = d_.rep ? d_.rep : short_ ? 0x66 : 0;
        const bool single = prefix == 0xf3, twice = prefix == 0xf2, packed = prefix == 0x66;
        const auto scalar = single || twice;
        const unsigned fpbits = twice || packed ? 64 : 32;
        d_.variant = static_cast<std::uint16_t>((unsigned(prefix) << 8) | b);
        d_.rex_w = (rex_ & 8) != 0;
        const unsigned vl = d_.vector_bits, integer = d_.rex_w ? 64 : 32;
        if (d_.vex && b >= 0xf0 && scalar_vex(b,prefix,integer)) return;
        if (!d_.vex && (!prefix || (map == 1 && (b == 0x2a || b == 0x2c || b == 0x2d || b == 0xd6))) &&
            mmx(b,prefix)) return;
        if (map == 1 && b == 0x77 && d_.vex) return set(prefix ? Op::Ud2 : Op::Simd);
        if (d_.vex && map == 2 && packed && b >= 0x90 && b <= 0x93) {
            auto m = modrm(integer,vl,true);
            const auto index = m.rm.mem.index;
            if (index == no_reg || index == m.reg.reg || index == d_.vvvv || m.reg.reg == d_.vvvv)
                return set(Op::Ud2);
            m.rm.mem.index = no_reg;
            m.reg.kind = Kind::Xmm;
            Operand indices;
            indices.kind = Kind::Xmm;
            indices.reg = index;
            indices.width = b & 1 ? 64 : 32;
            return set(Op::Simd,m.reg,m.rm,indices);
        }
        bool invalid = false;
        bool to_rm = false, immediate = false, group = false;
        bool reg_gpr = false, rm_gpr = false, memory_only = false, register_only = false;
        unsigned reg_bits = vl, rm_bits = vl, memory_bits = 0;
        if (map == 1) {
            switch (b) {
            case 0x10: case 0x11:
                if (scalar) reg_bits = rm_bits = fpbits;
                to_rm = b == 0x11;
                break;
            case 0x12: case 0x13: case 0x16: case 0x17:
                if (scalar && ((b & 1) || (twice && b != 0x12))) fail();
                if (!scalar || (twice && vl == 128)) memory_bits = 64;
                to_rm = b & 1;
                memory_only = to_rm || packed;
                break;
            case 0x14: case 0x15: case 0x28: case 0x29: case 0x2b:
            case 0x54: case 0x55: case 0x56: case 0x57: case 0xc6:
                if (scalar) fail();
                to_rm = b == 0x29 || b == 0x2b;
                memory_only = b == 0x2b;
                immediate = b == 0xc6;
                break;
            case 0x2a:
                if (!scalar) fail();
                rm_gpr = true;
                rm_bits = integer;
                break;
            case 0x2c: case 0x2d:
                if (!scalar) fail();
                reg_gpr = true;
                reg_bits = integer;
                rm_bits = fpbits;
                break;
            case 0x2e: case 0x2f:
                if (scalar) fail();
                reg_bits = rm_bits = fpbits;
                break;
            case 0x50: case 0xd7:
                if (scalar || (b == 0xd7 && !packed)) fail();
                reg_gpr = register_only = true;
                reg_bits = 32;
                break;
            case 0x52: case 0x53:
                if (prefix && !single) fail();
                if (single) {
                    reg_bits = rm_bits = 32;
                    d_.vector_bits = 128;
                }
                break;
            case 0x51: case 0x58: case 0x59: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0xc2:
                if (scalar) reg_bits = rm_bits = fpbits;
                immediate = b == 0xc2;
                break;
            case 0x5a:
                if (scalar) {
                    reg_bits = 96 - fpbits;
                    rm_bits = fpbits;
                } else if (packed) reg_bits = vl / 2;
                else rm_bits = vl / 2;
                break;
            case 0x5b: if (twice) fail(); break;
            case 0x7c: case 0x7d: case 0xd0:
                if (!packed && !twice) fail();
                break;
            case 0xae:
                if (!d_.vex || prefix || d_.vvvv || vl != 128) return set(Op::Ud2);
                return group15();
            case 0x6e: case 0x7e:
                if (b == 0x7e && single) { rm_bits = 64; break; }
                if (!packed) fail();
                rm_bits = integer;
                rm_gpr = true;
                to_rm = b == 0x7e;
                break;
            case 0x6f: case 0x7f:
                if (!packed && !single) fail();
                to_rm = b == 0x7f;
                break;
            case 0x70:
                if (!prefix) fail();
                immediate = true;
                break;
            case 0x71: case 0x72: case 0x73:
                if (!packed) fail();
                immediate = group = register_only = true;
                break;
            case 0xc4:
                if (!packed) fail();
                rm_gpr = immediate = true;
                rm_bits = 32;
                memory_bits = 16;
                break;
            case 0xc5:
                if (!packed) fail();
                reg_gpr = register_only = immediate = true;
                reg_bits = 32;
                break;
            case 0xd1: case 0xd2: case 0xd3: case 0xe1: case 0xe2:
            case 0xf1: case 0xf2: case 0xf3:
                if (!packed) fail();
                rm_bits = 128;
                break;
            case 0xd6:
                if (!packed) fail();
                rm_bits = 64;
                to_rm = true;
                break;
            case 0xe6:
                if (!prefix) fail();
                if (single) rm_bits = vl / 2;
                else reg_bits = vl / 2;
                break;
            case 0xe7:
                if (!packed) fail();
                memory_only = to_rm = true;
                break;
            case 0xf0:
                if (!twice) fail();
                memory_only = true;
                break;
            case 0xf7: {
                if (!packed) fail();
                auto m = modrm(128);
                if (m.rm.kind != Kind::Reg || vl != 128 || (d_.vex && d_.vvvv)) return set(Op::Ud2);
                m.reg.kind = m.rm.kind = Kind::Xmm;
                auto target = mem(128);
                target.mem.base = Rdi;
                return set(Op::Simd,target,m.reg,m.rm);
            }
            default:
                if (!packed || !map1_packed_int[b]) fail();
            }
        } else if (map == 2 && packed) {
            switch (map2_table[b]) {
            case Map2Kind::FullVec:
                break;
            case Map2Kind::LegacyFull:
                if (d_.vex) fail();
                break;
            case Map2Kind::VexFull:
            case Map2Kind::VexMaskTest:
                if (!d_.vex) fail();
                break;
            case Map2Kind::Movntdqa:
                memory_only = true;
                break;
            case Map2Kind::Phminposuw:
                break;
            case Map2Kind::Vcvtph2ps:
                if (!d_.vex) fail();
                rm_bits = vl / 2;
                invalid = d_.rex_w || d_.vvvv;
                break;
            case Map2Kind::Vmaskmov:
                if (!d_.vex) fail();
                invalid = b < 0x80 && d_.rex_w;
                memory_only = true;
                to_rm = (b & 2) != 0;
                break;
            case Map2Kind::Fma3:
                if (!d_.vex) fail();
                if ((b & 15) >= 8 && (b & 1)) {
                    reg_bits = d_.vector_bits = 128;
                    rm_bits = integer;
                }
                break;
            case Map2Kind::Broadcast:
                if (!d_.vex) fail();
                if (d_.rex_w || d_.vvvv || ((b == 0x19 || b == 0x1a || b == 0x5a) && vl != 256))
                    invalid = true;
                memory_only = b == 0x1a || b == 0x5a;
                rm_bits = (b >= 0x78 ? 8u : 32u) << (b & 3);
                break;
            case Map2Kind::PmovExtend: {
                constexpr unsigned expansion[]{2, 4, 8, 2, 4, 2};
                rm_bits = vl / expansion[b & 7];
                break;
            }
            case Map2Kind::Invalid:
                fail();
            }
        } else if (map == 3 && packed) {
            immediate = true;
            switch (map3_table[b]) {
            case Map3Kind::Plain:
            case Map3Kind::BlendLegacy:
                break;
            case Map3Kind::RoundScalar:
                rm_bits = b == 0x0a ? 32 : 64;
                break;
            case Map3Kind::VexPermImm:
                if (!d_.vex) fail();
                if (d_.vvvv || (b < 2 ? !d_.rex_w || vl != 256 : d_.rex_w)) invalid = true;
                break;
            case Map3Kind::VexPerm2:
                if (!d_.vex) fail();
                if (d_.rex_w || vl != 256) invalid = true;
                break;
            case Map3Kind::VexBlend:
                if (!d_.vex) fail();
                if (d_.rex_w) invalid = true;
                break;
            case Map3Kind::PcmpStr:
                if (d_.vex && (d_.vvvv || vl != 128)) invalid = true;
                break;
            case Map3Kind::Pextr:
                to_rm = rm_gpr = true;
                memory_bits = b == 0x16 ? integer : b == 0x17 ? 32 : 8u << (b - 0x14);
                rm_bits = std::max(memory_bits, 32u);
                break;
            case Map3Kind::Lane128:
                if (!d_.vex) fail();
                if (vl != 256 || d_.rex_w || ((b & 1) && d_.vvvv)) invalid = true;
                to_rm = (b & 1) != 0;
                rm_bits = 128;
                break;
            case Map3Kind::Vcvtps2ph:
                if (!d_.vex) fail();
                to_rm = true;
                rm_bits = vl / 2;
                invalid = d_.rex_w || d_.vvvv;
                break;
            case Map3Kind::Insertps:
                memory_bits = 32;
                break;
            case Map3Kind::Pinsr:
                rm_gpr = true;
                rm_bits = b == 0x20 ? 32 : integer;
                memory_bits = b == 0x20 ? 8 : integer;
                break;
            case Map3Kind::Invalid:
                fail();
            }
        } else fail();

        auto m = modrm(rm_bits, reg_bits);
        if (invalid || (m.rm.kind == Kind::Mem ? register_only : memory_only)) {
            if (immediate) byte();
            return set(Op::Ud2);
        }
        if (d_.vex && ((map == 1 && ((scalar && map1_scalar_fp[b]) || b == 0x2e || b == 0x2f)) ||
                       (map == 3 && (b == 0x0a || b == 0x0b))))
            d_.vector_bits = 128;
        if (map == 2 && (b == 0x0e || b == 0x0f || b == 0x17 || b == 0x2a || b == 0x41)) {
            if ((b == 0x41 && vl != 128) || (d_.vex && d_.vvvv)) return set(Op::Ud2);
        }
        if (map == 3 && (b == 0x21 || b == 0x41) && vl != 128) {
            byte();
            return set(Op::Ud2);
        }
        if (!reg_gpr) m.reg.kind = Kind::Xmm;
        if (m.rm.kind == Kind::Mem) {
            if (memory_bits) m.rm.width = static_cast<std::uint16_t>(memory_bits);
        } else {
            if (!rm_gpr) m.rm.kind = Kind::Xmm;
        }
        if (group) {
            d_.cc = m.group;
            if (m.group != 2 && m.group != 6 && !(b != 0x73 && m.group == 4) &&
                    !(b == 0x73 && (m.group == 3 || m.group == 7))) {
                byte();
                return set(Op::Ud2);
            }
            m.reg = m.rm;
            if (d_.vex) m.reg.reg = d_.vvvv;
        }
        set(Op::Simd, to_rm ? m.rm : m.reg, to_rm ? m.reg : m.rm, immediate ? imm(8) : Operand{});
    }

    void extended(Byte b) {
        const auto w = size();
        if (b >= 0x40 && b <= 0x4f) {
            d_.cc = b & 15;
            return binary(Op::Cmov, w, true);
        }
        if (b >= 0x80 && b <= 0x8f) return relative(Op::Jcc, 32, b & 15);
        if (b >= 0x90 && b <= 0x9f) {
            d_.cc = b & 15;
            return set(Op::Setcc, modrm(8).rm);
        }
        if (b >= 0xc8 && b <= 0xcf && w >= 32) return set(Op::Bswap, opcode_reg(b, w));
        switch (b) {
        case 0x00: {
            const auto m = modrm(16);
            if (m.group <= 3) return set(Op::Privileged);
            if (m.group == 4 || m.group == 5) return set(m.group == 4 ? Op::Verr : Op::Verw,{},m.rm);
            return set(Op::Ud2);
        }
        case 0x01: {
            const Byte mod = byte();
            const Byte group = (mod >> 3) & 7;
            Operand rm;
            rm_operand(rm, mod, 16);
            if (group == 4 || group == 6 ||
                (rm.kind == Kind::Mem && (group <= 3 || group == 7)))
                return set(Op::Privileged);
            switch (mod) {
            case 0xd0: return x87_op(x87::Action::ReadXcr);
            case 0xd1: return x87_op(x87::Action::WriteXcr);
            case 0xf8: return set(Op::Privileged);
            case 0xf9: return set(Op::Rdtscp);
            default: fail();
            }
        }
        case 0x02: case 0x03: {
            const auto m = modrm(16,w);
            return set(b == 0x02 ? Op::Lar : Op::Lsl,m.reg,m.rm);
        }
        case 0x33:
        case 0x06: case 0x08: case 0x09:
        case 0x30: case 0x32: return set(Op::Privileged);
        case 0x20: case 0x21: case 0x22: case 0x23: {
            const auto number = ((byte() >> 3) & 7) | ((rex_ & 4) << 1);
            const bool valid = (b & 1) ? number < 8 : ((0x11d >> number) & 1);
            return set(valid ? Op::Privileged : Op::Ud2);
        }
        case 0xff: case 0xb9: modrm(w); return set(Op::Ud2);
        case 0x0b: return set(Op::Ud2);
        case 0x0d: {
            const auto m = modrm(8);
            if (m.rm.kind != Kind::Mem || m.group > 2) fail();
            return set(Op::Nop);
        }
        case 0x18: case 0x1e: case 0x1f: modrm(w); return set(Op::Nop);
        case 0x31: return set(Op::Rdtsc);
        case 0x38: case 0x3a: {
            d_.simd_map = b == 0x38 ? 2 : 3;
            const auto opcode = byte();
            if (b == 0x38 && d_.rep == 0xf2 && (opcode == 0xf0 || opcode == 0xf1)) {
                const auto m = modrm(opcode == 0xf0 ? 8 : w,rex_ & 8 ? 64 : 32);
                return set(Op::Crc32,m.reg,m.rm);
            }
            if (b == 0x38 && !d_.rep && (opcode == 0xf0 || opcode == 0xf1)) {
                const auto m = modrm(w);
                if (m.rm.kind != Kind::Mem) return set(Op::Ud2);
                return opcode == 0xf0 ? set(Op::Movbe,m.reg,m.rm) : set(Op::Movbe,m.rm,m.reg);
            }
            if (b == 0x38 && opcode == 0xf6 && (d_.rep == 0xf3 || (!d_.rep && short_)))
                return binary(d_.rep ? Op::Adox : Op::Adcx,(rex_ & 8) ? 64 : 32,true);
            return simd(opcode);
        }
        case 0xa0: case 0xa8: {
            const auto reg = b == 0xa0 ? SegmentRegister::Fs : SegmentRegister::Gs;
            return set(Op::Push,literal(guest_selector(reg),stack_width()));
        }
        case 0xa2: return set(Op::Cpuid);
        case 0xa3: case 0xab: case 0xb3: case 0xbb: return binary(bitops[(b >> 3) & 3], w);
        case 0xa4: case 0xa5: case 0xac: case 0xad: {
            const auto m = modrm(w);
            return set(b & 8 ? Op::Shrd : Op::Shld, m.rm, m.reg, b & 1 ? reg(Rcx, 8) : imm(8));
        }
        case 0xae: return group15();
        case 0xaf: return binary(Op::Imul, w, true);
        case 0xb0: case 0xb1: return binary(Op::Cmpxchg, even_byte(b));
        case 0xb6: case 0xb7: case 0xbe: case 0xbf: {
            const auto m = modrm(b & 1 ? 16 : 8, w);
            return set(b & 8 ? Op::Movsx : Op::Movzx, m.reg, m.rm);
        }
        case 0xb8:
            if (d_.rep == 0xf3) return binary(Op::Popcnt, w, true);
            fail();
        case 0xba: {
            const auto m = modrm(w);
            if (m.group < 4) return set(Op::Ud2);
            return set(bitops[m.group - 4], m.rm, imm(8));
        }
        case 0xbc: case 0xbd:
            if (d_.rep == 0xf3) return binary(b & 1 ? Op::Lzcnt : Op::Tzcnt, w, true);
            return binary(b & 1 ? Op::Bsr : Op::Bsf, w, true);
        case 0xc0: case 0xc1: return binary(Op::Xadd, even_byte(b));
        case 0xc3: {
            const auto m = modrm(w);
            if (m.rm.kind != Kind::Mem || w == 16 || d_.rep) return set(Op::Ud2);
            return set(Op::Mov,m.rm,m.reg);
        }
        case 0xc7: {
            auto m = modrm(rex_ & 8 ? 128 : 64);
            if (d_.rep == 0xf3 && m.group == 7) {
                m.rm.width = 64;
                return m.rm.kind == Kind::Reg ? set(Op::Rdpid,m.rm) : set(Op::Ud2);
            }
            if (m.group == 4) {
                if (d_.rep || short_ || m.rm.kind != Kind::Mem) return set(Op::Ud2);
                x87_op(x87::Action::SaveExtended,m.rm,8*x87::xstate_size,true);
                d_.aux.imm = x87::compact_layout | (rex_ & 8 ? x87::wide_pointer : 0);
                return;
            }
            if (m.group != 1) fail();
            return m.rm.kind == Kind::Mem ? set(Op::CmpxchgPair,m.rm) : set(Op::Ud2);
        }
        default: return simd(b);
        }
    }
};

// Keep Decoder's 15-byte spill buffer and exception frame out of decode()'s
// prologue so the hot fast path has no stack canary and minimal spills.
[[gnu::noinline]] void decode_slow(const Memory& memory, Word rip, Decoded& result,
                                   const Byte* direct) {
    const unsigned page_left = static_cast<unsigned>(page_size - (rip & (page_size - 1)));
    Decoder(memory, rip, result, direct, page_left).run();
}

// Keep this to eight arguments so the AArch64 call can be a tail branch
// without an outgoing stack slot.
[[gnu::noinline]] void decode_secondary(const Memory& memory, Word rip, Decoded& result,
                                        const Byte* direct, const Byte* cur, Byte b, Byte rex,
                                        PrimaryEntry e) {
    const unsigned w = 32u + ((rex & 8u) << 2);
    switch (e.kind()) {
    case PrimaryKind::Simple:
        if (b == 0xc3 || b == 0xcc) {
            result.op = static_cast<Op>(e.op);
        } else if (b == 0xc2) {
            result.op = Op::Ret;
            result.src.kind = Kind::Imm;
            result.src.width = 16;
            result.src.imm = load_u16(cur);
            cur += 2;
        } else if (b == 0xc9) {
            result.op = Op::Leave;
            result.dst.kind = Kind::Reg;
            result.dst.width = 64;
            result.dst.reg = Rbp;
        } else if (b >= 0x90 && b <= 0x97) {
            const unsigned idx = (b & 7) | ((rex & 1) << 3);
            if (idx == Rax) {
                result.op = Op::Nop;
            } else {
                result.op = Op::Xchg;
                result.dst.kind = Kind::Reg;
                result.dst.width = static_cast<std::uint16_t>(w);
                result.dst.reg = Rax;
                result.src.kind = Kind::Reg;
                result.src.width = static_cast<std::uint16_t>(w);
                result.src.reg = static_cast<Byte>(idx);
            }
        } else if (b == 0x98) {
            result.op = Op::Cbw;
            result.dst.kind = Kind::Reg;
            result.dst.width = static_cast<std::uint16_t>(w);
            result.dst.reg = Rax;
            result.src.kind = Kind::Reg;
            result.src.width = static_cast<std::uint16_t>(w >> 1);
            result.src.reg = Rax;
        } else {
            result.op = Op::Cwd;
            result.dst.kind = Kind::Reg;
            result.dst.width = static_cast<std::uint16_t>(w);
            result.dst.reg = Rdx;
            result.src.kind = Kind::Reg;
            result.src.width = static_cast<std::uint16_t>(w);
            result.src.reg = Rax;
        }
        result.next = rip + static_cast<Word>(cur - direct);
        return;
    case PrimaryKind::Esc0F:
        if (fast_decode_0f(result, rip, direct, cur, rex, w)) return;
        break;
    case PrimaryKind::AluImm: {
        const Byte mod = *cur++;
        result.op = alu[(mod >> 3) & 7];
        if (b == 0x80) {
            cur = fast_rm<true>(result.dst, cur, mod, 8, rex);
            result.src.kind = Kind::Imm;
            result.src.width = 8;
            result.src.imm = *cur++;
        } else {
            cur = fast_rm<false>(result.dst, cur, mod, w, rex);
            cur = fast_imm_alu(result.src, cur, w, b == 0x83);
        }
        result.next = rip + static_cast<Word>(cur - direct);
        return;
    }
    case PrimaryKind::PushPop:
        result.op = static_cast<Op>(e.op);
        result.dst.kind = Kind::Reg;
        result.dst.width = 64;
        result.dst.reg = static_cast<Byte>((b & 7) | ((rex & 1) << 3));
        result.next = rip + static_cast<Word>(cur - direct);
        return;
    case PrimaryKind::OtherFast:
        if (fast_decode_other(result, rip, direct, cur, b, rex, w)) return;
        break;
    case PrimaryKind::MovImmReg:
        result.op = Op::Mov;
        if (b & 8) {
            fast_set_reg<false>(result.dst, (b & 7) | ((rex & 1) << 3), w, rex);
            result.src.kind = Kind::Imm;
            result.src.width = static_cast<std::uint16_t>(w);
            if (w == 64) {
                result.src.imm = load_u64(cur);
                cur += 8;
            } else {
                result.src.imm = static_cast<std::uint32_t>(load_s32(cur));
                cur += 4;
            }
        } else {
            fast_set_reg<true>(result.dst, (b & 7) | ((rex & 1) << 3), 8, rex);
            result.src.kind = Kind::Imm;
            result.src.width = 8;
            result.src.imm = *cur++;
        }
        result.next = rip + static_cast<Word>(cur - direct);
        return;
    case PrimaryKind::MovImmRM: {
        const Byte mod = *cur++;
        if (mod == 0xf8) [[unlikely]] break;
        if ((mod >> 3) & 7) {
            cur = skip_rm(cur, mod);
            result.op = Op::Ud2;
        } else {
            result.op = Op::Mov;
            if (b & 1) {
                cur = fast_rm<false>(result.dst, cur, mod, w, rex);
                cur = fast_imm_alu(result.src, cur, w, false);
            } else {
                cur = fast_rm<true>(result.dst, cur, mod, 8, rex);
                result.src.kind = Kind::Imm;
                result.src.width = 8;
                result.src.imm = *cur++;
            }
        }
        result.next = rip + static_cast<Word>(cur - direct);
        return;
    }
    case PrimaryKind::Slow:
        if (!rex && fast_decode_prefixed(result, rip, direct, cur, b)) return;
        break;
    default:
        break;
    }
    decode_slow(memory, rip, result, direct);
}

} // namespace

Decoded decode(const Memory& memory, std::uint64_t rip) {
    // Let Clang copy the defaults (including no_reg and the SIMD fields)
    // with paired vector loads/stores instead of many small scalar stores.
    const FlatView fv = memory.flat();
    static constexpr Decoded initial{};
    Decoded result = initial;
    const Byte* direct = nullptr;
    if (fv.base && rip < flat_span &&
        (__atomic_load_n(&fv.table[rip >> 12], __ATOMIC_RELAXED) & fast_exec)) [[likely]] {
        direct = reinterpret_cast<const Byte*>(fv.base + rip);
        if ((rip & (page_size - 1)) <= page_size - 15) [[likely]] {
            result.rip = rip;
            // Branchless optional REX prefix decode (~46% of x64 instructions have REX).
            const Byte b0 = direct[0];
            const Byte b1 = direct[1];
            const bool is_rex = (b0 & 0xf0) == 0x40;
            const Byte rex = is_rex ? b0 : Byte{0};
            const Byte b = is_rex ? b1 : b0;
            const Byte* cur = direct + 1 + is_rex;
            const auto e = primary_table[b];
            const auto kind = e.kind();
            // Hot path 1 (~44% of real x64 instructions): MOV, ALU, TEST, XCHG, LEA, MOVSXD.
            if (kind == PrimaryKind::BinaryRM) [[likely]] {
                const Byte mod = *cur++;
                if ((e.meta & F_LEA) && mod >= 0xc0) [[unlikely]] {
                    result.op = Op::Ud2;
                    result.next = rip + static_cast<Word>(cur - direct);
                    return result;
                }
                result.op = static_cast<Op>(e.op);
                const bool to_reg = (e.meta & F_TO_REG) != 0;
                Operand& reg_op = to_reg ? result.dst : result.src;
                Operand& rm_op = to_reg ? result.src : result.dst;
                const unsigned reg_idx = ((mod >> 3) & 7) | ((rex & 4) << 1);
                if (!(e.meta & F_BYTE)) [[likely]] {
                    const unsigned w = 32u + ((rex & 8u) << 2);
                    const unsigned rm_bits = (e.meta & F_MOVSXD) ? 32u : w;
                    fast_set_reg<false>(reg_op, reg_idx, w, rex);
                    cur = fast_rm<false>(rm_op, cur, mod, rm_bits, rex);
                } else {
                    fast_set_reg<true>(reg_op, reg_idx, 8, rex);
                    cur = fast_rm<true>(rm_op, cur, mod, 8, rex);
                }
                result.next = rip + static_cast<Word>(cur - direct);
                return result;
            }
            // Hot path 2 (~15%): CALL rel32, JMP rel8/rel32, Jcc rel8.
            if (kind == PrimaryKind::RelBranch) {
                const bool is32 = (e.meta & F_REL32) != 0;
                const std::int32_t raw32 = load_s32(cur);
                const std::int64_t off = is32 ? std::int64_t{raw32} : std::int64_t{static_cast<std::int8_t>(raw32)};
                cur += is32 ? 4u : 1u;
                result.op = static_cast<Op>(e.op);
                result.cc = (e.meta & F_HAS_CC) ? (b & 15) : 0;
                result.dst.kind = Kind::Imm;
                result.dst.width = 64;
                const Word next = rip + static_cast<Word>(cur - direct);
                result.dst.imm = next + static_cast<Word>(off);
                result.next = next;
                return result;
            }
            decode_secondary(memory, rip, result, direct, cur, b, rex, e);
            return result;
        }
    }
    decode_slow(memory, rip, result, direct);
    return result;
}

} // namespace transmute::win64
