#include "win64/jit/block.hpp"
#include "win64/jit/chain.hpp"

#include <bit>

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
    f.flat_slow = chain_stubs().flat_slow;
    return f;
}

} // namespace transmute::win64::jit
