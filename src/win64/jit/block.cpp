#include "win64/jit/integer.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/neon.hpp"
#include "win64/jit/loop.hpp"
#include "win64/x64/x87.hpp"
#include "win64/x64/simd.hpp"

#include <algorithm>
#include <array>
#include <bit>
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

// Guest register indices never identify host registers. x19 is Cpu*, x20
// is Frame*, x21..24 retain operands across checked memory/helper calls.
// Apple's reserved x18 and the caller's platform TLS remain untouched.
class Emitter : public IntegerCode {
    std::vector<std::size_t> failures;
    std::size_t retired{};

    void helper(U offset) {
        load(16, frame, offset);
        call(16);
    }

    void check() {
        load(9, frame, offsetof(Frame, failed));
        // A fault returns the number of preceding completed instructions.
        // Fall through on success, branch to the common epilogue otherwise.
        emit(0xb4000069); // cbz x9, +12
        if (retired > 65535) throw std::logic_error("oversized A64 block");
        emit(0xd2800000 | (static_cast<U>(retired) << 5)); // movz x0, #retired
        failures.push_back(mark());
        emit(0x14000000);
    }

    void address(const Decoded& d, const Operand& o, U dest, U vsib_index = zr) {
        const auto& a = o.mem;
        if (a.base == no_reg) {
            imm(dest, (a.rip_relative ? d.next : 0) + a.disp);
        } else {
            load(dest, cpu, reg(a.base));
            if (a.disp) offset(dest, dest, a.disp);
        }
        if (a.index != no_reg) {
            load(10, cpu, reg(a.index));
            if (d.op == Op::Xlat) extract(10,10,8);
            add(dest, dest, 10, std::countr_zero(a.scale));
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
    void read_memory(U dest, U bytes, bool update = false) {
        mov(0, frame);
        imm(2, bytes | (update ? load_for_update : 0));
        helper(offsetof(Frame, load));
        check();
        mov(dest, 0);
    }
    void write_memory(U value, U bytes) {
        mov(0, frame);
        mov(2, value);
        imm(3, bytes);
        helper(offsetof(Frame, store));
        check();
    }
    void get(const Decoded& d, const Operand& o, U dest, bool update = false) {
        switch (o.kind) {
        case Kind::Imm: imm(dest, o.imm); break;
        case Kind::Reg:
            load(dest, cpu, reg(o.reg));
            extract(dest, dest, o.width, o.high ? 8 : 0);
            break;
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
        if (o.width < 32) {
            load(9, cpu, reg(o.reg));
            insert(9, value, o.width, o.high ? 8 : 0);
            store(9, cpu, reg(o.reg));
        } else {
            if (o.width == 32) mov(9, value, false);
            store(o.width == 32 ? 9 : value, cpu, reg(o.reg));
        }
    }
    // Test the one predicate selected by the opcode. Leave guest RFLAGS
    // intact and return the A64 condition for the immediately following use.
    U test_condition(U cc) {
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
        return (cc & 1) ^ 1; // NE for the positive predicate, EQ for its inverse
    }
    void select(U rd, U yes, U no, U cond) {
        emit(0x9a800000 | (no << 16) | (cond << 12) | (yes << 5) | rd); // CSEL
    }
    void raise(U code) {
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
        const auto valid = mark();
        emit(0x54000000); // B.EQ
        raise(0xc0000005);
        fix19(valid,mark());
    }
    void conditional_branch(const Decoded& d) {
        U taken;
        if (d.op == Op::Jcc) {
            taken = test_condition(d.cc);
        } else {
            count_test(d);
            taken = d.op == Op::Jcxz ? 0 : 1; // EQ / NE
        }
        if (!canonical_address(d.dst.imm)) {
            const auto skip = mark();
            emit(0x54000000 | (taken ^ 1)); // B.!taken
            raise(0xc0000005);
            fix19(skip,mark());
            imm(result,d.next);
        } else {
            imm(lhs,d.dst.imm);
            imm(rhs,d.next);
            select(result,lhs,rhs,taken);
        }
        if (d.op == Op::Loop) store(9,cpu,reg(Rcx));
        store(result,cpu,rip_at);
    }
    void push(U value, U bytes) {
        load(aux, cpu, reg(Rsp));
        offset(aux, aux, -static_cast<std::int64_t>(bytes));
        mov(1, aux);
        write_memory(value, bytes);
        store(aux, cpu, reg(Rsp));
    }
    void enter(const Decoded& d) {
        const auto bytes = d.dst.width / 8;
        const auto nesting = static_cast<unsigned>(d.aux.imm);
        // Keep the frame pointer (rhs), source (lhs) and moving stack top
        // (aux) live across checked accesses. Do not commit GPRs on a fault.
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
        mov(0,frame);
        mov(1,aux);
        helper(offsetof(Frame,check_stack));
        check();
        put(d,rhs);
        store(aux,cpu,reg(Rsp));
    }
    void pop(U dest, U bytes, U extra, U base = Rsp, bool returning = false) {
        load(aux, cpu, reg(base));
        mov(1, aux);
        read_memory(dest, bytes);
        if (returning) check_target(dest);
        offset(aux, aux, bytes + extra);
        store(aux, cpu, reg(Rsp));
    }
#include "win64/jit/status.inc"
    void update_flags(Op op, U bits, U left, U right, U value) {
        if (inline_status(op,bits,left,right,value)) return;
        load(0,cpu,flags_at);
        imm(1,(static_cast<U>(op) << 8) | bits);
        mov(2,left);
        mov(3,right);
        mov(4,value);
        helper(offsetof(Frame,flags));
        store(0,cpu,flags_at);
    }
    void atomic_access(const Decoded& d) {
        // x1 contains the resolved guest VA. rhs is the update operand.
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
        const bool wide = d.dst.width == 128;
        address(d,d.dst,1);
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
        // Only the checked compare/exchange crosses the native boundary.
        // AAPCS64 returns the old pair in x0:x1, low word first.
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
                // Even a failed CMPXCHG must issue a write to memory.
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
                words[done] |= static_cast<U>(mark() - done);
            }
            update_flags(Op::Cmp,bits,aux,lhs,result);
            return;
        }
        auto source = d;
        source.dst = d.src;
        if (d.op == Op::Xadd) add(result,lhs,rhs);
        else mov(result,rhs);
        // Commit a potentially faulting memory destination before modifying
        // the register. For XADD r,r the destination wins on aliasing.
        if (memory && !atomic) put(d,result);
        put(source,lhs);
        if (!memory) put(d,result);
        if (d.op == Op::Xadd) update_flags(Op::Add,bits,lhs,rhs,result);
    }
    void bit_operation(const Decoded& d) {
        const auto bits = d.dst.width;
        const U shift = std::countr_zero(bits);
        const bool memory = d.dst.kind == Kind::Mem;
        get(d,d.src,rhs);
        if (memory) {
            auto m = d.dst;
            m.mem.segment = SegmentRegister::Ds;
            address(d,m,aux);
            if (d.src.kind == Kind::Reg) {
                // A register can index a signed bit string, while an imm8
                // only selects a bit within the addressed word.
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
        emit(0x9a9f07e9); // CSET x9,NE
        load(10,cpu,flags_at);
        insert(10,9,1,0);
        store(10,cpu,flags_at);
    }

    void alu(const Decoded& d, bool live) {
        const bool three = d.aux.kind != Kind::None;
        const auto bits = d.dst.width;
        const bool wide = bits == 64;
        const bool update = d.op != Op::Test && d.op != Op::Cmp;
        if (!d.lock) get(d, three ? d.src : d.dst, lhs, !three && update);
        if (d.src.kind == Kind::None) imm(rhs, 1);
        else get(d, three ? d.aux : d.src, rhs);
        if (d.lock) {
            address(d,d.dst,1);
            atomic_access(d);
        }
        switch (d.op) {
        case Op::Add: case Op::Inc: add(result, lhs, rhs, 0, wide); break;
        case Op::Sub: case Op::Cmp: case Op::Dec: rr(0x4b000000, result, lhs, rhs, wide); break;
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
            rr(0x4b000000, result, lhs, rhs, wide);
            break;
        case Op::And: case Op::Test: rr(0x0a000000, result, lhs, rhs, wide); break;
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
        if (live && d.op != Op::Not) update_flags(d.op,bits,lhs,rhs,result);
    }

    // One restartable REP iteration is one engine step. Keep the faulting
    // RIP until every memory access succeeds, then update the indices,
    // count and continuation address in guest architectural state.
    void string_operation(const Decoded& d) {
        const bool compare = d.op == Op::Cmps || d.op == Op::Scas;
        const bool source = d.op == Op::Movs || d.op == Op::Lods || d.op == Op::Cmps;
        const auto width = d.dst.width;
        std::size_t zero_count{};
        if (d.rep) {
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
            alu(transfer,!d.rep);
        } else {
            get(d, source ? d.src : accumulator, result);
            if (d.op == Op::Lods) transfer.dst = accumulator;
            put(transfer,result);
        }
        // Increment by bytes - 2*bytes*DF. Address-size override affects
        // both the index and count registers independently of element size.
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
            // cmp and memory helpers preserve x24, the saved original count.
            offset(aux,aux,-1);
            store(aux,cpu,reg(Rcx));
            if (compare) {
                exhausted = mark();
                emit(0xb4000000 | aux); // CBZ count,commit_flags
                // Preserve pre-REP flags across restartable iterations. The
                // subtraction is zero exactly when the operands are equal.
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
        const U width = d.src.width/8, index = d.aux.width/8;
        const U lanes = d.vector_bits/(8*std::max(width,index));
        const U used = lanes*width;
        const auto lane = [](U reg, U offset) -> U {
            return (offset < 16 ? offsetof(Cpu,xmm) : offsetof(Cpu,ymm_hi)) + 16*reg + (offset & 15);
        };

        // Normalize all mask sign bits in NEON before any load may fault.
        // LDR D also clears bits 127:64 for two-dword gathers with qword indices.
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

        // A checked read is the only helper. Write back each completed
        // destination and clear its mask before advancing to the next lane.
        const U write = width == 8 ? 0xf9000000 : 0xb9000000;
        for (U i = 0; i < lanes; ++i) {
            const U mask = lane(d.vvvv,i*width);
            mem(0xb9400000,9,cpu,mask,4); // LDR W9, normalized mask
            const auto skip = mark();
            emit(0x34000009); // CBZ W9,skip
            mem(index == 8 ? 0xf9400000 : 0xb9800000,10,cpu,lane(d.aux.reg,i*index),index); // LDR or LDRSW
            address(d,d.src,1,10);
            read_memory(result,width);
            mem(write,result,cpu,lane(d.dst.reg,i*width),width);
            mem(write,zr,cpu,mask,width);
            fix19(skip,mark());
        }
        for (U off = used; off < 32; off += 8) store(zr,cpu,lane(d.dst.reg,off));
    }

    void vector_memory_access(const Decoded& d, const Operand& o) {
        address(d, o, 1);
        mov(0, frame);
        imm(2, vector_access(d, o));
        emit_vector_mask(*this,d,cpu);
        imm(3, d.rip);
        helper(offsetof(Frame, vector_io));
        check();
    }
    void floating_stack(const Decoded& d) {
        constexpr U base = offsetof(Cpu,x87), status = base + offsetof(X87State,status);
        using enum x87::Action;
        const auto action = static_cast<x87::Action>(d.variant);
        std::size_t valid_xcr{};
        switch (action) {
        case ReadXcr:
            load(9,cpu,reg(Rcx));
            valid_xcr = mark();
            emit(0x34000009); // CBZ w9,inline XCR0. Other selectors use the helper.
            break;
        case Init:
            static_assert(offsetof(X87State,control) == 0 && offsetof(X87State,status) == 2 &&
                          offsetof(X87State,tags) == 4 && offsetof(X87State,opcode) == 6);
            imm(9,0x0000ffff0000037f);
            store(9,cpu,base);
            store(zr,cpu,base + offsetof(X87State,ip));
            store(zr,cpu,base + offsetof(X87State,dp));
            static_assert(offsetof(X87State,ip_selector) == 24 && offsetof(X87State,dp_selector) == 26);
            mem(0xb9000000,zr,cpu,base + offsetof(X87State,ip_selector),4); // STR wzr
            return;
        case Clear:
            mem(0x79400000,9,cpu,status,2); // LDRH
            imm(10,0x7f00);
            rr(0x0a000000,9,9,10);
            mem(0x79000000,9,cpu,status,2); // STRH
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
        // ARM has no binary80 data type. Select a specialized helper at
        // translation time and pass the already computed guest address.
        const auto& operand = d.dst.kind == Kind::Mem ? d.dst : d.src;
        if (operand.kind == Kind::Mem) address(d,operand,2);
        else mov(2,zr);
        mov(0,frame);
        mov(1,cpu);
        imm(3,d.aux.imm);
        load(16,frame,offsetof(Frame,x87));
        load(16,16,8 * d.variant);
        call(16);
        check();
        if (action == ReadXcr) {
            const auto done = mark();
            emit(0x14000000); // keep XGETBV(1)'s dynamic XINUSE result
            fix19(valid_xcr,mark());
            imm(9,x87::xcr0);
            store(9,cpu,reg(Rax));
            store(zr,cpu,reg(Rdx));
            words[done] |= static_cast<U>(mark() - done);
        }
    }

    void mmx_wait() {
        // Check for pending unmasked x87 exceptions before an operand
        // access. Only the exceptional path needs the #MF dispatcher.
        constexpr U base = offsetof(Cpu,x87);
        mem(0x79400000,9,cpu,base + offsetof(X87State,status),2);
        mem(0x79400000,10,cpu,base + offsetof(X87State,control),2);
        rr(0x0a200000,9,9,10); // BIC x9,x9,x10
        extract(9,9,6);
        const auto clear = mark();
        emit(0xb4000009); // CBZ x9,clear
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
            insert(9,zr,3,11); // TOP = 0
            mem(0x79000000,9,cpu,base + offsetof(X87State,status),2);
            mem(0x79000000,zr,cpu,base + offsetof(X87State,tags),2);
        }
    }

    void instruction(const Decoded& d, bool live) {
        if (may_fault(d)) {
            imm(9, d.rip);
            store(9, cpu, rip_at);
        }
        switch (d.op) {
        case Op::Nop: break;
        case Op::X87: floating_stack(d); break;
        case Op::Simd:
            if (vector_gather(d)) { gather(d); break; }
            if (d.enters_mmx()) mmx_wait();
            if (d.src.kind == Kind::Mem) vector_memory_access(d, d.src);
            if (neon_fp(d)) {
                // VCVTPS2PH is the FP operation with a memory destination.
                // Its status helper commits the store and MXCSR together.
                if (d.dst.kind == Kind::Mem) {
                    address(d,d.dst,1);
                    store(1,frame,offsetof(Frame,vector_scratch));
                }
                emit_neon_fp(*this, d, cpu, frame);
                check();
            } else {
                emit_neon(*this, d, cpu, frame);
                if (d.dst.kind == Kind::Mem) vector_memory_access(d, d.dst);
            }
            if (d.enters_mmx()) mmx_commit(d);
            break;
        case Op::Mov: case Op::Movzx: case Op::Movsx: case Op::Cbw: case Op::Xlat:
            get(d, d.src, result);
            if (d.op == Op::Movsx || d.op == Op::Cbw)
                extract(result, result, d.src.width, 0, true);
            put(d, result);
            break;
        case Op::Rcl: case Op::Rcr:
            get(d,d.dst,lhs,true);
            get(d,d.src,rhs);
            rotate_carry(d);
            put(d,result);
            if (live) store(aux,cpu,flags_at);
            break;
        case Op::Shld: case Op::Shrd:
            get(d,d.dst,lhs,true);
            get(d,d.aux,rhs);
            get(d,d.src,aux);
            double_shift(d);
            put(d,result);
            if (live) {
                const bool left = d.op == Op::Shld;
                update_flags(left ? Op::Shl : Op::Shr,d.dst.width,lhs,rhs,result);
                if (d.dst.width == 16) {
                    // For counts 17..31 select the outgoing bit from
                    // the concatenated pair, as in the reference CPU.
                    emit(0xf10046df); // CMP x22,#17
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
            descriptor_query(d);
            break;
        case Op::Cpuid: cpuid(); break;
        case Op::Rdpid:
            mem(0xb9400000,result,cpu,offsetof(Cpu,tsc_aux),4);
            put(d,result);
            break;
        case Op::Rdtsc: case Op::Rdtscp:
            if (d.op == Op::Rdtscp) {
                emit(0xd503399f); // DSB ISHLD, complete preceding loads before sampling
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
            bit_manipulation(d);
            put(d,result);
            break;
        case Op::Crc32: {
            get(d,d.dst,lhs);
            get(d,d.src,rhs);
            // CRC32CB/CH/CW/CX implement the reflected Castagnoli update
            // and zero-extend the W result without modifying guest flags.
            const U size = std::countr_zero(d.src.width) - 3;
            rr(0x1ac05000 | (size << 10),result,lhs,rhs,d.src.width == 64);
            put(d,result);
            break;
        }
        case Op::Movbe: case Op::Bswap:
            get(d,d.op == Op::Movbe ? d.src : d.dst,rhs);
            emit(d.dst.width == 64 ? 0xdac00ed7 : d.dst.width == 32 ?
                 0x5ac00ad7 : 0x5ac006d7); // REV x23,x22 or w23,w22 or REV16 w23,w22
            put(d,result);
            break;
        case Op::Bsr: case Op::Bsf: case Op::Lzcnt: case Op::Tzcnt: case Op::Popcnt:
            get(d,d.src,rhs);
            scan(d);
            break;
        case Op::Imul: case Op::Mul:
            if (d.dst.kind != Kind::None) alu(d,live);
            else {
                get(d,d.src,rhs);
                wide_product(d);
            }
            break;
        case Op::Div: case Op::Idiv:
            get(d,d.src,rhs);
            division(d);
            check();
            break;
        case Op::Clc: case Op::Stc: case Op::Cmc: case Op::Lahf: case Op::Sahf:
            status_transfer(d);
            break;
        case Op::Fence: emit(0xd5033bbf); break; // DMB ISH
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
            store(lhs, cpu, rip_at);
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
            status_transfer(d);
            break;
        case Op::Enter: enter(d); break;
        case Op::Leave:
            pop(result,d.dst.width / 8,0,Rbp);
            put(d,result);
            break;
        case Op::Pop:
            if (d.dst.kind == Kind::Mem) {
                // A stack-relative destination uses the incremented RSP.
                // Keep both the load and store restartable on faults.
                const auto bytes = d.dst.width / 8;
                load(aux,cpu,reg(Rsp));
                mov(1,aux);
                read_memory(result,bytes);
                auto target = d;
                if (target.dst.mem.base == Rsp) target.dst.mem.disp += bytes;
                put(target,result);
                offset(aux,aux,bytes);
                store(aux,cpu,reg(Rsp));
            } else {
                pop(result,d.dst.width / 8,0);
                put(d,result);
            }
            break;
        default: alu(d, live); break;
        }
    }

public:
    std::vector<U> compile(std::span<const Decoded> block) {
        emit(0xa9bc7bfd); // stp x29,x30,[sp,#-64]!
        emit(0x910003fd); // mov x29,sp
        emit(0xa90153f3); // stp x19,x20,[sp,#16]
        emit(0xa9025bf5); // stp x21,x22,[sp,#32]
        emit(0xa90363f7); // stp x23,x24,[sp,#48]
        mov(cpu, 0);
        mov(frame, 1);
        for (const auto& d : block) {
            instruction(d, need_flags(block.subspan(retired + 1)));
            ++retired;
        }
        if (!branch(block.back().op)) {
            imm(9, block.back().next);
            store(9, cpu, rip_at);
        }
        imm(0, retired);
        for (auto at : failures) words[at] |= static_cast<U>(mark() - at);
        emit(0xa94363f7); // ldp x23,x24,[sp,#48]
        emit(0xa9425bf5); // ldp x21,x22,[sp,#32]
        emit(0xa94153f3); // ldp x19,x20,[sp,#16]
        emit(0xa8c47bfd); // ldp x29,x30,[sp],#64
        ret();
        return std::move(words);
    }
};

} // namespace

const X87Entry* x87_entries() noexcept {
    static constexpr auto table = make_x87_entries(std::make_index_sequence<x87::count>{});
    return table.data();
}

bool supported(const Decoded& d) {
    // The decoder validates LOCK and restricts it to memory RMW operations.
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
    // POPF can arm single stepping for the very next instruction.
    if (branch(d.op) || d.op == Op::Clflush || d.op == Op::Popf) return true;
    // A data store cannot modify a private, nonwritable code page.
    // Always redispatch for writable code and potentially aliased views.
    if (private_rx) return false;
    return d.op == Op::Push || d.op == Op::Pushf ||
        d.op == Op::Enter ||
        (d.dst.kind == Kind::Mem && d.op != Op::Cmp && d.op != Op::Test);
}

std::vector<std::uint32_t> lower(std::span<const Decoded> block) {
    if (block.empty()) throw std::logic_error("empty translation");
    if (auto loop = lower_loop(block); !loop.empty()) return loop;
    return Emitter{}.compile(block);
}

} // namespace transmute::win64::jit
