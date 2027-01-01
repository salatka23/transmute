#include "win64/jit/loop.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/calls.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>

namespace transmute::win64::jit {
namespace {

// N, Z and V correspond directly. x86 unsigned comparisons need inverted
// carry from a subtraction. Leave parity and other carry cases to blocks.
std::optional<unsigned> branch_condition(Op producer, unsigned cc) {
    if (cc >= 16 || cc / 2 == 5) return {};
    if ((cc / 2 == 1 || cc / 2 == 3) && producer != Op::Cmp && producer != Op::Sub)
        return {};
    constexpr unsigned codes[]{6,7,3,2,0,1,9,8,4,5,0,0,11,10,13,12};
    return codes[cc];
}

// Register-only, single-entry loops can keep the entire live state in host
// registers. They cannot fault and consume flags only on the last branch.
// At exit reconstruct the last arithmetic flags, plus the preceding CF
// producer if the loop ends in INC or DEC. All other flag updates are dead.
class Loop : public a64::Code {
    using Block = std::span<const Decoded>;
    Block body;
    const Decoded& jump;
    std::array<U,16> regs{};
    std::array<Va,4> constants{};
    unsigned next = 2, constant_count = 0;
    const Decoded* carry{};
    LoopRead* window{};
    const CallRegion* calls{};
    const Decoded* indexed{};
    unsigned read_bytes{};
    U latch_l{}, latch_r{}, latch_result{};
    static constexpr U count = 23, total = 24;
    static constexpr U prior_cf = 15;

