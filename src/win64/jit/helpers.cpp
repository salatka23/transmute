#include "win64/jit/block.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/chain.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>

namespace transmute::win64::jit {
namespace {

// Never unwind a C++ exception through an unregistered MAP_JIT frame.
// Each access has a precise generated exit with the original guest RIP.
Va load(Frame* f, Va address, unsigned bytes) noexcept {
    Va result{};
    try {
        f->read(address,&result,bytes & ~load_for_update,bytes & load_for_update);
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
    }
    return result;
}

void store(Frame* f, Va address, Va value, unsigned bytes) noexcept {
    try {
        f->write(address,&value,bytes);
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
    }
}

constexpr Va cf = 1, pf = 4, af = 16, zf = 64, sf = 128, of = 2048;

// Materialize only status bits defined by this operation. The result is
// computed in the generated code. Carry uses wraparound and parity uses a
// nibble lookup, independently of the wider arithmetic in the oracle.
Va flags(Va old, unsigned tag, Va a, Va b, Va result) {
    const auto op = static_cast<Op>(tag >> 8);
    const auto bits = tag & 255;
    const Va sign = Va{1} << (bits - 1);
    const Va mask = sign + (sign - 1);
    a &= mask;
    result &= mask;
    Va changed = cf | pf | af | zf | sf | of;
    Va next = (result ? 0 : zf) | ((result & sign) ? sf : 0);
    if ((0x9669u >> ((result ^ (result >> 4)) & 15)) & 1) next |= pf;
    switch (op) {
    case Op::Inc: case Op::Add: case Op::Adc:
        if (result < a || (op == Op::Adc && result == a && (old & cf))) next |= cf;
        if (((result ^ a) & (result ^ b)) & sign) next |= of;
        next |= (result ^ a ^ b) & af;
        if (op == Op::Inc) changed &= ~cf;
        break;
    case Op::Sub: case Op::Cmp: case Op::Dec: case Op::Neg: case Op::Sbb:
        if (a < b || (op == Op::Sbb && a == b && (old & cf))) next |= cf;
        if (((a ^ b) & (a ^ result)) & sign) next |= of;
        next |= (result ^ a ^ b) & af;
        if (op == Op::Dec) changed &= ~cf;
        break;
    case Op::Imul: {
        const auto sx = [sign](Va v) { return std::bit_cast<std::int64_t>((v ^ sign) - sign); };
        const bool overflow = static_cast<__int128_t>(sx(a)) * sx(b) != sx(result);
        changed = cf | of;
        next = overflow ? changed : 0;
        break;
    }
    case Op::Rol: case Op::Ror: {
        const auto count = b & (bits == 64 ? 63 : 31);
        if (!count) return old;
        changed = cf;
        next = op == Op::Rol ? result & 1 : (result & sign) != 0;
        if (count == 1) {
            changed |= of;
            const bool other = op == Op::Rol ? next : (result & (sign >> 1)) != 0;
            if (((result & sign) != 0) != other) next |= of;
        }
        break;
    }
    case Op::Shl: case Op::Shr: case Op::Sar: {
        const auto count = b & (bits == 64 ? 63 : 31);
        if (!count) return old;
        changed = cf | pf | zf | sf;
        if (op == Op::Shl) {
            if (count <= bits) next |= (a >> (bits - count)) & 1;
        } else {
            if (op == Op::Sar && (a & sign)) a |= ~mask;
            next |= (a >> (count - 1)) & 1;
        }
        if (count == 1) {
            changed |= of;
            if ((a ^ result) & sign) next |= of;
        }
        break;
    }
    default: break; // logical operations clear AF, OF and CF
    }
    return (old & ~changed) | (next & changed);
}

Va apply(Va old, Va tag, Va lhs, Va rhs, Va carry) {
    if (tag & flag_immediate) rhs = static_cast<Va>(static_cast<std::int32_t>(tag >> 16));
    const auto op = static_cast<Op>((tag >> flag_op) & 255);
    const unsigned bits = 8u << (tag & flag_width), form = tag & flag_form;
    const unsigned call = (static_cast<unsigned>(op) << 8) | bits;
    const Va mask = bits == 64 ? ~Va{0} : (Va{1} << bits) - 1;
    switch (op) {
    case Op::Simd: { // an FCMP: less, equal, greater or unordered
        const auto nzcv = lhs >> 28;
        return (old & ~Va{0x8d5}) | (nzcv & 1 ? 0x45 : nzcv & 4 ? 0x40 : nzcv & 8 ? 1 : 0);
    }
    case Op::Inc: case Op::Dec: return flags(old,call,op == Op::Inc ? lhs - 1 : lhs + 1,1,lhs);
    case Op::Mul: return (old & ~(cf | of)) | (lhs & mask ? cf | of : 0); // the high half
    case Op::Bt: return (old & ~cf) | (lhs & cf);
    case Op::Add: case Op::Sub: case Op::Cmp: case Op::Neg: {
        rhs &= mask;
        const bool plus = op == Op::Add;
        if (form == flag_result) return flags(old,call,plus ? lhs - rhs : lhs + rhs,rhs,lhs);
        return flags(old,call,lhs,rhs,plus ? lhs + rhs : lhs - rhs);
    }
    case Op::Adc: case Op::Sbb:
        old = (old & ~cf) | carry;
        rhs &= mask;
        return flags(old,call,op == Op::Adc ? lhs - rhs - carry : lhs + rhs + carry,rhs,lhs);
    case Op::Imul: return flags(old,call,lhs,rhs & mask,lhs * rhs);
    case Op::Rol: case Op::Ror: return flags(old,call,0,rhs,lhs);
    case Op::Shl: case Op::Shr: case Op::Sar: {
        const auto a = lhs & mask;
        rhs &= bits == 64 ? 63 : 31;
        const auto value = op == Op::Shl ? a << rhs : op == Op::Shr ? a >> rhs :
            static_cast<Va>(std::bit_cast<std::int64_t>(a << (64 - bits)) >> (64 - bits) >> rhs);
        return flags(old,call,a,rhs,value);
    }
    default: return flags(old,call,0,0,lhs); // logic
    }
}

} // namespace

// The block can hold a flag operation in registers until something reads the
// flags or leaves. Most are overwritten before that and never get here.
void settle_flags(Frame* f, Cpu* cpu) noexcept {
    auto& s = f->state;
    if (!s.tag) return;
    // ADC and SBB replace every flag. As the only operation they have their
    // incoming carry in base_lhs, below another one in base_carry.
    if (s.tag & flag_based) cpu->rflags = apply(cpu->rflags,s.base_tag,s.base_lhs,s.base_rhs,s.base_carry);
    cpu->rflags = apply(cpu->rflags,s.tag,s.lhs,s.rhs,s.base_lhs);
    s.tag = 0;
}

Va repeat_string(Frame* f, Va to, Va from, Va count, unsigned bytes, unsigned fill) noexcept {
    // Bytes from `at` on whose pages all have the bit, at most n.
    const auto run = [f](Va at, Va n, std::uint8_t bit) {
        if (at >= flat_span) return Va{0};
        n = std::min(n,flat_span - at);
        Va done = 0;
        while (done < n && (__atomic_load_n(&f->flat_table[(at + done) / page_size],__ATOMIC_RELAXED) & bit))
            done += page_size - ((at + done) & (page_size - 1));
        return std::min(done,n);
    };
    auto n = run(to,count * bytes,fast_write);
    if (!fill) n = run(from,n,fast_read);
    const auto done = n / bytes;
    if (!done) return 0;
    auto* out = f->flat_base + to;
    // x64 orders a string instruction as a whole with the accesses around it.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!fill) {
        const auto* in = f->flat_base + from;
        const auto size = done * bytes, distance = to - from;
        // Ascending iterations read what earlier ones wrote, so a copy to
        // shortly after its source repeats the bytes between them.
        if (from >= to || distance >= size) {
            std::memmove(out,in,size);
        } else if (distance >= bytes) {
            for (Va at = 0; at < size;) {
                const auto chunk = std::min(size - at,distance + at);
                std::memcpy(out + at,in,chunk);
                at += chunk;
            }
        } else {
            for (Va at = 0; at < size; at += bytes) std::memmove(out + at,in + at,bytes);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
    } else if (bytes == 1 || from == std::rotr(from,8)) {
        std::memset(out,static_cast<int>(from & 255),done * bytes);
    } else {
        for (Va i = 0; i < done; ++i) std::memcpy(out + i * bytes,&from,bytes);
    }
    return done;
}

namespace {

using Code = a64::Code;
constexpr Code::U frame_register = regs::frame, zr = Code::zr;
constexpr unsigned scratch_at = offsetof(Frame,vector_scratch);

void land(Code& c, std::span<const std::size_t> branches) {
    for (const auto at : branches) {
        if ((c.words[at] & 0x7e000000) == 0x36000000) c.fix14(at,c.mark());
        else if ((c.words[at] & 0x7c000000) == 0x14000000) c.fix26(at,c.mark());
        else c.fix19(at,c.mark());
    }
}

// Branch away unless the pages of the first byte, at x1, and of the last one,
// at x17, have all these bits. No operand is longer than a page. Changes x16
// and x17.
void test_pages(Code& c, unsigned bits, std::vector<std::size_t>& refused) {
    c.rr(0x2a000000,16,1,17); // ORR
    c.lsr(16,16,std::countr_zero(flat_span));
    refused.push_back(c.cbnz(16));
    c.load(16,frame_register,offsetof(Frame,flat_table));
    for (const Code::U at : {17u,1u}) {
        c.lsr(17,at,12);
        c.emit(0x38716a11); // LDRB w17,[x16,x17]
        for (const unsigned bit : {fast_read,fast_write})
            if (bits & bit) refused.push_back(c.tbz(17,static_cast<Code::U>(std::countr_zero(bit))));
    }
}

// Continue at a trampoline for C++.
void leave_for(Code& c, std::size_t stub) {
    c.load(16,frame_register,offsetof(Frame,stubs));
    c.load(16,16,static_cast<Code::U>(stub));
    c.br(16);
}

// A chain can also be operating on private pages outside the flat mapping.
// Only its fast operand functions authorize reading the NativeFrame tail.
// Frame::ordinary() revokes that authorization before VM reentry. A service
// or a new batch changes the generation in the tag. Never cross a page or
// use a read hit as proof of write permission. Keep x0, x1, v1 and NZCV.
// x17 enters with the last byte and leaves with the host address.
void cached_page(Code& c, unsigned rights, std::vector<std::size_t>& miss) {
    c.rr(0x4a000000,16,1,17);
    c.lsr(16,16,12);
    miss.push_back(c.cbnz(16));
    c.lsr(16,1,47);
    miss.push_back(c.cbnz(16));
    c.load(16,frame_register,offsetof(Frame,stubs));
    c.load(16,16,offsetof(ArenaStubs,fast_load));
    c.load(17,frame_register,offsetof(Frame,load));
    c.rr(0x4a000000,16,16,17);
    miss.push_back(c.cbnz(16));
    c.fmov_to_vector(0,1);
    for (unsigned bit : {fast_read,fast_write}) {
        if (!(rights & bit)) continue;
        const bool write = bit == fast_write;
        c.extract(16,1,write ? write_tlb_bits : read_tlb_bits,12);
        c.load(17,frame_register,chain_at(write ? offsetof(ChainContext,write_tlb) :
                                                offsetof(ChainContext,read_tlb)));
        c.add(17,17,16,4);
        c.load(16,frame_register,chain_at(offsetof(ChainContext,tlb_tag_hi)));
        c.rr(0x2a400000 | (12 << 10),1,16,1); // ORR tag_hi, address, LSR #12
        c.ldp(16,17,17,0);
        c.rr(0x4a000000,16,16,1);
        c.fmov_from_vector(1,0);
        miss.push_back(c.cbnz(16));
    }
    c.and_mask(16,1,12);
    c.add(17,17,16);
}

const void* emit_scalar_access(JitArena& arena, unsigned kind) {
    Code c;
    const bool ordered = kind >= 12;
    const unsigned access = kind % 12, size = access & 3;
    const bool writes = access >= 8, update = access >= 4 && !writes;
    std::vector<std::size_t> refused;
    c.add_imm(17,1,(1u << size) - 1);
    test_pages(c,writes ? fast_write : update ? fast_read | fast_write : fast_read,refused);
    c.load(17,frame_register,offsetof(Frame,flat_base));
    if (ordered && writes) c.dmb_ish();
    c.emit((writes ? 0x38216a20u : 0x38616a20u) | (size << 30)); // STR or LDR x0,[x17,x1]
    if (ordered && !writes) c.dmb_ishld();
    c.mov(16,zr);
    c.ret();
    land(c,refused);
    // fast_load already probes single-page reads, but deliberately refuses
    // load_for_update. Two current hits prove both required permissions.
    if (update) {
        refused.clear();
        c.add_imm(17,1,(1u << size) - 1);
        cached_page(c,fast_read | fast_write,refused);
        c.mem(0x39400000u | (size << 30),0,17,0,1u << size);
        if (ordered) c.dmb_ishld();
        c.mov(16,zr);
        c.ret();
        land(c,refused);
    }
    leave_for(c,offsetof(ArenaStubs,flat_slow) + 8 * kind);
    return arena.publish(c.words);
}

// The bits of the descriptor in x0 are those of vector_access().
const void* emit_vector_access(JitArena& arena, bool calls) {
    Code c;
    std::vector<std::size_t> refused;
    const auto finish = [&] {
        c.mov(16,zr);
        c.ret();
    };
    const auto barrier = [&](bool writes) {
        const auto plain = c.tbz(0,std::countr_zero(ordered_vector));
        if (writes) c.dmb_ish();
        else c.dmb_ishld();
        c.fix14(plain,c.mark());
    };
    c.fmov_to_vector(1,17); // the PC
    c.extract(17,0,6);
    c.sub_imm(17,17,1);
    const auto loose = c.tbz(0,6);
    c.rr(0x0a000000,16,1,17); // AND
    refused.push_back(c.cbnz(16));
    c.fix14(loose,c.mark());
    c.add(17,17,1);
    const auto stores = c.tbnz(0,7);
    for (const bool writes : {false,true}) {
        if (writes) c.fix14(stores,c.mark());
        const auto masked = c.tbnz(0,9);
        std::vector<std::size_t> nonflat;
        test_pages(c,writes ? fast_write : fast_read,nonflat);
        c.load(17,frame_register,offsetof(Frame,flat_base));
        c.add(17,17,1);
        const auto transfer = c.mark();
        if (writes) barrier(true);
        for (int bit = 5; bit >= 0; --bit) {
            const auto next = bit ? c.tbz(0,static_cast<Code::U>(bit)) : 0;
            if (bit == 5) {
                c.ldp_q(0,1,writes ? frame_register : 17,writes ? scratch_at : 0);
                c.stp_q(0,1,writes ? 17 : frame_register,writes ? 0 : scratch_at);
            } else {
                static constexpr std::array<Code::U,5> loads{0x3d400000,0x7d400000,0xbd400000,0xfd400000,0x3dc00000};
                const auto load_word = loads[static_cast<unsigned>(bit)];
                if (writes) c.mem(0x3dc00000,0,frame_register,scratch_at,16);
                c.mem(writes ? load_word - 0x00400000 : load_word,0,17,0,1u << bit);
                if (!writes) c.mem(0x3d800000,0,frame_register,scratch_at,16);
            }
            if (!writes) barrier(false);
            if (bit == 2 && !writes) { // reserved MXCSR bits fault
                const auto other = c.tbz(0,8);
                c.fmov_from_vector(16,0,false);
                c.lsr(16,16,16,false);
                refused.push_back(c.cbnz(16));
                c.fix14(other,c.mark());
            }
            finish();
            if (bit) c.fix14(next,c.mark());
        }
        land(c,nonflat);
        c.extract(17,0,6);
        c.sub_imm(17,17,1);
        c.add(17,17,1);
        cached_page(c,writes ? fast_write : fast_read,refused);
        c.fix26(c.b(),transfer);

        // Check the span of selected lanes only. A 32-byte operand can
        // touch at most two pages, so both endpoints suffice, even for
        // sparse masks. Check before the first store, including split lanes.
        c.fix14(masked,c.mark());
        c.lsr(16,0,16,false);
        const auto any = c.cbnz(16);
        if (!writes) {
            c.zero_v(0);
            c.stp_q(0,0,frame_register,scratch_at);
        }
        finish(); // an empty mask cannot fault even at an invalid address
        c.fix19(any,c.mark());
        c.lsr(17,1,47);
        refused.push_back(c.cbnz(17)); // no wraparound adding lane offsets
        c.fmov_to_vector(0,1);
        c.emit(0x5ac01211); // CLZ w17,w16
        c.imm(1,32);
        c.rr(0x4b000000,17,1,17); // last active lane + 1
        c.fmov_from_vector(1,0);
        c.emit(0x5ac00210); // RBIT w16,w16
        c.emit(0x5ac01210); // CLZ w16,w16: first active lane
        const auto single = c.tbnz(0,11);
        if (!writes) refused.push_back(single); // no instruction loads selected bytes
        const auto wide = c.tbnz(0,10);
        for (const unsigned width : {4u,8u,1u}) {
            if (width == 1 && !writes) break;
            if (width != 4) c.fix14(width == 8 ? wide : single,c.mark());
            const auto shift = static_cast<Code::U>(std::countr_zero(width));
            c.add(17,1,17,shift);
            c.sub_imm(17,17,1);
            c.add(1,1,16,shift);
            std::vector<std::size_t> denied;
            test_pages(c,writes ? fast_write : fast_read,denied);
            c.fmov_from_vector(1,0);
            c.load(17,frame_register,offsetof(Frame,flat_base));
            c.add(17,17,1);
            const auto lanes = c.mark();
            if (writes) barrier(true);
            const Code::U load_word = width == 8 ? 0xf9400000 : width == 4 ? 0xb9400000 : 0x39400000;
            const Code::U store_word = load_word - 0x00400000;
            for (unsigned at = 0; at < (width == 1 ? 16u : 32u); at += width) {
                if (!writes) c.mov(16,zr);
                const auto skip = c.tbz(0,16 + at / width);
                if (writes) {
                    c.mem(load_word,16,frame_register,scratch_at + at,width);
                    c.mem(store_word,16,17,at,width);
                    c.fix14(skip,c.mark());
                } else {
                    c.mem(load_word,16,17,at,width);
                    c.fix14(skip,c.mark());
                    c.mem(store_word,16,frame_register,scratch_at + at,width);
                }
            }
            if (!writes) barrier(false);
            finish();
            land(c,denied);
            c.fmov_from_vector(1,0);
            // Never speculate a masked lane. A hit covering the entire
            // span permits the very same selected loads or stores.
            c.extract(17,0,6);
            c.sub_imm(17,17,1);
            c.add(17,17,1);
            cached_page(c,writes ? fast_write : fast_read,refused);
            c.fix26(c.b(),lanes);
        }
    }
    land(c,refused);
    if (calls) {
        c.fmov_from_vector(17,1);
        leave_for(c,offsetof(ArenaStubs,vector_slow));
    } else {
        c.imm(16,1);
        c.ret();
    }
    return arena.publish(c.words);
}

const void* emit_window(JitArena& arena, unsigned bits) {
    Code c;
    std::vector<std::size_t> refused;
    c.add(17,1,16);
    test_pages(c,bits,refused);
    c.load(16,frame_register,offsetof(Frame,flat_base));
    c.add(16,16,1);
    c.ret();
    land(c,refused);
    c.mov(16,zr);
    c.ret();
    return arena.publish(c.words);
}

struct SharedTables {
    AccessStubs access;
    std::array<Frame::StatusPair,2> status;
};

const SharedTables& shared_tables() {
    static JitArena arena(64 * 1024);
    static const SharedTables tables = [] {
        SharedTables result{};
        auto& s = result.access;
        for (unsigned kind = 0; kind < s.scalar.size(); ++kind) s.scalar[kind] = emit_scalar_access(arena,kind);
        s.vector = emit_vector_access(arena,true);
        s.try_vector = emit_vector_access(arena,false);
        for (unsigned kind = 0; kind < 2 * result.status.size(); ++kind) {
            std::array<std::uint32_t,2048> table{};
            const unsigned borrow = kind & 1;
            for (unsigned i = 0; i < 4096; ++i) {
                const unsigned nzcv = i >> 8;
                const unsigned status = ((nzcv >> 1) & 1) ^ borrow;
                const bool wrap = kind >= 2 && (i & 15) == (borrow ? 15u : 0u);
                const unsigned flags = status | ((nzcv & 12) << 4) | ((nzcv & 1) << 11) |
                    (wrap ? 16u : 0u) | ((std::popcount(i & 255) & 1) ? 0u : 4u);
                table[i / 2] |= flags << (16 * (i & 1));
            }
            auto& pair = result.status[kind / 2];
            (borrow ? pair.sub : pair.add) = arena.publish(table);
        }
        for (unsigned bits = 1; bits <= 3; ++bits) s.window[bits - 1] = emit_window(arena,bits);
        return result;
    }();
    return tables;
}

} // namespace

void Frame::reset_fast_io() noexcept {
    load = transmute::win64::jit::load;
    store = transmute::win64::jit::store;
}

Frame frame(Memory& memory, std::exception_ptr& error, Va budget) {
    Frame f{&memory, &error, load, store, flags, condition, 0, budget};
    const auto flat = memory.flat();
    f.flat_base = flat.base;
    f.flat_table = flat.table;
    f.stubs = &chain_stubs();
    const auto& tables = shared_tables();
    f.access = &tables.access;
    f.status = tables.status;
    return f;
}

} // namespace transmute::win64::jit
