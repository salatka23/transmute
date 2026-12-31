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
    case Op::Mulx:
        guest_load(lhs,Rdx);
        if (!wide) mov(lhs,lhs,false);
        emit(0x9b167eb7); // MUL x23,x21,x22
        if (wide) emit(0x9bd67eb8); // UMULH x24,x21,x22
        else extract(aux,result,32,32);
        write_part(d.aux.reg,bits,result);
        mov(result,aux);
        return;
    case Op::Rorx: rr(0x1ac02c00,result,rhs,lhs,wide); return;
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
        rr(0x0a200000,result,rhs,lhs,wide); // BIC
        mov(9,zr);
        break;
    case Op::Blsi: case Op::Blsmsk: case Op::Blsr:
        if (d.op == Op::Blsi) rr(0x4b000000,result,zr,rhs,wide);
        else offset(result,rhs,-1);
        rr(d.op == Op::Blsmsk ? 0x4a000000 : 0x0a000000,result,result,rhs,wide);
        emit(0xf10002df); // CMP x22,#0
        emit(d.op == Op::Blsi ? 0x9a9f07e9 : 0x9a9f17e9); // CSET x9,NE or EQ
        break;
    case Op::Bextr: case Op::Bzhi:
        imm(11,bits);
        extract(13,lhs,8,d.op == Op::Bextr ? 8 : 0);
        if (d.op == Op::Bextr) {
            extract(12,lhs,8);
            rr(0x1ac02400,14,rhs,12,wide);
            emit(0xeb0b019f); // CMP x12,x11
            emit(0x9a9f31ce); // CSEL x14,x14,xzr,LO (start < width)
        } else mov(14,rhs);
        // ARM variable shifts wrap. An index >= width instead keeps all
        // source bits and sets CF for BZHI. BEXTR always clears CF.
        imm(9,1);
        rr(0x1ac02000,10,9,13,wide);
        offset(10,10,-1);
        rr(0x0a000000,result,14,10,wide);
        emit(0xeb0b01bf); // CMP x13,x11
        emit(0x9a9721d7); // CSEL x23,x14,x23,HS
        if (d.op == Op::Bzhi) emit(0x9a9f37e9); // CSET x9,HS
        else mov(9,zr);
        break;
    default: throw std::logic_error("A64 invalid bit manipulation operation");
    }
    load(aux,cpu,flags_at);
    insert(aux,zr,1,11);
    insert(aux,9,1,0);
    emit(0xf10002ff); // CMP x23,#0
    emit(0x9a9f17e9); // CSET x9,EQ
    insert(aux,9,1,6);
    if (d.op != Op::Bextr) {
        extract(9,result,1,bits-1);
        insert(aux,9,1,7);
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
    mov(result,lhs);
    extract(16,rhs,bits == 64 ? 6 : 5);
    // The byte and word forms reduce the masked count modulo 9 or 17.
    // The dword and qword counts are already smaller than the ring.
    if (bits < 32) {
        imm(12,bits + 1);
        rr(0x1ac00800,13,16,12,false); // UDIV
        rr(0x1b008000 | (16 << 10),9,13,12,false); // MSUB w9,w13,w12,w16
    } else mov(9,16);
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
    emit(0xf100061f); // CMP x16,#1
    const auto preserve_of = mark();
    emit(0x54000001); // B.NE
    if (!left) extract(13,result,1,bits-2);
    extract(9,result,1,bits-1);
    rr(0x4a000000,9,9,13);
    insert(aux,9,1,11);
    fix19(preserve_of,mark());
    fix19(skip,mark());
}

void IntegerCode::double_shift(const Decoded& d) {
    const auto bits = d.dst.width;
    const bool left = d.op == Op::Shld;
    extract(rhs,rhs,bits == 64 ? 6 : 5);
    const U shift = left ? 0x1ac02000 : 0x1ac02400; // LSLV or LSRV
    if (bits == 16) {
        // Keep the entire pair for the deterministic count > 16 case,
        // whose architectural result is undefined.
        rr(0x2a000000 | (16 << 10),aux,left ? aux : lhs,left ? lhs : aux,false);
        rr(shift,result,aux,rhs,false);
        if (left) extract(result,result,16,16);
        return;
    }
    mov(result,lhs);
    const auto skip = mark();
    emit(0xb4000000 | rhs); // CBZ
    rr(shift,result,lhs,rhs,bits == 64);
    rr(0x4b000000,9,zr,rhs);
    rr(left ? 0x1ac02400 : 0x1ac02000,10,aux,9,bits == 64);
    rr(0x2a000000,result,result,10);
    fix19(skip,mark());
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
    guest_load(lhs,Rax);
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
    guest_load(lhs,Rax);
    if (bits == 8) {
        extract(lhs,lhs,16,0,sign); // AX
    } else {
        guest_load(aux,Rdx);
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
    imm(9,bits | (sign ? 0x100 : 0));
    mov(10,rhs);
    cpu_call(offsetof(Frame,divide));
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
        imm(10,1);
        // BIC, ORR or EOR the carry bit only.
        rr(d.op == Op::Clc ? 0x0a200000 : d.op == Op::Stc ? 0x2a000000 : 0x4a000000,9,9,10);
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
    guest_load(9,Rcx);
    if (d.op == Op::Loop) offset(9,9,-1);
    if (d.addr32) mov(9,9,false);
    if (d.op == Op::Loop && d.cc != 2) {
        load(10,cpu,flags_at);
        extract(10,10,1,6);
        emit(0xf100015f); // CMP x10,#0
        // LOOPNE requires ZF clear, LOOPE requires it set.
        emit(0x9a9f012a | (d.cc << 12)); // CSEL x10,x9,xzr,EQ/NE
        emit(0xf100015f); // CMP x10,#0
    } else {
        emit(0xf100013f); // CMP x9,#0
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
    guest_load(15,Rcx);
    rr(0x2a000000 | (32u << 10),15,9,15); // ORR x15,x9,x15,LSL #32 (ECX:EAX)
    for (U r = 10; r <= 13; ++r) mov(r,zr);
    for (const auto& leaf : feature_leaves) {
        imm(14,leaf.selector | (Va{leaf.subleaf} << 32));
        rr(0x6b000000,zr,indexed_feature_leaf(leaf.selector) ? 15 : 9,14);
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
