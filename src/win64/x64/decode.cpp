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

Operand literal(Word value, unsigned width) {
    Operand o;
    o.kind = Kind::Imm;
    o.width = width;
    o.imm = value & (UINT64_MAX >> (64 - width));
    return o;
}

bool lockable(Op op) {
    switch (op) {
    case Op::Add: case Op::Adc: case Op::Sub: case Op::Sbb:
    case Op::And: case Op::Or: case Op::Xor: case Op::Xadd: case Op::Cmpxchg: case Op::CmpxchgPair:
    case Op::Inc: case Op::Dec: case Op::Not: case Op::Neg:
    case Op::Bts: case Op::Btr: case Op::Btc: case Op::Xchg:
        return true;
    default: return false;
    }
}

class Decoder {
public:
    Decoder(const Memory& memory, Word rip, Decoded& result) : memory_(memory), d_(result) {
        d_.rip = rip;
        // Fetch checks Execute (a read window only checks Read). Stay on
        // this page until the instruction actually needs the next one.
        fetched_ = std::min<Word>(sizeof(bytes_), page_size - rip % page_size);
        memory_.fetch(rip, bytes_, fetched_);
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
                if (d_.lock && (d_.dst.kind != Kind::Mem || !lockable(d_.op))) {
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
    bool short_{};
    SegmentRegister segment_{SegmentRegister::Ds};
    Byte rex_{};
    unsigned offset_{}, fetched_;
    Byte bytes_[15];

    [[noreturn]] void fail(const char* reason = "unsupported opcode") const {
        std::ostringstream s;
        s << "x64 " << reason << " at 0x" << std::hex << d_.rip << " [";
        for (unsigned i = 0; i < offset_; ++i) {
            if (i) s << ' ';
            if (bytes_[i] < 16) s << '0';
            s << unsigned(bytes_[i]);
        }
        throw std::runtime_error(s.str() + "]");
    }

    [[gnu::cold]] void refill(unsigned required) {
        // A split operand can also be overlong. Fetch its in-limit bytes
        // first so a fault on the next page still precedes #GP.
        if (fetched_ < sizeof(bytes_)) {
            memory_.fetch(d_.rip + fetched_, bytes_ + fetched_, sizeof(bytes_) - fetched_);
            fetched_ = sizeof(bytes_);
        }
        if (required > sizeof(bytes_))
            throw CpuFault(0xc0000005,d_.rip,"x64 #GP instruction exceeds 15 bytes");
    }

    Byte byte() {
        if (offset_ == fetched_) [[unlikely]] refill(offset_ + 1);
        return bytes_[offset_++];
    }

    Word raw(unsigned bits, bool extend = false) {
        static_assert(std::endian::native == std::endian::little);
        Word result = 0;
        const auto n = offset_;
        const auto end = n + bits / 8;
        if (end > fetched_) [[unlikely]] refill(end);
        switch (bits) {
        case 8: result = bytes_[n]; break;
        case 16: std::memcpy(&result, bytes_ + n, 2); break;
        case 32: std::memcpy(&result, bytes_ + n, 4); break;
        case 64: std::memcpy(&result, bytes_ + n, 8); break;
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

    // These helpers populate a fresh Operand, including when writing
    // directly to the default-initialized Decoded result.
    void init_reg(Operand& o, unsigned index, unsigned bits) const {
        o.kind = Kind::Reg;
        o.width = bits;
        o.high = !rex_ && bits == 8 && index >= 4 && index < 8;
        o.reg = index - (o.high ? 4 : 0);
    }

    Operand reg(unsigned index, unsigned bits) const {
        Operand o;
        init_reg(o, index, bits);
        return o;
    }

    Operand opcode_reg(Byte b, unsigned bits) const { return reg((b & 7) | ((rex_ & 1) << 3), bits); }

    void init_mem(Operand& o, unsigned width) const {
        o.kind = Kind::Mem;
        o.width = width;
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
        if (rm == 4) {
            const Byte sib = byte();
            a.scale = 1u << (sib >> 6);
            const Byte index = ((sib >> 3) & 7) | ((rex_ & 2) << 2);
            if (vsib || index != Rsp) a.index = index;
            if (mode || (sib & 7) != 5) a.base = (sib & 7) | ((rex_ & 1) << 3);
        } else if (mode == 0 && rm == 5) {
            a.rip_relative = true;
        } else {
            a.base = rm | ((rex_ & 1) << 3);
        }
        if (mode == 1 || mode == 2 || a.base == no_reg)
            a.disp = std::bit_cast<std::int64_t>(raw(mode == 1 ? 8 : 32, true));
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
        // The output operands already have their default values. Decode
        // straight into them when the opcode fixes the operand order.
        const Byte b = byte();
        d_.op = op;
        init_reg(to_reg ? d_.dst : d_.src, ((b >> 3) & 7) | ((rex_ & 4) << 1), bits);
        rm_operand(to_reg ? d_.src : d_.dst, b, bits);
    }

    void relative(Op op, unsigned bits, Byte cc = 0) {
        const auto offset = raw(bits, true);
        d_.op = op;
        d_.dst = literal(d_.rip + offset_ + offset, 64);
        d_.cc = cc;
    }

    // Keep frequent integer instructions out of the larger opcode switch
    // and its stack frame, including for the usual single REX prefix.
    void primary(Byte b) {
        if ((b & 0xfc) == 0x88) return binary(Op::Mov, even_byte(b), b & 2);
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
        // Legacy segment pushes/pops, BCD adjustments, PUSHA/POPA,
        // immediate far control transfers and INTO are invalid in long mode.
        case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f:
        case 0x27: case 0x2f: case 0x37: case 0x3f: case 0x60: case 0x61:
        case 0x9a: case 0xce: case 0xd4: case 0xd5: case 0xea: return set(Op::Ud2);
        case 0x0f: return extended(byte());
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
            // REX.B can select a high GPR. The three-bit segment index
            // is not extended. Even with REX.W the memory operand is m16.
            auto m = modrm(16);
            if (m.group >= 6 || (b == 0x8e && m.group == 1)) return set(Op::Ud2);
            if (b == 0x8e) fail("unsupported segment register write");
            if (m.rm.kind == Kind::Reg) m.rm.width = w;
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
        case 0xc4: case 0xc5: return vex(b);
        case 0xc6: case 0xc7: {
            const auto modrm_offset = offset_;
            const auto m = modrm(bw);
            if (bytes_[modrm_offset] == 0xf8) fail("unsupported RTM instruction"); // XABORT, XBEGIN
            if (m.group) return set(Op::Ud2);
            return set(Op::Mov, m.rm, imm(bw));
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
        // Guest CPL3, IOPL=0, no ports enabled. Deny these before
        // evaluating any implicit string or stack addresses.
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
            m.rm.width = m.group == 6 ? stack_width() : 64;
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

    // Intel SDM Vol. 2 VEX syntax. vvvv is already inverted, so an
    // unused field must decode to zero. Distinguish invalid encodings
    // of implemented instructions (#UD) from unsupported opcodes.
    bool invalid_vex() const {
        const auto op = d_.variant & 255;
        const bool extra = d_.vvvv != 0;
        const bool wide = d_.vector_bits == 256;
        const bool scalar = d_.rep != 0;
        const bool memory = d_.dst.kind == Kind::Mem || d_.src.kind == Kind::Mem;
        if (d_.simd_map == 1) {
            switch (op) {
            case 0x10: case 0x11: return extra && (!scalar || memory);
            case 0x12: case 0x16: return scalar ? extra : wide;
            case 0x13: case 0x17: case 0x6e: case 0x7e: case 0xc5: case 0xd6:
                return wide || extra;
            case 0xc4: return wide;
            case 0x51: case 0x52: case 0x53: case 0x5a: return extra && !scalar;
            case 0x28: case 0x29: case 0x2b: case 0x2c: case 0x2d: case 0x2e: case 0x2f:
            case 0x50: case 0x5b: case 0x6f: case 0x70: case 0x77: case 0x7f:
            case 0xd7: case 0xe6: case 0xe7: case 0xf0: return extra;
            default: return false;
            }
        }
        if (d_.simd_map == 2) {
            if (op == 0x16 || op == 0x36) return d_.rex_w || !wide; // VPERMPS/D
            if ((op >= 0x0c && op <= 0x0f) || op == 0x46) return d_.rex_w;
            return extra && ((op >= 0x1c && op <= 0x1e) ||
                (op >= 0x20 && op <= 0x25) || (op >= 0x30 && op <= 0x35));
        }
        if (op == 8 || op == 9) return extra;
        if (op >= 0x14 && op <= 0x17) return extra || wide;
        if (op >= 0x20 && op <= 0x22) return wide;
        return false;
    }

    void x87_op(x87::Action op, Operand operand = {}, unsigned bits = 0, bool store = false) {
        d_.variant = static_cast<std::uint16_t>(op);
        operand.width = bits;
        set(Op::X87,store ? operand : Operand{},store ? Operand{} : operand);
    }

    void floating_stack(Byte opcode) {
        using enum x87::Action;
        const auto modrm_offset = offset_;
        const auto m = modrm(16);
        const auto second = bytes_[modrm_offset];
        constexpr std::array math{Add,Multiply,Compare,ComparePop,Subtract,ReverseSubtract,Divide,ReverseDivide};
        // Intel SDM Vol. 3 §23.18.9 defines the legacy register aliases.
        // Keep the original FOP even when an alias shares a primitive.
        if (!(opcode & 1) && m.rm.kind == Kind::Mem) {
            const unsigned width = opcode == 0xdc ? 64 : opcode == 0xde ? 16 : 32;
            x87_op(math[m.group],m.rm,width);
        } else if (m.rm.kind == Kind::Mem) {
            const auto key = ((opcode & 7) << 4) | m.group;
            switch (key) {
            case 0x14: case 0x16: case 0x54: case 0x56: {
                const bool full = opcode == 0xdd, store = m.group == 6;
                const auto op = full ? (store ? SaveLegacy : RestoreLegacy) :
                                       (store ? StoreEnvironment : LoadEnvironment);
                x87_op(op,m.rm,8*((short_ ? 14 : 28) + (full ? 80 : 0)),store);
                break;
            }
            case 0x15: x87_op(LoadControl,m.rm,16); break;
            case 0x17: x87_op(StoreControl,m.rm,16,true); break;
            case 0x57: x87_op(StoreStatus,m.rm,16,true); break;
            case 0x10: case 0x50: x87_op(LoadReal,m.rm,opcode == 0xd9 ? 32 : 64); break;
            case 0x12: case 0x13: case 0x52: case 0x53:
                x87_op(m.group == 2 ? StoreReal : PopReal,m.rm,opcode == 0xd9 ? 32 : 64,true);
                break;
            case 0x35: x87_op(LoadReal,m.rm,80); break;
            case 0x37: x87_op(PopReal,m.rm,80,true); break;
            case 0x70: case 0x30: x87_op(LoadInteger,m.rm,opcode == 0xdf ? 16 : 32); break;
            case 0x74: x87_op(LoadDecimal,m.rm,80); break;
            case 0x75: x87_op(LoadInteger,m.rm,64); break;
            case 0x76: x87_op(PopDecimal,m.rm,80,true); break;
            case 0x72: case 0x73: case 0x32: case 0x33:
                x87_op(m.group == 2 ? StoreInteger : PopInteger,m.rm,opcode == 0xdf ? 16 : 32,true);
                break;
            case 0x77: x87_op(PopInteger,m.rm,64,true); break;
            case 0x31: case 0x51: case 0x71:
                x87_op(TruncateInteger,m.rm,opcode == 0xdb ? 32 : opcode == 0xdd ? 64 : 16,true);
                break;
            default: fail("unsupported x87 memory operation");
            }
        } else if (opcode == 0xd8 || opcode == 0xdc) x87_op(math[m.group]);
        else if (opcode == 0xde && second == 0xd9) x87_op(ComparePopTwice);
        else if (opcode == 0xde && m.group != 3) x87_op(m.group == 2 ? ComparePop : math[m.group]);
        else if (opcode == 0xda && second == 0xe9) x87_op(CompareQuietPopTwice);
        else if ((opcode == 0xda || opcode == 0xdb) && m.group < 4) x87_op(ConditionalMove);
        else if (opcode == 0xdb && m.group == 5) x87_op(CompareQuietFlags);
        else if (opcode == 0xdb && m.group == 6) x87_op(CompareFlags);
        else if (opcode == 0xdf && m.group == 0) x87_op(FreePop);
        else if ((opcode == 0xdd || opcode == 0xdf) && m.group == 1) x87_op(Exchange);
        else if (opcode == 0xdf && (m.group == 2 || m.group == 3)) x87_op(PopReg);
        else if (opcode == 0xdf && m.group == 5) x87_op(CompareQuietFlagsPop);
        else if (opcode == 0xdf && m.group == 6) x87_op(CompareFlagsPop);
        else if (opcode == 0xdf && second == 0xe0) x87_op(StatusAx);
        else if (opcode == 0xdb && (second == 0xe0 || second == 0xe1 || second == 0xe4))
            return set(Op::Nop); // FENI, FDISI, FSETPM leave all FPU state alone.
        else if (opcode == 0xdb && second == 0xe2) x87_op(Clear);
        else if (opcode == 0xdb && second == 0xe3) x87_op(Init);
        else if (opcode == 0xdd && m.group == 0) x87_op(Free);
        else if (opcode == 0xdd && m.group == 2) x87_op(StoreReg);
        else if (opcode == 0xdd && m.group == 3) x87_op(PopReg);
        else if (opcode == 0xdd && m.group == 4) x87_op(CompareQuiet);
        else if (opcode == 0xdd && m.group == 5) x87_op(CompareQuietPop);
        else if (opcode == 0xd9) {
            if (second < 0xc8) x87_op(LoadReg);
            else if (second < 0xd0) x87_op(Exchange);
            else if (second == 0xd0) x87_op(Noop);
            else if (m.group == 3) x87_op(PopReg); // D9 D8+i suppresses #IS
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

    // Intel SDM Vol. 2, group 15. The mandatory prefix selects the
    // operation before any operand access. FSGSBASE, CET, PTWRITE
    // and WAITPKG are absent from this guest's CPUID profile.
    void group15() {
        const auto m = modrm(32);
        if (m.rm.kind == Kind::Reg) {
            if (!d_.vex && !d_.rep && !short_ && m.group >= 5)
                return set(Op::Fence); // LFENCE, MFENCE, SFENCE ignore r/m.
            return set(Op::Ud2);
        }
        if (d_.rep) return set(Op::Ud2);
        if (!d_.vex && (m.group == 7 || (short_ && m.group == 6))) {
            // CLFLUSH, CLFLUSHOPT and CLWB. Guest RAM is coherent.
            // CLWB permits eviction, so the same checked generation
            // update handles all three without exposing a host pointer.
            auto address = m.rm;
            address.width = 8;
            return set(Op::Clflush,{},address);
        }
        if (short_) return set(Op::Ud2);
        if (m.group == 2 || m.group == 3) {
            d_.variant = 0xae;
            d_.cc = m.group;
            if (m.group == 2) return set(Op::Simd,{},m.rm); // (V)LDMXCSR
            return set(Op::Simd,m.rm); // (V)STMXCSR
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

    // VEX encodes BMI register operands even when XMM/YMM are unused.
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
            set(Op::Simd); // EMMS
            return true;
        }
        const bool group = b >= 0x71 && b <= 0x73;
        const bool store = b == 0x7e || b == 0x7f || b == 0xe7;
        const bool gpr = b == 0x6e || b == 0x7e;
        const bool result_gpr = b == 0xc5 || b == 0xd7;
        const bool register_only = result_gpr || group || bridge || b == 0xf7;
        const bool immediate = group || align || b == 0x70 || b == 0xc4 || b == 0xc5;
        const bool packed = (b >= 0x60 && b <= 0x6b) || (b >= 0x6f && b <= 0x76) ||
            (b >= 0xd1 && b <= 0xd5) || (b >= 0xd7 && b <= 0xe5) ||
            (b >= 0xe8 && b <= 0xef) || (b >= 0xf1 && b <= 0xfe);
        if (!packed && !bridge && !gpr && !store && !immediate && !supplemental) return false;
        d_.vector_bits = 64;
        auto m = modrm((gpr && !d_.rex_w) || b == 0xc4 ? 32 : 64,result_gpr ? 32 : 64);
        const auto control = immediate ? imm(8) : Operand{};
        if (m.rm.kind == Kind::Mem ? register_only : b == 0xe7) {
            set(Op::Ud2);
            return true;
        }
        // REX can extend the XMM, GPR or address register only. MMX
        // operands have no high register bank.
        auto select = [](Operand& o, bool xmm) {
            o.kind = xmm ? Kind::Xmm : Kind::Mmx;
            if (!xmm) o.reg &= 7;
        };
        if (!result_gpr) select(m.reg,prefix == 0xf3);
        if (m.rm.kind == Kind::Reg) {
            if (!gpr && b != 0xc4) select(m.rm,prefix == 0xf2);
        } else if (b >= 0x60 && b <= 0x62) m.rm.width = 32; // PUNPCKL m32
        else if (b == 0xc4) m.rm.width = 16; // PINSRW m16
        if (b == 0xf7) {
            auto target = mem(64);
            target.mem.base = Rdi;
            set(Op::Simd,target,m.reg,m.rm); // MASKMOVQ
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
        d_.variant = (unsigned(prefix) << 8) | b;
        d_.rex_w = rex_ & 8;
        const unsigned vl = d_.vector_bits, integer = d_.rex_w ? 64 : 32;
        if (d_.vex && scalar_vex(b,prefix,integer)) return;
        if (!d_.vex && mmx(b,prefix)) return;
        if (map == 1 && b == 0x77 && d_.vex) return set(prefix ? Op::Ud2 : Op::Simd);
        if (d_.vex && map == 2 && packed && b >= 0x90 && b <= 0x93) {
            // VSIB uses all sixteen vector indices, including index 4.
            // Keep the vector in aux so ordinary addressing never reads
            // the GPR with the same register number.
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
            case 0x52: case 0x53: // RSQRTPS/SS and RCPPS/SS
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
                rm_bits = 128; // Shared shift count is always an XMM or m128.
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
                return set(Op::Simd,target,m.reg,m.rm); // MASKMOVDQU implicit [RDI or EDI]
            }
            default:
                if (!packed || !((b >= 0x60 && b <= 0x6d) || (b >= 0x74 && b <= 0x76) ||
                        (b >= 0xd1 && b <= 0xd5) || (b >= 0xd8 && b <= 0xe5) ||
                        (b >= 0xe8 && b <= 0xef) || (b >= 0xf1 && b <= 0xf6) ||
                        (b >= 0xf8 && b <= 0xfe))) fail();
            }
        } else if (map == 2 && packed) {
            if ((b <= 0x0b) || (!d_.vex && (b == 0x10 || b == 0x14 || b == 0x15)) ||
                (d_.vex && (b == 0x0c || b == 0x0d)) ||
                (d_.vex && (b == 0x16 || b == 0x36)) ||
                b == 0x17 || (b >= 0x1c && b <= 0x1e) || b == 0x28 || b == 0x29 ||
                b == 0x2b || b == 0x37 || (b >= 0x38 && b <= 0x40) ||
                (d_.vex && b >= 0x45 && b <= 0x47)) {
                // Both vector operands have the selected vector length.
            } else if ((d_.vex && (b == 0x0e || b == 0x0f)) || b == 0x2a || b == 0x41) {
                memory_only = b == 0x2a; // MOVNTDQA
            } else if (d_.vex && b == 0x13) { // VCVTPH2PS
                rm_bits = vl / 2;
                invalid = d_.rex_w || d_.vvvv;
            } else if (d_.vex && ((b >= 0x2c && b <= 0x2f) || b == 0x8c || b == 0x8e)) {
                invalid = b < 0x80 && d_.rex_w;
                memory_only = true;
                to_rm = b & 2;
            } else if (d_.vex && b >= 0x96 && b <= 0xbf && (b & 15) >= 6) {
                // All FMA3 forms use ModRM.reg as both a source and the
                // destination. Scalar LIG forms always merge into XMM.
                if ((b & 15) >= 8 && (b & 1)) {
                    reg_bits = d_.vector_bits = 128;
                    rm_bits = integer;
                }
            } else if (d_.vex && ((b >= 0x18 && b <= 0x1a) || (b >= 0x58 && b <= 0x5a) ||
                                  b == 0x78 || b == 0x79)) {
                if (d_.rex_w || d_.vvvv || ((b == 0x19 || b == 0x1a || b == 0x5a) && vl != 256))
                    invalid = true;
                memory_only = b == 0x1a || b == 0x5a;
                rm_bits = (b >= 0x78 ? 8u : 32u) << (b & 3);
            } else if ((b >= 0x20 && b <= 0x25) || (b >= 0x30 && b <= 0x35)) {
                constexpr unsigned expansion[]{2, 4, 8, 2, 4, 2};
                rm_bits = vl / expansion[b & 7];
            } else fail();
        } else if (map == 3 && packed) {
            immediate = true;
            if (d_.vex && (b < 2 || b == 4 || b == 5)) {
                if (d_.vvvv || (b < 2 ? !d_.rex_w || vl != 256 : d_.rex_w))
                    invalid = true;
            } else if (d_.vex && (b == 6 || b == 0x46)) {
                if (d_.rex_w || vl != 256) invalid = true;
            } else if ((b >= 0x0c && b <= 0x0e) || (d_.vex && (b == 2 || (b >= 0x4a && b <= 0x4c)))) {
                if (d_.vex && d_.rex_w && (b == 2 || b >= 0x4a)) invalid = true;
            } else if (b >= 0x60 && b <= 0x63) {
                if (d_.vex && (d_.vvvv || vl != 128)) invalid = true;
            } else if (b >= 0x14 && b <= 0x17) {
                to_rm = rm_gpr = true;
                memory_bits = b == 0x16 ? integer : b == 0x17 ? 32 : 8u << (b - 0x14);
                rm_bits = std::max(memory_bits, 32u);
            } else if (d_.vex && (b == 0x18 || b == 0x19 || b == 0x38 || b == 0x39)) {
                if (vl != 256 || d_.rex_w || ((b & 1) && d_.vvvv)) invalid = true;
                to_rm = b & 1;
                rm_bits = 128;
            } else if (d_.vex && b == 0x1d) { // VCVTPS2PH
                to_rm = true;
                rm_bits = vl / 2;
                invalid = d_.rex_w || d_.vvvv;
            } else if (b == 0x21) {
                memory_bits = 32; // INSERTPS selects a full register lane or an m32
            } else if (b >= 0x40 && b <= 0x42) {
                // DPPS/DPPD and MPSADBW consume full vector sources.
            } else if (b == 0x20 || b == 0x22) {
                rm_gpr = true;
                rm_bits = b == 0x20 ? 32 : integer;
                memory_bits = b == 0x20 ? 8 : integer;
            } else if (b == 0x0a || b == 0x0b) {
                rm_bits = b == 0x0a ? 32 : 64;
            } else if (b != 8 && b != 9 && b != 0x0f) fail();
        } else fail();

        auto m = modrm(rm_bits, reg_bits);
        // The ModR/M class is architectural for both legacy and VEX
        // encodings. Consume the immediate without reading a data operand.
        if (invalid || (m.rm.kind == Kind::Mem ? register_only : memory_only)) {
            if (immediate) byte();
            return set(Op::Ud2);
        }
        // A scalar LIG encoding merges into XMM, never into 256 bits.
        const bool scalar_fp = scalar && (b == 0x10 || b == 0x11 || b == 0x2a ||
            b == 0x2c || b == 0x2d || b == 0x51 || b == 0x58 || b == 0x59 ||
            b == 0x5a || (b >= 0x5c && b <= 0x5f) || b == 0xc2);
        if (d_.vex && ((map == 1 && (scalar_fp || b == 0x2e || b == 0x2f)) ||
                       (map == 3 && (b == 0x0a || b == 0x0b))))
            d_.vector_bits = 128;
        if (map == 2 && (b == 0x0e || b == 0x0f || b == 0x17 || b == 0x2a || b == 0x41)) {
            if ((b == 0x41 && vl != 128) || (d_.vex && d_.vvvv)) return set(Op::Ud2);
        }
        if (map == 3 && (b == 0x21 || b == 0x41) && vl != 128) {
            byte(); // consume imm8
            return set(Op::Ud2);
        }
        if (!reg_gpr) m.reg.kind = Kind::Xmm;
        if (m.rm.kind == Kind::Mem) {
            if (memory_bits) m.rm.width = memory_bits;
        } else {
            if (!rm_gpr) m.rm.kind = Kind::Xmm;
        }
        if (group) {
            d_.cc = m.group;
            if (m.group != 2 && m.group != 6 && !(b != 0x73 && m.group == 4) &&
                    !(b == 0x73 && (m.group == 3 || m.group == 7))) {
                byte(); // consume imm8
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
            // SLDT/STR are blocked by guest CR4.UMIP. LLDT/LTR require
            // CPL0 independently. No host descriptor state is involved.
            if (m.group <= 3) return set(Op::Privileged);
            if (m.group == 4 || m.group == 5) return set(m.group == 4 ? Op::Verr : Op::Verw,{},m.rm);
            return set(Op::Ud2);
        }
        case 0x01: {
            const auto modrm_offset = offset_;
            const auto m = modrm(16);
            // Decode all addressing bytes before checking privilege.
            // SGDT/SIDT/SMSW are blocked by UMIP, LGDT/LIDT/LMSW/INVLPG
            // always require CPL0. Register forms have separate encodings.
            if (m.group == 4 || m.group == 6 ||
                (m.rm.kind == Kind::Mem && (m.group <= 3 || m.group == 7)))
                return set(Op::Privileged);
            switch (bytes_[modrm_offset]) {
            case 0xd0: return x87_op(x87::Action::ReadXcr);
            case 0xd1: return x87_op(x87::Action::WriteXcr);
            case 0xf8: return set(Op::Privileged); // SWAPGS
            case 0xf9: return set(Op::Rdtscp);
            default: fail();
            }
        }
        case 0x02: case 0x03: {
            const auto m = modrm(16,w);
            return set(b == 0x02 ? Op::Lar : Op::Lsl,m.reg,m.rm);
        }
        case 0x33: // RDPMC, guest CR4.PCE=0
        case 0x06: case 0x08: case 0x09: // CLTS, INVD, WBINVD
        case 0x30: case 0x32: return set(Op::Privileged); // WRMSR, RDMSR
        case 0x20: case 0x21: case 0x22: case 0x23: {
            // MOV to/from CRn and DRn always names a GPR. ModR/M.mod
            // is ignored, even when it would normally introduce a SIB.
            const auto number = ((byte() >> 3) & 7) | ((rex_ & 4) << 1);
            const bool valid = (b & 1) ? number < 8 : ((0x11d >> number) & 1); // CR0,2,3,4,8
            return set(valid ? Op::Privileged : Op::Ud2);
        }
        // UD0/UD1 decode a ModR/M operand without referencing memory.
        case 0xff: case 0xb9: modrm(w); return set(Op::Ud2);
        case 0x0b: return set(Op::Ud2);
        case 0x0d: {
            // PREFETCH, PREFETCHW and PREFETCHWT1 are nonfaulting hints.
            // Decode all addressing bytes without touching the guest VA.
            const auto m = modrm(8);
            if (m.rm.kind != Kind::Mem || m.group > 2) fail();
            return set(Op::Nop);
        }
        // 0F 1E is hint-NOP space. ENDBR64/32 and, with CET shadow stacks
        // disabled, RDSSPD/RDSSPQ and the other CET forms leave all state
        // unchanged, so software probing for shadow stacks reads zero.
        case 0x18: case 0x1e: case 0x1f: modrm(w); return set(Op::Nop);
        case 0x31: return set(Op::Rdtsc);
        case 0x38: case 0x3a: {
            d_.simd_map = b == 0x38 ? 2 : 3;
            const auto opcode = byte();
            if (b == 0x38 && d_.rep == 0xf2 && (opcode == 0xf0 || opcode == 0xf1)) {
                // A 66 prefix selects a word source only. CRC32 always
                // writes a zero-extended dword, including the REX.W form.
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
            return set(Op::Mov,m.rm,m.reg); // MOVNTI, normal write to coherent guest RAM
        }
        case 0xc7: {
            auto m = modrm(rex_ & 8 ? 128 : 64);
            if (d_.rep == 0xf3 && m.group == 7) {
                // In long mode RDPID writes a full GPR even with a 66h prefix.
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

} // namespace

Decoded decode(const Memory& memory, std::uint64_t rip) {
    // Let Clang copy the defaults (including no_reg and the SIMD fields)
    // with paired vector loads/stores instead of many small scalar stores.
    static constexpr Decoded initial{};
    Decoded result = initial;
    Decoder(memory, rip, result).run();
    return result;
}

} // namespace transmute::win64
