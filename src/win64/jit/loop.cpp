#include "win64/jit/loop.hpp"
#include "win64/jit/a64.hpp"

#include <array>
#include <optional>

namespace transmute::win64::jit {
namespace {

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
    static constexpr U count = 23, total = 24;
    static constexpr U prior_l = 25, prior_r = 26, prior_result = 27;

    static bool partial(Op op) { return op == Op::Inc || op == Op::Dec; }
    static bool shift(Op op) {
        return op == Op::Shl || op == Op::Shr || op == Op::Sar || op == Op::Rol || op == Op::Ror;
    }
    static bool full(Op op) {
        return op == Op::Add || op == Op::Sub || op == Op::Cmp || op == Op::And || op == Op::Or ||
               op == Op::Xor || op == Op::Test;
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

    bool plan() {
        const auto& last = body.back();
        if (!full(last.op) && !partial(last.op)) return false;
        for (const auto& d : body) {
            if (d.op == Op::Nop) continue;
            if (d.lock || d.dst.kind != Kind::Reg || !operand(d.dst)) return false;
            if (partial(d.op)) {
                if (!constant(1)) return false;
            } else if (shift(d.op)) {
                if (d.src.kind != Kind::Imm) return false;
            } else {
                if (!full(d.op) && d.op != Op::Mov && d.op != Op::Imul) return false;
                if (!operand(d.src) || (d.aux.kind != Kind::None && !operand(d.aux))) return false;
            }
            if (&d != &last && partial(last.op) && (full(d.op) || d.op == Op::Imul ||
                (shift(d.op) && (d.src.imm & (d.dst.width - 1))))) carry = &d;
        }
        return next <= 14;
    }

    void immediate_shift(const Decoded& d, U rd) {
        const U width = d.dst.width, n = d.src.imm & (width-1);
        const bool wide = width == 64;
        if (d.op == Op::Rol || d.op == Op::Ror) {
            const U ror = d.op == Op::Ror ? n : (width-n) % width;
            emit((wide ? 0x93c00000 : 0x13800000) | (rd<<16) | (ror<<10) | (rd<<5) | rd);
        } else {
            const bool left = d.op == Op::Shl;
            const U lsb = left ? (width-n) % width : n, msb = left ? width-1-n : width-1;
            const U op = d.op == Op::Sar ? 0x13000000 : 0x53000000;
            emit(op | (wide ? 0x80400000 : 0) | (lsb<<16) | (msb<<10) | (rd<<5) | rd);
        }
    }

    void instruction(const Decoded& d) {
        if (d.op == Op::Nop) return;
        const bool last = &d == &body.back(), wide = d.dst.width == 64;
        const U dest = operand(d.dst), a = d.aux.kind != Kind::None ? operand(d.src) : dest;
        const U b = partial(d.op) ? constant(1) : shift(d.op) ? zr :
                    operand(d.aux.kind != Kind::None ? d.aux : d.src);
        const U output = d.op == Op::Cmp || d.op == Op::Test ? 16u : dest;
        if (last || &d == carry) {
            mov(last ? 14 : prior_l, a, wide);
            if (shift(d.op)) imm(prior_r, d.src.imm);
            else mov(last ? 15 : prior_r, b, wide);
        }
        switch (d.op) {
        case Op::Mov: mov(dest, b, wide); break;
        case Op::Add: case Op::Inc: rr(last ? 0x2b000000 : 0x0b000000, output,a,b,wide); break;
        case Op::Sub: case Op::Dec: case Op::Cmp:
            rr(last ? 0x6b000000 : 0x4b000000,output,a,b,wide); break;
        case Op::Imul: rr(0x1b007c00,output,a,b,wide); break;
        case Op::Test: case Op::And: rr(last ? 0x6a000000 : 0x0a000000,output,a,b,wide); break;
        case Op::Or: case Op::Xor:
            rr(d.op == Op::Or ? 0x2a000000 : 0x4a000000,output,a,b,wide);
            if (last) rr(0x6a000000,zr,output,output,wide);
            break;
        default: immediate_shift(d,dest); break;
        }
        if (&d == carry) mov(prior_result, output);
        if (last) mov(16, output);
    }

    // Fuse only adjacent producers with one overwritten intermediate and
    // dead flags. Never fold away a separately visible architectural result.
    std::size_t fuse(std::size_t i) {
        const auto& a = body[i];
        if (i+2 >= body.size() || carry == &a) return 0;
        const auto& b = body[i+1];
        if (&b == carry || a.dst.width != b.dst.width || a.dst.reg != b.dst.reg) return 0;
        const bool wide = a.dst.width == 64;
        if (a.op == Op::Imul && b.op == Op::Add &&
            (b.src.kind != Kind::Reg || b.src.reg != a.dst.reg)) {
            const auto arg1 = operand(a.aux.kind == Kind::None ? a.dst : a.src);
            const auto arg2 = operand(a.aux.kind == Kind::None ? a.src : a.aux);
            rr(0x1b000000 | (operand(b.src)<<10),operand(a.dst),arg1,arg2,wide);
            return 2;
        }
        if (i+3 >= body.size() || a.op != Op::Mov || b.op != Op::Shr) return 0;
        const auto& c = body[i+2];
        if (&c == carry || c.op != Op::Xor || c.dst.reg != a.dst.reg || c.dst.width != a.dst.width ||
            (c.src.kind == Kind::Reg && c.src.reg == a.dst.reg)) return 0;
        const U shift = b.src.imm & (a.dst.width - 1);
        rr(0x4a400000 | (shift<<10),operand(c.dst),operand(c.src),operand(a.src),wide);
        return 3;
    }

    void materialize(const Decoded& d, U a, U b, U result) {
        imm(1,(static_cast<U>(d.op)<<8) | d.dst.width);
        mov(2,a);
        mov(3,b);
        mov(4,result);
        load(16,23,offsetof(Frame,flags));
        call(16);
    }

public:
    explicit Loop(Block block) : body(block.first(block.size()-1)), jump(block.back()) {}
    std::vector<U> compile() {
        if (!plan()) return {};
        emit(0xa9ba7bfd); // stp x29,x30,[sp,#-96]!
        emit(0x910003fd);
        for (U n=19; n<=27; n+=2)
            emit(0xa9000000 | ((n-17)<<15) | ((n+1)<<10) | (31<<5) | n);
        for (U i=0; i<regs.size(); ++i) if (regs[i]) load(regs[i],0,i*8);
        for (U i=0; i<constant_count; ++i) imm(19+i,constants[i]);
        load(total,1,offsetof(Frame,budget));
        mov(count,total);
        const auto head = mark();
        for (std::size_t i=0; i<body.size();) {
            if (auto n = fuse(i)) i += n;
            else instruction(body[i++]);
        }
        offset(count,count,-1);
        emit(0xb4000040 | count); // cbz count, exit (preserves NZCV)
        const U cc = jump.cc-4; // EQ / NE
        emit(0x54000000 | cc);
        fix19(mark()-1,head);
        for (U i=0; i<regs.size(); ++i) if (regs[i]) store(regs[i],0,i*8);
        imm(2,jump.dst.imm);
        imm(3,jump.next);
        emit(0x9a830040 | (cc<<12) | 2); // csel x2,x2,x3,cc
        store(2,0,offsetof(Cpu,rip));
        rr(0x4b000000,total,total,count);
        imm(2,body.size()+1);
        rr(0x1b007c00,total,total,2);
        mov(19,14); mov(20,15); mov(21,16);
        mov(22,0); mov(23,1);
        load(0,22,offsetof(Cpu,rflags));
        if (carry) materialize(*carry,prior_l,prior_r,prior_result);
        materialize(body.back(),19,20,21);
        store(0,22,offsetof(Cpu,rflags));
        mov(0,total);
        for (U n=19; n<=27; n+=2)
            emit(0xa9400000 | ((n-17)<<15) | ((n+1)<<10) | (31<<5) | n);
        emit(0xa8c67bfd);
        ret();
        return std::move(words);
    }
};
} // namespace

std::vector<std::uint32_t> lower_loop(std::span<const Decoded> block) {
    const auto& j = block.back();
    if (block.size() < 2 || j.op != Op::Jcc || (j.cc != 4 && j.cc != 5) ||
        j.dst.kind != Kind::Imm || j.dst.imm != block.front().rip) return {};
    return Loop(block).compile();
}

} // namespace transmute::win64::jit
