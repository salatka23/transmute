#include "win64/jit/integer.hpp"

#include <bit>
#include <limits>

namespace transmute::win64::jit {

void IntegerCode::write_part(U index, U bits, U value) {
    if (bits < 32) {
        load(9,cpu,reg(index));
        insert(9,value,bits,0);
        store(9,cpu,reg(index));
    } else {
        if (bits == 32) mov(value,value,false);
        store(value,cpu,reg(index));
    }
}

void IntegerCode::write_pair(U bits) {
    if (bits == 8) {
        insert(result,aux,8,8);
        write_part(Rax,16,result);
    } else {
        write_part(Rax,bits,result);
        write_part(Rdx,bits,aux);
    }
}

void IntegerCode::scan(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool count = d.op == Op::Lzcnt || d.op == Op::Tzcnt;
    load(aux,cpu,flags_at);
    if (d.op == Op::Popcnt) {
        imm(10,~Va{0x8d5});
        rr(0x0a000000,aux,aux,10); // clear status
    }
    emit(0xf10002df); // CMP x22,#0
    emit(0x9a9f17e9); // CSET x9,EQ
    insert(aux,9,1,count ? 0 : 6);
    if (!count) store(aux,cpu,flags_at);
    const auto empty = mark();
    const bool scan_index = d.op == Op::Bsf || d.op == Op::Bsr;
    // On zero input, preserve the complete destination of BSF/BSR,
    // including the upper dword when the explicit operand is 32 bits.
    if (scan_index) emit(0xb4000000 | rhs); // CBZ
    switch (d.op) {
    case Op::Popcnt:
        emit(0x9e6702c0); // FMOV d0,x22
        emit(0x0e205800); // CNT v0.8B,v0.8B
        emit(0x0e31b800); // ADDV b0,v0.8B
        emit(0x0e013c17); // UMOV w23,v0.B[0]
        break;
    case Op::Lzcnt: case Op::Bsr:
        emit(0xdac012d7); // CLZ x23,x22
        if (d.op == Op::Bsr) {
            imm(10,63);
            rr(0x4b000000,result,10,result);
        } else if (bits < 64) offset(result,result,bits-64);
        break;
    case Op::Tzcnt: case Op::Bsf:
        if (bits < 64) {
            imm(10,Va{1} << bits);
            rr(0x2a000000,rhs,rhs,10); // stop counting at the operand width
        }
        emit(0xdac002d7); // RBIT x23,x22
        emit(0xdac012f7); // CLZ x23,x23
        break;
    default: throw std::logic_error("unexpected bit scan");
    }
    if (count) {
        emit(0xf10002ff); // CMP x23,#0
        emit(0x9a9f17e9); // CSET x9,EQ
        insert(aux,9,1,6);
        store(aux,cpu,flags_at);
    }
    write_part(d.dst.reg,bits,result);
    if (scan_index) fix19(empty,mark());
}

void IntegerCode::wide_product(const Decoded& d) {
    const auto bits = d.src.width;
    const bool sign = d.op == Op::Imul;
    load(lhs,cpu,reg(Rax));
    extract(lhs,lhs,bits,0,sign);
    if (sign) extract(rhs,rhs,bits,0,true);
    emit(0x9b167eb7); // MUL x23,x21,x22
    if (bits == 64) emit(sign ? 0x9b567eb8 : 0x9bd67eb8); // SMULH/UMULH x24,x21,x22
    else extract(aux,result,bits,bits,sign);

    if (sign) extract(9,result,1,bits-1,true);
    else mov(9,zr);
    emit(0xeb09031f); // CMP x24,x9
    emit(0x9a9f07e9); // CSET x9,NE
    load(10,cpu,flags_at);
    insert(10,9,1,0);
    insert(10,9,1,11);
    store(10,cpu,flags_at);
    write_pair(bits);
}

void IntegerCode::division(const Decoded& d) {
    const auto bits = d.src.width;
    const bool sign = d.op == Op::Idiv;
    std::vector<std::size_t> slow;
    auto edge = [&](U branch) { slow.push_back(mark()); emit(branch); };
    edge(0xb4000000 | rhs); // CBZ divisor
    if (sign) extract(rhs,rhs,bits,0,true);
    load(lhs,cpu,reg(Rax));
    if (bits == 8) {
        extract(lhs,lhs,16,0,sign); // AX
    } else {
        load(aux,cpu,reg(Rdx));
        if (bits == 64) {
            // The common CQO or zero-extended dividend fits one ARM register.
            if (sign) {
                extract(9,lhs,1,63,true);
                emit(0xeb09031f); // CMP x24,x9
                edge(0x54000001); // B.NE full 128-bit dividend
                emit(0xb10006df); // CMN x22,#1
                edge(0x54000000); // B.EQ handle INT64_MIN / -1 safely
            } else edge(0xb5000000 | aux); // CBNZ high half
        } else {
            insert(lhs,aux,bits,bits);
            extract(lhs,lhs,2*bits,0,sign);
        }
    }
    emit(sign ? 0x9ad60eb7 : 0x9ad60ab7); // SDIV/UDIV x23,x21,x22
    if (bits < 64) {
        extract(9,result,bits,0,sign);
        emit(0xeb17013f); // CMP x9,x23
        edge(0x54000001); // B.NE quotient overflow
    }
    emit(0x9b16d6f8); // MSUB x24,x23,x22,x21
    write_pair(bits);
    const auto done = mark();
    emit(0x14000000); // B done
    for (auto at : slow) fix19(at,mark());
    mov(0,frame);
    mov(1,cpu);
    imm(2,bits | (sign ? 0x100 : 0));
    mov(3,rhs);
    load(16,frame,offsetof(Frame,divide));
    call(16);
    words[done] |= static_cast<U>(mark() - done);
}

// AArch64 has no division of a register pair by a single 64-bit divisor.
// Handle only that case and exceptional exits here. All smaller valid DIV
// and IDIV forms use the generated native divide/remainder sequence above.
void divide_wide(Frame* frame, Cpu* cpu, unsigned tag, Va divisor) noexcept {
    try {
        const auto fault = [&](const char* reason) { return CpuFault(0xc0000094,cpu->rip,reason); };
        if (!divisor) throw fault("x64 #DE division by zero");
        if ((tag & 255) != 64) throw fault("x64 #DE quotient overflow");
        const auto pair = (__uint128_t{cpu->gpr[Rdx]} << 64) | cpu->gpr[Rax];
        if (tag & 0x100) {
            const auto dividend = std::bit_cast<__int128_t>(pair);
            const auto rhs = std::bit_cast<std::int64_t>(divisor);
            if (rhs == -1 && dividend == std::numeric_limits<__int128_t>::min())
                throw fault("x64 #DE quotient overflow");
            const auto quotient = dividend / rhs;
            if (quotient < INT64_MIN || quotient > INT64_MAX) throw fault("x64 #DE quotient overflow");
            cpu->gpr[Rax] = quotient;
            cpu->gpr[Rdx] = dividend % rhs;
        } else {
            if (cpu->gpr[Rdx] >= divisor) throw fault("x64 #DE quotient overflow");
            cpu->gpr[Rax] = pair / divisor;
            cpu->gpr[Rdx] = pair % divisor;
        }
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
    }
}

} // namespace transmute::win64::jit