    static bool partial(Op op) { return op == Op::Inc || op == Op::Dec; }
    static bool shift(Op op) {
        return op == Op::Shl || op == Op::Shr || op == Op::Sar || op == Op::Rol || op == Op::Ror;
    }
    static bool full(Op op) {
        return op == Op::Add || op == Op::Sub || op == Op::Cmp || op == Op::And || op == Op::Or ||
               op == Op::Xor || op == Op::Test;
    }
    // XMM0..15 live in the caller-saved v16..31 bank. Commit upper-lane
    // clearing for VEX.128 only after all guards have succeeded.
    unsigned vector_inputs{}, vector_outputs{}, upper_zero{};
    const Decoded* floating{};
    static bool vector_copy(const Decoded& d) {
        switch (d.variant) {
        case 0x666f: case 0x667f: case 0xf36f: case 0xf37f:
        case 0x0028: case 0x0029: case 0x6628: case 0x6629:
        case 0x0010: case 0x0011: case 0x6610: case 0x6611: return true;
        default: return false;
        }
    }
    static bool vector_shift(const Decoded& d) {
        return d.variant >= 0x6671 && d.variant <= 0x6673 &&
               (d.cc == 2 || d.cc == 4 || d.cc == 6);
    }
    static U vector_binary(const Decoded& d) {
        const U size = (d.variant & 3u) << 22;
        switch (d.variant) {
        case 0x66db: case 0x0054: case 0x6654: return 0x4e201c00; // AND
        case 0x66eb: case 0x0056: case 0x6656: return 0x4ea01c00; // ORR
        case 0x66ef: case 0x0057: case 0x6657: return 0x6e201c00; // EOR
        case 0x66fc: case 0x66fd: case 0x66fe: return 0x4e208400 | size;
        case 0x66d4: return 0x4ee08400;
        case 0x66f8: case 0x66f9: case 0x66fa: case 0x66fb: return 0x6e208400 | size;
        default: return 0;
        }
    }
    bool fixed_base(unsigned base) const {
        return std::none_of(body.begin(),body.end(),[base](const auto& other) {
            return other.dst.kind == Kind::Reg && other.dst.reg == base &&
                   other.op != Op::Test && other.op != Op::Cmp;
        });
    }
    bool plan_vector_read(const Decoded& d) {
        if (!window || indexed || &d-body.data() < 2 || d.src.width != 128) return false;
        const auto& m = d.src.mem;
        if (m.addr32 || m.segmented() || m.rip_relative || m.base == no_reg ||
            m.index == no_reg || m.scale != 1 || !fixed_base(m.base)) return false;
        // A byte zero-extension followed immediately by a 4-bit shift
        // selects one of 256 complete 16-byte vectors in the pinned page.
        const auto& mask = *(&d-2);
        const auto& scale = *(&d-1);
        if (mask.op != Op::Movzx || mask.src.width != 8 || mask.dst.reg != m.index ||
            scale.op != Op::Shl || scale.dst.reg != m.index || scale.dst.width != 32 ||
            scale.src.kind != Kind::Imm || scale.src.imm != 4) return false;
        indexed = &d;
        read_bytes = page_size;
        return true;
    }
    bool plan_vector(const Decoded& d) {
        if (floating || d.lock || d.vector_bits != 128 || d.dst.kind != Kind::Xmm) return false;
        if (d.vex) {
            const bool add = d.simd_map == 1 && d.variant == 0x0058;
            const bool fma = d.simd_map == 2 && d.variant == 0x66b8 && !d.rex_w;
            if (add || fma) {
                // One accumulating operation. A quiet NaN must propagate
                // all the way to exit so the guard can detect it.
                if (!window || vector_outputs || (add && d.dst.reg != d.vvvv &&
                    (d.src.kind != Kind::Xmm || d.src.reg != d.dst.reg))) return false;
                floating = &d;
                if (fma) vector_inputs |= 1u << d.dst.reg;
            } else if (d.simd_map != 1 || !vector_binary(d)) return false;
            if (d.src.kind == Kind::Mem) {
                if (!plan_vector_read(d)) return false;
            } else if (d.src.kind != Kind::Xmm) return false;
            vector_inputs |= 1u << d.vvvv;
            upper_zero |= 1u << d.dst.reg;
        } else {
            if (d.simd_map != 1 || d.src.kind != Kind::Xmm ||
                !(vector_copy(d) || vector_shift(d) || vector_binary(d))) return false;
            if (vector_binary(d)) vector_inputs |= 1u << d.dst.reg;
        }
        if (d.src.kind == Kind::Xmm) vector_inputs |= 1u << d.src.reg;
        vector_outputs |= 1u << d.dst.reg;
        return true;
    }
    void packed(const Decoded& d, U source) {
        const U dst = d.dst.reg + 16;
        if (auto op = vector_binary(d)) {
            const U left = d.vex ? 16 + d.vvvv : dst;
            emit(op | (source << 16) | (left << 5) | dst);
        } else if (&d == floating) {
            const U op = d.simd_map == 1 ? 0x4e20d400 : 0x4e20cc00; // FADD / FMLA .4S
            emit(op | (source << 16) | ((16 + d.vvvv) << 5) | dst);
        } else if (vector_copy(d) || !d.aux.imm) {
            if (source != dst) emit(0x4ea01c00 | (source << 16) | (source << 5) | dst);
        } else {
            const U bits = 16u << (d.variant - 0x6671), amount = static_cast<U>(d.aux.imm);
            if (amount >= bits && d.cc != 4) {
                emit(0x6f00e400 | dst); // MOVI .2D, #0
                return;
            }
            const U op = d.cc == 6 ? 0x4f005400 : d.cc == 4 ? 0x4f000400 : 0x6f000400;
            const U immediate = d.cc == 6 ? bits + amount : 2*bits - std::min(amount,bits);
            emit(op | (immediate << 16) | (source << 5) | dst);
        }
    }

    U constant(Va value) {
        if (!value) return zr;
        for (U i = 0; i < constant_count; ++i) if (constants[i] == value) return 19 + i;
        if (constant_count == constants.size()) return 0;
        constants[constant_count++] = value;
        return 18 + constant_count;
    }
    U operand(const Operand& o) {
        if (o.kind == Kind::Imm) return constant(o.imm);
        if (o.kind != Kind::Reg || o.width < 32 || o.high) return 0;
        if (!regs[o.reg]) regs[o.reg] = next++;
        return regs[o.reg];
    }

    U address_reg(U reg) {
        if (reg == no_reg) return 0;
        if (!regs[reg]) regs[reg] = next++;
        return regs[reg];
    }

    static const Operand& memory_operand(const Decoded& d) {
        return d.dst.kind == Kind::Mem ? d.dst : d.src;
    }

