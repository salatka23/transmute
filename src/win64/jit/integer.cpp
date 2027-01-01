#include "win64/jit/integer.hpp"
#include "win64/jit/chain.hpp"
#include "win64/x64/descriptors.hpp"
#include "win64/x64/features.hpp"

#include <bit>
#include <limits>

namespace transmute::win64::jit {

void probe_stack(Frame* frame, Va address) noexcept {
    try {
        frame->ordinary().check_write(address,1);
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
    }
}

void flush_line(Frame* frame, Va address) noexcept {
    try {
        frame->ordinary().flush_line(address);
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
    }
}

Memory::Pair compare_pair(Frame* frame, Va address, unsigned bytes, Va low, Va high,
                          Va new_low, Va new_high, Va rip) noexcept {
    try {
        if (bytes == 16 && (address & 15))
            throw CpuFault(0xc0000005,rip,"x64 misaligned CMPXCHG16B");
        return frame->ordinary().compare_exchange_pair(address,bytes,{low,high},{new_low,new_high});
    } catch (...) {
        *frame->error = std::current_exception();
        frame->failed = 1;
        return {};
    }
}

void IntegerCode::trampoline(std::size_t stub) {
    load(17,frame,offsetof(Frame,stubs));
    load(17,17,static_cast<U>(stub));
    call(17);
}

void IntegerCode::pure_call(std::size_t function) {
    load(16,frame,static_cast<U>(function));
    trampoline(offsetof(ArenaStubs,pure_call));
}

void IntegerCode::cpu_call(std::size_t function) {
    load(16,frame,static_cast<U>(function));
    call_cpu();
}

// The trampoline stores and reloads every pin.
void IntegerCode::call_cpu() {
    pins_read = pins_written = (1u << regs::pinned_count) - 1;
    trampoline(offsetof(ArenaStubs,cpu_call));
}

void IntegerCode::write_part(U index, U bits, U value) {
    const U target = bits < 32 ? guest_reg(index,9) : regs::pinned(index) ? regs::pin(index) : value;
    if (bits < 32) insert(target,value,bits,0);
    else mov(target,value,bits == 64);
    if (regs::pinned(index)) pins_written |= 1u << index;
    else store(target,cpu,reg(index));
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

void IntegerCode::bit_manipulation(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool wide = bits == 64;
    switch (d.op) {
    case Op::Adcx: case Op::Adox: {
        // Both guest chains use unsigned carry. They select different
        // RFLAGS bits on input and output and never affect each other.
        const auto bit = d.op == Op::Adcx ? 0 : 11;
        load(aux,cpu,flags_at);
        extract(9,aux,1,bit);
        emit(0xf100053f); // CMP x9,#1
        rr(0x3a000000,result,lhs,rhs,wide); // ADCS
        emit(0x9a9f37e9); // CSET x9,HS
        insert(aux,9,1,bit);
        store(aux,cpu,flags_at);
        return;
    }
    case Op::Mulx: {
        const U multiplicand = guest_reg(Rdx,lhs);
        rr(wide ? 0x1b007c00 : 0x1ba07c00,aux,multiplicand,rhs); // MUL / UMULL
        if (wide) rr(0x1bc07c00,result,multiplicand,rhs); // UMULH
        else lsr(result,aux,32);
        // Either destination can alias RDX. Commit low first even if they coincide.
        write_part(d.aux.reg,bits,aux);
        return;
    }
    case Op::Rorx: extr(result,rhs,rhs,d.aux.imm & (bits-1),wide); return;
    case Op::Shlx: rr(0x1ac02000,result,rhs,lhs,wide); return;
    case Op::Shrx: rr(0x1ac02400,result,rhs,lhs,wide); return;
    case Op::Sarx: rr(0x1ac02800,result,rhs,lhs,wide); return;
    case Op::Pdep: case Op::Pext: {
        // Iterate over set bits only. x9 is the dense bit and x10 the
        // corresponding sparse bit. The mask is exhausted after <=64 trips.
        const bool deposit = d.op == Op::Pdep;
        mov(result,zr);
        imm(9,1);
        const auto empty = mark();
        emit(0xb4000000 | rhs); // CBZ
        const auto loop = mark();
        rr(0x4b000000,10,zr,rhs);
        rr(0x0a000000,10,10,rhs);
        emit(deposit ? 0xea0902bf : 0xea0a02bf); // TST x21,x9 or x10
        emit(deposit ? 0x9a9f114b : 0x9a9f112b); // CSEL x11,x10 or x9,xzr,NE
        rr(0x2a000000,result,result,11);
        rr(0x4a000000,rhs,rhs,10);
        add(9,9,9);
        const auto repeat = mark();
        emit(0xb5000000 | rhs); // CBNZ
        fix19(repeat,loop);
        fix19(empty,mark());
        return;
    }
    case Op::Andn:
        rr(0x6a200000,result,rhs,lhs,wide); // BICS
        break;
    case Op::Blsi:
        rr(0x4b000000,result,zr,rhs,wide);
        rr(0x6a000000,result,result,rhs,wide); // ANDS
        cset(9,1); // NE: the isolated bit is nonzero iff the source was nonzero
        break;
    case Op::Blsmsk: case Op::Blsr:
        sub_imm(result,rhs,1,wide,true);
        cset(9,3); // LO: subtracting one borrowed
        if (d.op == Op::Blsr) rr(0x6a000000,result,result,rhs,wide);
        else {
            rr(0x4a000000,result,result,rhs,wide);
            sub_imm(zr,result,0,wide,true);
        }
        break;
    case Op::Bextr: case Op::Bzhi:
        extract(13,lhs,8,d.op == Op::Bextr ? 8 : 0);
        if (d.op == Op::Bextr) {
            extract(12,lhs,8);
            rr(0x1ac02400,14,rhs,12,wide);
            sub_imm(zr,12,bits,true,true);
            csel(rhs,14,zr,3); // LO: start < width
        }
        // ARM variable shifts wrap. An index >= width instead keeps all
        // source bits and sets CF for BZHI. BEXTR always clears CF.
        imm(9,~Va{0});
        rr(0x1ac02000,10,9,13,wide);
        sub_imm(zr,13,bits,true,true);
        csel(10,10,zr,3);
        if (d.op == Op::Bzhi) cset(9,2); // HS
        rr(0x6a200000,result,rhs,10,wide); // BICS
        break;
    default: throw std::logic_error("A64 invalid bit manipulation operation");
    }
    load(aux,cpu,flags_at);
    insert(aux,zr,1,11);
    insert(aux,d.op == Op::Andn || d.op == Op::Bextr ? zr : 9,1,0);
    if (d.op == Op::Bextr) {
        cset(9,0);
        insert(aux,9,1,6); // BEXTR preserves SF
    } else {
        // NZCV[31:30] and RFLAGS[7:6] have the same ordering.
        read_nzcv(9);
        lsr(9,9,30);
        insert(aux,9,2,6);
    }
    store(aux,cpu,flags_at);
}

void IntegerCode::rotate(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool left = d.op == Op::Rol;
    // RORV operates on 32 or 64 bits. Replicate a narrow operand to
    // fill a word so the same masked count also wraps at 8 or 16 bits.
    if (bits < 32) {
        rr(0x2a000000 | (bits << 10),9,lhs,lhs,false);
        if (bits == 8) rr(0x2a000000 | (16 << 10),9,9,9,false);
    }
    if (left) rr(0x4b000000,10,zr,rhs,bits == 64);
    rr(0x1ac02c00,result,bits < 32 ? 9 : lhs,left ? 10 : rhs,bits == 64);
}

void IntegerCode::rotate_carry(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool left = d.op == Op::Rcl;
    load(aux,cpu,flags_at);
    if (d.src.kind == Kind::Imm) {
        const U masked = d.src.imm & (bits == 64 ? 63 : 31);
        const U n = masked % (bits + 1);
        if (!n) return mov(result,lhs);
        if (left) {
            if (n == 1) and_mask(9,aux,1);
            else {
                lsr(9,lhs,bits+1-n);
                insert(9,aux,1,n-1);
            }
            rr(0x2a000000 | (n << 10),result,9,lhs); // ORR ...,lhs,LSL #n
        } else if (n == 1 && bits >= 32) {
            extr(result,aux,lhs,1,bits == 64);
        } else {
            lsr(result,lhs,n);
            insert(result,aux,1,bits-n);
            if (n > 1) rr(0x2a000000 | ((bits+1-n) << 10),result,result,lhs);
        }
        const U out_bit = left ? bits-n : n-1;
        if (out_bit) lsr(9,lhs,out_bit);
        insert(aux,out_bit ? 9 : lhs,1,0);
        if (masked == 1) {
            rr(0x4a000000,9,lhs,result);
            lsr(9,9,bits-1);
            insert(aux,9,1,11);
        }
        return;
    }
    mov(result,lhs);
    const U masked = bits < 32 ? 16 : 9;
    extract(masked,rhs,bits == 64 ? 6 : 5);
    // The byte and word forms reduce the masked count modulo 9 or 17.
    // The dword and qword counts are already smaller than the ring.
    if (bits < 32) {
        imm(12,bits + 1);
        rr(0x1ac00800,13,16,12,false); // UDIV
        rr(0x1b008000 | (16 << 10),9,13,12,false); // MSUB w9,w13,w12,w16
    }
    const auto skip = mark();
    emit(0xb4000009); // CBZ x9,skip
    imm(10,bits);
    rr(0x4b000000,10,10,9); // bits - count
    offset(11,9,-1);
    extract(12,aux,1);
    // Arrange the 65-bit case without ever shifting an ARM register
    // by 64. x13 supplies the new CF and the wraparound portion.
    if (left) {
        rr(0x1ac02000,result,lhs,9);
        rr(0x1ac02400,13,lhs,10);
        rr(0x1ac02000,12,12,11);
        rr(0x2a400000 | (1 << 10),result,result,13); // ORR ...,x13,LSR #1
    } else {
        rr(0x1ac02400,result,lhs,9);
        rr(0x1ac02400,13,lhs,11);
        rr(0x1ac02000,12,12,10);
        rr(0x1ac02000,11,lhs,10);
        rr(0x2a000000 | (1 << 10),result,result,11); // ORR ...,x11,LSL #1
    }
    rr(0x2a000000,result,result,12);
    insert(aux,13,1,0);
    sub_imm(zr,masked,1,true,true);
    const auto preserve_of = mark();
    emit(0x54000001); // B.NE
    rr(0x4a000000,9,lhs,result);
    lsr(9,9,bits-1);
    insert(aux,9,1,11);
    fix19(preserve_of,mark());
    fix19(skip,mark());
}

void IntegerCode::double_shift(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool left = d.op == Op::Shld;
    if (d.aux.kind == Kind::Imm && bits >= 32) {
        // The flag helper masks the original count. For zero the high
        // half of the pair must survive SHLD as well.
        const U n = d.aux.imm & (bits-1);
        if (!n) return mov(result,lhs);
        return extr(result,left ? lhs : aux,left ? aux : lhs,left ? bits-n : n,bits == 64);
    }
    const U shift = left ? 0x1ac02000 : 0x1ac02400; // LSLV or LSRV
    if (bits <= 32) {
        extract(rhs,rhs,5);
        // Keep the entire pair for the deterministic count > 16 case,
        // whose architectural result is undefined.
        rr(0x2a000000 | (bits << 10),aux,left ? aux : lhs,left ? lhs : aux,bits == 32);
        rr(shift,result,aux,rhs,bits == 32);
        if (left) lsr(result,result,bits);
        return;
    }
    // Both X shifts and the flag helper mask the count to six bits.
    // Split the complementary shift into 1 + (63 - count) so a zero
    // count contributes no bits, without branching or shifting by 64.
    rr(0x2a200000,9,zr,rhs); // MVN
    if (left) lsr(10,aux,1);
    else lsl(10,aux,1);
    rr(shift,result,lhs,rhs);
    rr(left ? 0x1ac02400 : 0x1ac02000,10,10,9);
    rr(0x2a000000,result,result,10);
}

void IntegerCode::scan(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool wide = bits == 64;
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
        emit((wide ? 0xdac01000 : 0x5ac01000) | (rhs << 5) | result); // CLZ
        if (d.op == Op::Bsr) {
            // For a nonzero operand (width-1) - clz == (width-1) ^ clz.
            emit(0xd2400000 | ((wide ? 5 : 4) << 10) | (result << 5) | result);
        } else if (bits == 16) sub_imm(result,result,16);
        break;
    case Op::Tzcnt: case Op::Bsf:
        if (bits == 16 && count) // stop at bit 16 even for a zero operand
            emit(0xb2700000 | (rhs << 5) | rhs); // ORR rhs,rhs,#0x10000
        emit((wide ? 0xdac00000 : 0x5ac00000) | (rhs << 5) | result); // RBIT
        emit((wide ? 0xdac01000 : 0x5ac01000) | (result << 5) | result); // CLZ
        break;
    default: throw std::logic_error("unexpected bit scan");
    }
    if (count) {
        // A count of zero means the first bit examined was set.
        if (d.op == Op::Lzcnt) lsr(9,rhs,bits-1);
        insert(aux,d.op == Op::Lzcnt ? 9 : rhs,1,6);
        store(aux,cpu,flags_at);
    }
    write_part(d.dst.reg,bits,result);
    if (scan_index) fix19(empty,mark());
}

void IntegerCode::wide_product(const Decoded& d) {
    const auto bits = d.src.width;
    const bool sign = d.op == Op::Imul;
    U a = guest_reg(Rax,lhs);
    if (bits < 32) {
        extract(lhs,a,bits,0,sign);
        a = lhs;
        if (sign) extract(rhs,rhs,bits,0,true);
    }
    if (bits == 32) rr(sign ? 0x1b207c00 : 0x1ba07c00,result,a,rhs); // SMULL/UMULL
    else rr(0x1b007c00,result,a,rhs);
    if (bits == 64) rr(sign ? 0x1b407c00 : 0x1bc07c00,aux,a,rhs);
    else extract(aux,result,bits,bits,sign);

    // Signed overflow iff the high half isn't a sign extension of the low half.
    if (sign && bits == 64) rr(0x6b800000 | (63 << 10),zr,aux,result); // CMP ...,ASR #63
    else if (sign) cmp_extended(result,result,bits,true);
    else sub_imm(zr,aux,0,true,true);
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
    std::array<std::size_t,3> slow{};
    unsigned edges = 0;
    auto edge = [&](U branch) { slow.at(edges++) = mark(); emit(branch); };
    edge(0xb4000000 | rhs); // CBZ divisor
    if (sign) extract(rhs,rhs,bits,0,true);
    U dividend = guest_reg(Rax,lhs);
    if (bits == 8) {
        extract(lhs,dividend,16,0,sign); // AX
        dividend = lhs;
    } else {
        const U high = guest_reg(Rdx,aux);
        if (bits == 64) {
            // The common CQO or zero-extended dividend fits one ARM register.
            if (sign) {
                rr(0x6b800000 | (63 << 10),zr,high,dividend);
                edge(0x54000001); // B.NE full 128-bit dividend
                // Only INT64_MIN overflows on subtracting one. Test it
                // conditionally so ordinary divisions by -1 stay inline.
                add_imm(zr,rhs,1,true,true);
                emit(0xfa410800 | (dividend << 5)); // CCMP dividend,#1,#0,EQ
                edge(0x54000006); // B.VS
            } else edge(0xb5000000 | high); // CBNZ high half
        } else {
            mov(lhs,dividend);
            insert(lhs,high,bits,bits);
            extract(lhs,lhs,2*bits,0,sign);
            dividend = lhs;
        }
    }
    rr(sign ? 0x1ac00c00 : 0x1ac00800,result,dividend,rhs);
    if (bits < 64) {
        cmp_extended(result,result,bits,sign);
        edge(0x54000001); // B.NE quotient overflow
    }
    rr(0x1b008000 | (dividend << 10),aux,result,rhs); // MSUB
    write_pair(bits);
    const auto done = mark();
    emit(0x14000000); // B done
    for (unsigned i = 0; i < edges; ++i) fix19(slow[i],mark());
    imm(9,bits | (sign ? 0x100 : 0));
    mov(10,rhs);
    offset(31,31,-128);
    for (U v = 8; v < 16; v += 2) stp_q(v,v + 1,31,16 * (v - 8));
    cpu_call(offsetof(Frame,divide));
    for (U v = 8; v < 16; v += 2) ldp_q(v,v + 1,31,16 * (v - 8));
    offset(31,31,128);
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

void IntegerCode::status_transfer(const Decoded& d) {
    load(9,cpu,flags_at);
    if (d.op == Op::Lahf) {
        guest_load(10,Rax);
        imm(11,0xd7);
        rr(0x0a000000,9,9,11);
        insert(10,9,8,8);
        guest_store(10,Rax);
        return;
    }
    if (d.op == Op::Clc || d.op == Op::Stc || d.op == Op::Cmc) {
        if (d.op == Op::Clc) insert(9,zr,1,0);
        else emit((d.op == Op::Stc ? 0xb2400000 : 0xd2400000) | (9 << 5) | 9); // ORR/EOR #1
    } else {
        if (d.op == Op::Sahf) {
            guest_load(result,Rax);
            extract(result,result,8,8);
            imm(10,0xd5);
        } else {
            // In ring 3 POPF cannot change IF, IOPL, VIP or VIF.
            imm(10,d.dst.width == 16 ? 0x4dd5 : 0x244dd5);
        }
        rr(0x0a200000,9,9,10); // BIC
        rr(0x0a000000,11,result,10);
        rr(0x2a000000,9,9,11);
    }
    store(9,cpu,flags_at);
}

// Keep the updated count in x9 until the branch target has been
// validated. CMP leaves NE for a taken LOOP and EQ for a taken JECXZ/JRCXZ.
void IntegerCode::count_test(const Decoded& d) {
    const U count = guest_reg(Rcx,9);
    if (d.op != Op::Loop) return sub_imm(zr,count,0,!d.addr32,true);
    sub_imm(9,count,1,!d.addr32,true);
    if (d.op == Op::Loop && d.cc != 2) {
        load(10,cpu,flags_at);
        emit(0xf27a015f); // TST x10,#0x40
        // LOOPNE requires ZF clear, LOOPE requires it set.
        emit(0x9a9f012a | (d.cc << 12)); // CSEL x10,x9,xzr,EQ/NE
        emit(0xf100015f); // CMP x10,#0
    }
}

void guest_trap(Frame* f, Cpu* cpu, unsigned code) noexcept {
    try {
        const char* message = "x64 #UD illegal instruction";
        if (code == 0xc0000005) message = "x64 #GP noncanonical target";
        if (code == 0x80000003) message = "x64 INT3 breakpoint";
        if (code == 0xc0000096) message = "x64 privileged instruction";
        if (code == 0xc0000409) message = "x64 INT 29h fast-fail";
        throw CpuFault(code,cpu->rip,message);
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
    }
}

void IntegerCode::descriptor_query(const Decoded& d) {
    // Drop the RPL bits but retain TI. Every valid result is nonzero,
    // so the selected descriptor value can also drive ZF directly.
    extract(rhs,rhs,14,2);
    mov(result,zr);
    for (const auto& entry : flat_descriptors) {
        if (d.op == Op::Verw && entry.code) continue;
        imm(10,d.op == Op::Lsl ? UINT32_MAX : entry.access_rights());
        emit(0xf100001f | ((entry.selector >> 2) << 10) | (rhs << 5)); // CMP rhs,#index
        emit(0x9a800000 | (result << 16) | (10 << 5) | result); // CSEL result,x10,result,EQ
    }
    emit(0xf100001f | (result << 5)); // CMP result,#0
    emit(0x9a9f07e9); // CSET x9,NE
    load(aux,cpu,flags_at);
    insert(aux,9,1,6);
    store(aux,cpu,flags_at);
    if (d.op == Op::Lar || d.op == Op::Lsl) {
        const auto miss = mark();
        emit(0x54000000); // B.EQ, leave the original destination intact
        write_part(d.dst.reg,d.dst.width,result);
        fix19(miss,mark());
    }
}

void IntegerCode::cpuid() {
    // Leaf data is compiled into MOV immediates. No host capabilities or
    // feature addresses are exposed to the guest.
    guest_load(9,Rax);
    mov(9,9,false);
    guest_load(16,Rcx);
    rr(0x2a000000 | (32u << 10),16,9,16); // ORR x16,x9,x16,LSL #32 (ECX:EAX)
    for (U r = 10; r <= 13; ++r) mov(r,zr);
    for (const auto& leaf : feature_leaves) {
        imm(14,leaf.selector | (Va{leaf.subleaf} << 32));
        rr(0x6b000000,zr,indexed_feature_leaf(leaf.selector) ? 16 : 9,14);
        for (U i = 0; i < leaf.values.size(); ++i) {
            if (!leaf.values[i]) continue;
            imm(14,leaf.values[i]);
            emit(0x9a800000 | ((10+i) << 16) | (14 << 5) | (10+i)); // CSEL ...,x14,old,EQ
        }
    }
    guest_store(10,Rax);
    guest_store(11,Rbx);
    guest_store(12,Rcx);
    guest_store(13,Rdx);
}

// The VM serializes the read and update against every other guest memory
// operation. The block consumes the returned pre-update value to generate
// register and flag effects only after a successful transaction.
Va atomic_update(Frame* f, Va at, unsigned tag, Va value, Va accumulator, Va carry) noexcept {
    const auto op = static_cast<Op>(tag >> 8);
    const auto bits = tag & 255;
    try {
        return f->ordinary().atomic_update(at, bits / 8, [&](Va old) -> Va {
            switch (op) {
            case Op::Xchg: return value;
            case Op::Cmpxchg: return old == accumulator ? value : old;
            case Op::Add: case Op::Xadd: case Op::Inc: return old + value;
            case Op::Adc: return old + value + carry;
            case Op::Sub: case Op::Dec: return old - value;
            case Op::Sbb: return old - value - carry;
            case Op::Neg: return -old;
            case Op::Not: return ~old;
            case Op::And: return old & value;
            case Op::Or: case Op::Bts: return old | value;
            case Op::Xor: case Op::Btc: return old ^ value;
            case Op::Btr: return old & ~value;
            default: throw std::logic_error("unexpected LOCK operation");
            }
        });
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
        return 0;
    }
}

} // namespace transmute::win64::jit
