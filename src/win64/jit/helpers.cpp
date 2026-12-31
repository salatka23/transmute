#include "win64/jit/block.hpp"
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
    if (!fill) {
        n = run(from,n,fast_read);
        // Ascending iterations read what earlier ones wrote. Stop before that.
        if (to > from) n = std::min(n,to - from);
    }
    const auto done = n / bytes;
    if (!done) return 0;
    auto* out = f->flat_base + to;
    // x64 orders a string instruction as a whole with the accesses around it.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!fill) {
        std::memmove(out,f->flat_base + from,done * bytes);
        std::atomic_thread_fence(std::memory_order_acquire);
    } else if (bytes == 1 || from == std::rotr(from,8)) {
        std::memset(out,static_cast<int>(from & 255),done * bytes);
    } else {
        for (Va i = 0; i < done; ++i) std::memcpy(out + i * bytes,&from,bytes);
    }
    return done;
}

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
    return f;
}

} // namespace transmute::win64::jit