    bool plan_read(const Decoded& d) {
        if (!window || indexed || d.aux.kind != Kind::None) return false;
        const auto& source = memory_operand(d);
        if (d.op == Op::Movzx) {
            if (d.src.width != 8 && d.src.width != 16) return false;
        } else if ((d.op != Op::Mov && !full(d.op)) || (source.width != 32 && source.width != 64) ||
                   source.width != d.dst.width) return false;
        const auto& m = source.mem;
        const unsigned bytes = source.width / 8;
        if (m.addr32 || m.segmented() || m.rip_relative || m.base == no_reg ||
            m.index == no_reg || (m.scale != 1 && m.scale != bytes) || !fixed_base(m.base)) return false;
        // Only the most recent definition counts. Independent instructions
        // can separate the bound from its use. Include the entire last load
        // even for overlapping, byte-stride dword/qword reads.
        for (auto p = &d; p != body.data();) {
            const auto& def = *--p;
            if (def.dst.kind != Kind::Reg || def.dst.reg != m.index ||
                def.op == Op::Cmp || def.op == Op::Test) continue;
            Va limit;
            if (def.op == Op::And && def.src.kind == Kind::Imm) limit = def.src.imm;
            else if (def.op == Op::Movzx && def.src.width == 8) limit = 255;
            else return false;
            if (def.dst.width < 32 || limit > (page_size-bytes)/m.scale) return false;
            read_bytes = static_cast<unsigned>(limit*m.scale + bytes);
            indexed = &d;
            return true;
        }
        return false;
    }

    bool plan() {
        const auto& last = body.back();
        if ((!full(last.op) && !partial(last.op)) || !branch_condition(last.op,jump.cc)) return false;
        if (calls && !branch_condition(body[calls->fall-1].op,calls->condition)) return false;
        for (const auto& d : body) {
            if (d.op == Op::Nop) continue;
            if (d.op == Op::Simd) {
                if (!plan_vector(d)) return false;
                continue;
            }
            if (d.lock) return false;
            if (d.dst.kind == Kind::Mem) {
                if ((d.op != Op::Test && d.op != Op::Cmp) || !operand(d.src) || !plan_read(d)) return false;
            } else if (d.dst.kind != Kind::Reg || !operand(d.dst)) return false;
            else if (d.op == Op::Lea) {
                const auto& m = d.src.mem;
                if (m.addr32 || m.segmented() || m.rip_relative || m.disp < -4095 || m.disp > 4095 ||
                    !address_reg(m.base)) return false;
                address_reg(m.index);
            } else if (d.src.kind == Kind::Mem) {
                if (!plan_read(d)) return false;
            } else if (d.op == Op::Movzx) {
                if (d.src.kind != Kind::Reg || d.src.high || (d.src.width != 8 && d.src.width != 16) ||
                    !address_reg(d.src.reg)) return false;
            } else if (partial(d.op)) {
                continue;
            } else if (shift(d.op)) {
                if (d.src.kind != Kind::Imm) return false;
            } else {
                if (!full(d.op) && d.op != Op::Mov && d.op != Op::Imul) return false;
                if (!operand(d.src) || (d.aux.kind != Kind::None && !operand(d.aux))) return false;
            }
            if (&d != &last && partial(last.op) && (full(d.op) || d.op == Op::Imul ||
                (shift(d.op) && (d.src.imm & (d.dst.width - 1))))) carry = &d;
        }
        if (next > 14 || (floating && (carry || calls))) return false;
        // An INC/DEC latch preserves CF. Both call paths must see the
        // same producer, before the split or in the common suffix.
        if (calls && carry && carry >= body.data()+calls->fall && carry < body.data()+calls->join)
            return false;
        if (window) {
            if (!indexed && !floating) return false;
            *window = {};
            window->floating = floating != nullptr;
            if (indexed) {
                const auto& m = memory_operand(*indexed).mem;
                window->base = m.base;
                window->displacement = m.disp;
                window->bytes = read_bytes;
            }
        }
        return true;
    }

    void immediate_shift(const Decoded& d, U rd, U source) {
        const U width = d.dst.width, n = d.src.imm & (width-1);
        const bool wide = width == 64;
        if (d.op == Op::Rol || d.op == Op::Ror) {
            const U ror = d.op == Op::Ror ? n : (width-n) % width;
            extr(rd,source,source,ror,wide);
        } else {
            const bool left = d.op == Op::Shl;
            const U lsb = left ? (width-n) % width : n, msb = left ? width-1-n : width-1;
            const U op = d.op == Op::Sar ? 0x13000000 : 0x53000000;
            emit(op | (wide ? 0x80400000 : 0) | (lsb<<16) | (msb<<10) | (source<<5) | rd);
        }
    }

    void instruction(const Decoded& d, bool predicate = false) {
        if (d.op == Op::Nop) return;
        if (d.op == Op::Simd) {
            if (&d != indexed) return packed(d,16 + d.src.reg);
            emit(0x3ce06800 | (regs[d.src.mem.index]<<16) | (28<<5)); // LDR Q0,[X28,Xindex]
            return packed(d,0);
        }
        const bool last = &d == &body.back(), wide = d.dst.width == 64;
        const bool save_cf = &d == carry;
        const bool update_nzcv = last || predicate || save_cf;
        const U dest = d.dst.kind == Kind::Mem ? 17 : operand(d.dst);
        const U a = d.aux.kind != Kind::None ? operand(d.src) : dest;
        if (d.op == Op::Lea) {
            const auto& m = d.src.mem;
            U base = regs[m.base];
            if (m.index != no_reg) {
                add(dest,base,regs[m.index],std::countr_zero(unsigned(m.scale)),wide);
                if (!m.disp) return;
                base = dest;
            }
            if (m.disp < 0) sub_imm(dest,base,static_cast<U>(-m.disp),wide);
            else add_imm(dest,base,static_cast<U>(m.disp),wide);
            return;
        }
        if (&d == indexed) {
            const auto& source = memory_operand(d);
            const auto index = regs[source.mem.index];
            const U size = std::countr_zero(unsigned(source.width / 8));
            const U scale = source.mem.scale == 1 ? 0 : 1u << 12;
            const bool copy = d.op == Op::Mov || d.op == Op::Movzx;
            // LDR[B/H] Wd or LDR Xd,[X28,Xindex{,LSL #size}]
            emit(0x38606800 | (size << 30) | scale | (index<<16) | (28<<5) | (copy ? dest : 17));
            if (copy) return;
        }
        if (d.op == Op::Movzx) return extract(dest,regs[d.src.reg],d.src.width);
        const U b = d.src.kind == Kind::Mem ? 17 : partial(d.op) || shift(d.op) ? zr :
                    operand(d.aux.kind != Kind::None ? d.aux : d.src);
        const U output = d.op == Op::Cmp || d.op == Op::Test ? 16u : dest;
        if (last) {
            // The input registers of a compare survive the back edge. For
            // arithmetic reconstruct the old destination at exit, unless
            // both inputs were overwritten by the same instruction.
            latch_l = a;
            latch_r = b;
            latch_result = output;
            if ((d.op == Op::Add || d.op == Op::Sub) && a == b) {
                mov(14,a,wide);
                latch_l = latch_r = 14;
            }
        } else if (save_cf && shift(d.op)) {
            const U n = d.src.imm & (d.dst.width - 1);
            extract(prior_cf,a,1,d.op == Op::Shl || d.op == Op::Rol ? d.dst.width-n : n-1);
        }
        switch (d.op) {
        case Op::Mov: mov(dest, b, wide); break;
        case Op::Inc: add_imm(output,a,1,wide,last); break;
        case Op::Dec: sub_imm(output,a,1,wide,last); break;
        case Op::Add: rr(update_nzcv ? 0x2b000000 : 0x0b000000,output,a,b,wide); break;
        case Op::Sub: case Op::Cmp:
            rr(update_nzcv ? 0x6b000000 : 0x4b000000,output,a,b,wide); break;
        case Op::Imul:
            if (!save_cf) return rr(0x1b007c00,output,a,b,wide);
            if (wide) {
                rr(0x1b407c00,prior_cf,a,b); // SMULH before overwriting either input
                rr(0x1b007c00,output,a,b);
                rr(0x6b800000 | (63 << 10),zr,prior_cf,output);
            } else {
                rr(0x1b207c00,prior_cf,a,b); // SMULL
                mov(output,prior_cf,false);
                cmp_extended(prior_cf,prior_cf,32,true);
            }
            return cset(prior_cf,1);
        case Op::Test: case Op::And: rr(update_nzcv ? 0x6a000000 : 0x0a000000,output,a,b,wide); break;
        case Op::Or: case Op::Xor:
            rr(d.op == Op::Or ? 0x2a000000 : 0x4a000000,output,a,b,wide);
            if (last) rr(0x6a000000,zr,output,output,wide);
            break;
        default: immediate_shift(d,dest,dest); break;
        }
        if (save_cf) {
            if (d.op == Op::Add) cset(prior_cf,2); // HS
            else if (d.op == Op::Sub || d.op == Op::Cmp) cset(prior_cf,3); // LO
        }
    }

    // Called only on loop exit. Preserve NZCV until RIP has been selected.
    void latch_operands() {
        const auto& last = body.back();
        const bool wide = last.dst.width == 64;
        // Only a non-unit arithmetic operation needs the original
        // operands for the carry out of bit 3.
        if (last.op != Op::Add && last.op != Op::Sub && last.op != Op::Cmp)
            return mov(21,latch_result);
        // Read a constant in x19..22 before overwriting it.
        mov(20,latch_r,wide);
        mov(21,latch_result);
        if (last.op == Op::Add && latch_l != latch_r) rr(0x4b000000,19,21,20,wide);
        else if (last.op == Op::Sub && latch_l != latch_r) add(19,21,20,0,wide);
        else mov(19,latch_l,wide);
    }

    // Fuse only adjacent producers with one overwritten intermediate and
    // dead flags. Never fold away a separately visible architectural result.
    std::size_t fuse(std::size_t i, std::size_t end) {
        const auto& a = body[i];
        if (i+1 >= end || i+2 >= body.size() || carry == &a || &a == indexed || &body[i+1] == indexed) return 0;
        const auto& b = body[i+1];
        if (&b == carry || a.dst.width != b.dst.width || a.dst.reg != b.dst.reg) return 0;
        if (a.op == Op::Simd && b.op == Op::Simd && vector_copy(a) && vector_shift(b)) {
            packed(b,16 + a.src.reg);
            return 2;
        }
        const bool wide = a.dst.width == 64;
        if (a.op == Op::Movzx && a.src.width == 8 && b.op == Op::Shl && b.src.imm == 4) {
            emit(0x531c1c00 | (regs[a.src.reg]<<5) | regs[a.dst.reg]); // UBFIZ Wd,Wn,#4,#8
            return 2;
        }
        if (a.op == Op::Mov && b.op == Op::And && b.src.kind == Kind::Imm) {
            rr(0x0a000000,operand(a.dst),operand(a.src),operand(b.src),wide);
            return 2;
        }
        if (a.op == Op::Mov && (b.op == Op::Rol || b.op == Op::Ror)) {
            immediate_shift(b,operand(a.dst),operand(a.src));
            return 2;
        }
        if (a.op == Op::Imul && b.op == Op::Add &&
            (b.src.kind != Kind::Reg || b.src.reg != a.dst.reg)) {
            const auto arg1 = operand(a.aux.kind == Kind::None ? a.dst : a.src);
            const auto arg2 = operand(a.aux.kind == Kind::None ? a.src : a.aux);
            rr(0x1b000000 | (operand(b.src)<<10),operand(a.dst),arg1,arg2,wide);
            return 2;
        }
        if (i+2 >= end || i+3 >= body.size() || a.op != Op::Mov || b.op != Op::Shr) return 0;
        const auto& c = body[i+2];
        if (&c == indexed || &c == carry || c.op != Op::Xor || c.dst.reg != a.dst.reg || c.dst.width != a.dst.width ||
            (c.src.kind == Kind::Reg && c.src.reg == a.dst.reg)) return 0;
        const U shift = b.src.imm & (a.dst.width - 1);
        rr(0x4a400000 | (shift<<10),operand(c.dst),operand(c.src),operand(a.src),wide);
        return 3;
    }

    void sequence(std::size_t start, std::size_t end) {
        for (auto i=start; i<end;) {
            if (auto n = fuse(i,end)) i += n;
            else instruction(body[i++]);
        }
    }

    void alternatives() {
        // There are no flag consumers other than the two branches. Keep
        // NZCV live across the first decision and reconstruct guest flags
        // only after the final CMP or TEST at the common loop latch.
        sequence(0,calls->fall-1);
        instruction(body[calls->fall-1],true);
        const auto taken = mark();
        emit(0x54000000 | *branch_condition(body[calls->fall-1].op,calls->condition));
        std::size_t join{};
        for (unsigned side=0; side<2; ++side) {
            if (side) fix19(taken,mark());
            // Only a proven non-executable RW slot can reach this entry.
            // No other guest operation can examine RSP or touch memory.
            if (calls->return_pc[side]) store(25+side,28,0);
            sequence(side ? calls->taken : calls->fall,side ? calls->join : calls->taken);
            offset(total,total,calls->cost[side]);
            if (!side) { join=mark(); emit(0x5400000e); } // b.al join
        }
        fix19(join,mark());
        sequence(calls->join,body.size());
    }

    void begin_fp() {
        // x25..27 are free when there is no call.
        // FZ is a *detector* here. A flushed input sets IDC and a tiny
        // result sets UFC. Neither is allowed to commit, even if masked.
        emit(0xd53b4419); // MRS X25,FPCR
        emit(0xd53b443a); // MRS X26,FPSR
        imm(27,1u<<24);   // nearest, FZ, exceptions disabled
        emit(0xd51b441b); // MSR FPCR,X27
        emit(0xd51b443f); // MSR FPSR,XZR
    }
    std::array<std::size_t,2> end_fp() {
        // Preserve NZCV from the loop branch. Quiet NaN propagation may
        // differ between ISAs without setting IOC. Require all lanes to
        // be ordered; even a NaN introduced on an earlier iteration must
        // reach this check because the only vector op is an accumulator.
        const U acc = 16 + floating->dst.reg;
        emit(0x4e20e400 | (acc<<16) | (acc<<5)); // FCMEQ V0.4S,Vacc.4S,Vacc.4S
        emit(0x6eb1a800); // UMINV S0,V0.4S
        emit(0x1e260011); // FMOV W17,S0
        emit(0xd53b443b); // MRS X27,FPSR
        emit(0xd51b4419); // MSR FPCR,X25
        emit(0xd51b443a); // MSR FPSR,X26
        const auto unordered = mark();
        emit(0x34000011); // CBZ W17,retry
        emit(0x121b7b71); // BIC W17,W27,#16 (allow masked IXC only)
        const auto exception = mark();
        emit(0x35000011); // CBNZ W17,retry
        mem(0xb9400000,17,0,offsetof(Cpu,mxcsr),4);
        emit(0x2a1b0631); // ORR W17,W17,W27,LSL #1 (IXC -> PE)
        mem(0xb9000000,17,0,offsetof(Cpu,mxcsr),4);
        return {unordered,exception};
    }
    // This is a leaf even on the last iteration. The highest pairs are
    // needed only by the optional pinned window, call slot or FP state.
    bool saved_pair(U n) const {
        return n < 25 || (n == 25 ? calls || floating : indexed || calls || floating);
    }
    void restore_and_return() {
        for (U n=21; n<=27; n+=2)
            if (saved_pair(n)) ldp(n,n+1,31,static_cast<int>(8*(n-19)));
        ldp_post(19,20,31,80);
        ret();
    }

    void materialize() {
        const auto op = body.back().op;
        const bool subtract = op == Op::Sub || op == Op::Cmp || op == Op::Dec;
        std::optional<U> cf;
        if (partial(op)) {
            cf = 9; // incoming RFLAGS
            if (carry) {
                const auto p = carry->op;
                cf = p == Op::And || p == Op::Or || p == Op::Xor || p == Op::Test ? zr : prior_cf;
            }
        }
        emit_status_bits(*this,0,1,21,subtract,partial(op),cf);
        if (op == Op::Add || op == Op::Sub || op == Op::Cmp) {
            rr(0x4a000000,17,19,20,false);
            rr(0x4a000000,17,17,21,false);
            and_imm(17,17,16);
            rr(0x2a000000,9,9,17);
        }
        static_assert(offsetof(Cpu,rflags) == offsetof(Cpu,rip) + 8);
        stp(2,9,0,offsetof(Cpu,rip));
    }

public:
    explicit Loop(Block block, LoopRead* read = nullptr, const CallRegion* branch = nullptr)
        : body(block.first(block.size()-1)), jump(block.back()), window(read), calls(branch) {}
    std::vector<U> compile() {
        if (!plan()) return {};
        stp_pre(19,20,31,-80);
        for (U n=21; n<=27; n+=2)
            if (saved_pair(n)) stp(n,n+1,31,static_cast<int>(8*(n-19)));
        for (U i=0; i<regs.size(); ++i) if (regs[i]) load(regs[i],0,i*8);
        for (U i=0; i<16; ++i) if (vector_inputs & (1u<<i))
            mem(0x3dc00000,16+i,0,offsetof(Cpu,xmm)+16*i,16);
        for (U i=0; i<constant_count; ++i) imm(19+i,constants[i]);
        if (indexed) load(28,1,offsetof(Frame,read_window));
        if (calls) {
            for (unsigned i=0; i<2; ++i)
                if (calls->return_pc[i]) imm(25+i,calls->return_pc[i]);
            load(28,1,offsetof(Frame,call_slot));
            load(count,1,offsetof(Frame,budget));
            mov(total,zr);
        } else {
            load(total,1,offsetof(Frame,budget));
            mov(count,total);
        }
        if (floating) begin_fp();
        const auto head = mark();
        if (calls) alternatives();
        else sequence(0,body.size());
        offset(count,count,-1);
        emit(0xb4000040 | count); // cbz count, exit (preserves NZCV)
        const U cc = *branch_condition(body.back().op,jump.cc);
        emit(0x54000000 | cc);
        fix19(mark()-1,head);
        latch_operands();
        std::array<std::size_t,2> retry{};
        if (floating) retry = end_fp();
        for (U i=0; i<regs.size(); ++i) if (regs[i]) store(regs[i],0,i*8);
        for (U i=0; i<16; ++i) if (vector_outputs & (1u<<i))
            mem(0x3d800000,16+i,0,offsetof(Cpu,xmm)+16*i,16);
        if (upper_zero) {
            emit(0x6f00e400); // MOVI V0.2D,#0
            for (U i=0; i<16; ++i) if (upper_zero & (1u<<i))
                mem(0x3d800000,0,0,offsetof(Cpu,ymm_hi)+16*i,16);
        }
        imm(2,jump.dst.imm);
        imm(3,jump.next);
        emit(0x9a830040 | (cc<<12) | 2); // csel x2,x2,x3,cc
        materialize();
        if (!calls) {
            rr(0x4b000000,total,total,count);
            imm(2,body.size()+1);
            rr(0x1b007c00,total,total,2);
        }
        mov(0,total);
        restore_and_return();
        if (floating) {
            for (auto branch : retry) fix19(branch,mark());
            mov(0,zr); // no architectural changes, retire zero instructions
            restore_and_return();
        }
        return std::move(words);
    }
};
} // namespace

std::vector<std::uint32_t> lower_call_loop(const Memory& memory, std::span<const Decoded> head,
                                           unsigned& maximum_cost) {
    auto region = analyze_calls(memory,head);
    if (!region) return {};
    auto words = Loop(region->code,nullptr,&*region).compile();
    if (!words.empty()) maximum_cost = std::max(region->cost[0],region->cost[1]);
    return words;
}

std::vector<std::uint32_t> lower_indexed_loop(std::span<const Decoded> block, LoopRead& read) {
    if (block.size() < 3) return {};
    const auto& j = block.back();
    if (j.op != Op::Jcc ||
        j.dst.kind != Kind::Imm || j.dst.imm != block.front().rip) return {};
    return Loop(block,&read).compile();
}

std::vector<std::uint32_t> lower_loop(std::span<const Decoded> block) {
    if (block.size() < 2) return {};
    const auto& j = block.back();
    if (j.op != Op::Jcc ||
        j.dst.kind != Kind::Imm || j.dst.imm != block.front().rip) return {};
    return Loop(block).compile();
}

} // namespace transmute::win64::jit
