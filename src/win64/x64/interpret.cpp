#include "win64/x64/descriptors.hpp"
#include "win64/x64/features.hpp"
#include "win64/x64/simd.hpp"
#include "win64/x64/x87.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>

namespace transmute::win64 {
namespace {

using Word = std::uint64_t;
using Wide = __uint128_t;
constexpr Word cf = 1, pf = 4, af = 16, zf = 64, sf = 128, df = 1 << 10, of = 1 << 11;
constexpr Word status = cf | pf | af | zf | sf | of;

constexpr Word mask(unsigned bits) { return UINT64_MAX >> (64 - bits); }
constexpr Word top(unsigned bits) { return Word{1} << (bits - 1); }
constexpr Word extend(Word value, unsigned bits) { return (value ^ top(bits)) - top(bits); }

Word szp(Word result, unsigned bits) {
    return (result & top(bits) ? sf : 0) | (result ? 0 : zf) |
           (std::popcount(result & 255) % 2 == 0 ? pf : 0);
}

void merge(Word& flags, Word which, Word update) {
    flags = (flags & ~which) | update;
}

Word load(const Memory& memory, Word address, unsigned bits, bool update = false) {
    Word result{};
    if (update) memory.read_for_update(address, &result, bits / 8);
    else memory.read(address, &result, bits / 8);
    return result;
}

void store(Memory& memory, Word address, Word value, unsigned bits) {
    memory.write(address, &value, bits / 8);
}

Word get(const Cpu& cpu, const Memory& memory, const Decoded& d, const Operand& o) {
    switch (o.kind) {
    case Kind::Imm: return o.imm;
    case Kind::Reg: return (cpu.gpr[o.reg] >> (o.high ? 8 : 0)) & mask(o.width);
    case Kind::Mem: return load(memory, effective_address(cpu, d, o), o.width);
    default: throw std::logic_error("x64 invalid integer source");
    }
}

void write_reg(Cpu& cpu, unsigned index, Word value, unsigned bits, bool high = false) {
    auto& r = cpu.gpr[index];
    value &= mask(bits);
    if (bits >= 32) r = value;
    else if (high) r = (r & ~Word{0xff00}) | (value << 8);
    else r = (r & ~mask(bits)) | value;
}

void put(Cpu& cpu, Memory& memory, const Decoded& d, const Operand& o, Word v) {
    if (o.kind == Kind::Mem) store(memory, effective_address(cpu, d, o), v, o.width);
    else if (o.kind == Kind::Reg) write_reg(cpu, o.reg, v, o.width, o.high);
    else throw std::logic_error("x64 invalid integer destination");
}

// Carry and borrow use an extra bit. AF and OF follow the original inputs
// and final result, including when a carry-in wraps the second operand.
Word alu(Op op, Word a, Word b, unsigned bits, Word& flags) {
    const auto full = mask(bits);
    Word value{}, changed{};
    const auto carry = (op == Op::Adc || op == Op::Sbb) ? (flags & cf) : 0;
    switch (op) {
    case Op::Add: case Op::Adc: case Op::Inc: case Op::Xadd: {
        const auto sum = Wide{a} + b + carry;
        value = static_cast<Word>(sum) & full;
        if (sum >> bits) changed |= cf;
        if (~(a ^ b) & (a ^ value) & top(bits)) changed |= of;
        changed |= (a ^ b ^ value) & af;
        break;
    }
    case Op::Sub: case Op::Sbb: case Op::Cmp: case Op::Dec: case Op::Neg:
        value = (a - b - carry) & full;
        if (a < Wide{b} + carry) changed |= cf;
        if ((a ^ b) & (a ^ value) & top(bits)) changed |= of;
        changed |= (a ^ b ^ value) & af;
        break;
    case Op::Test: case Op::And: value = a & b; break;
    case Op::Or: value = a | b; break;
    case Op::Xor: value = a ^ b; break;
    default: throw std::logic_error("x64 invalid arithmetic operation");
    }
    if (op == Op::Inc || op == Op::Dec) changed = (changed & ~cf) | (flags & cf);
    merge(flags, status, changed | szp(value, bits));
    return value;
}

// Work only on temporary flags and register values until a possible memory
// fault has been ruled out. Locked RMW and memory XCHG commit as one transfer.
void modify(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto& dst = d.dst;
    const auto bits = dst.width;
    auto b = d.src.kind == Kind::None ? Word{1} : get(cpu, memory, d, d.src);
    auto flags = cpu.rflags;
    Word old{};
    auto address = dst.kind == Kind::Mem ? effective_address(cpu, d, dst) : Word{};
    if (d.op == Op::Bt || d.op == Op::Bts || d.op == Op::Btr || d.op == Op::Btc) {
        if (dst.kind == Kind::Mem && d.src.kind == Kind::Reg) {
            // Signed bit indices can select words preceding the base address.
            const auto displacement = std::bit_cast<std::int64_t>(extend(b, bits) & ~Word(bits - 1));
            const Word segment = dst.mem.segment_base(cpu);
            address += displacement / 8;
            if (dst.mem.addr32) address = segment + static_cast<std::uint32_t>(address - segment);
        }
        b = Word{1} << (b & (bits - 1));
    }
    auto transform = [&](Word a) -> Word {
        old = a;
        switch (d.op) {
        case Op::Xchg: return b;
        case Op::Cmpxchg: {
            const auto accumulator = cpu.gpr[Rax] & mask(bits);
            alu(Op::Cmp, accumulator, a, bits, flags);
            return accumulator == a ? b : a;
        }
        case Op::Not: return ~a & mask(bits);
        case Op::Neg: return alu(Op::Neg, 0, a, bits, flags);
        case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc:
            merge(flags, cf, (a & b) ? cf : 0);
            if (d.op == Op::Bts) return a | b;
            if (d.op == Op::Btr) return a & ~b;
            if (d.op == Op::Btc) return a ^ b;
            return a;
        default: return alu(d.op, a, b, bits, flags);
        }
    };
    if (dst.kind == Kind::Mem && (d.lock || d.op == Op::Xchg)) {
        memory.atomic_update(address, bits / 8, transform);
    } else {
        const bool update = d.op != Op::Cmp && d.op != Op::Test && d.op != Op::Bt;
        const Word value = transform(dst.kind == Kind::Mem ? load(memory, address, bits, update)
                                                           : get(cpu, memory, d, dst));
        if (update) {
            if (dst.kind == Kind::Mem) store(memory, address, value, bits);
            else {
                // Register XADD permits both operands to name the same register.
                if (d.op == Op::Xadd || d.op == Op::Xchg) put(cpu, memory, d, d.src, old);
                if (d.op != Op::Cmpxchg || (flags & zf)) put(cpu, memory, d, dst, value);
            }
        }
    }
    if (dst.kind == Kind::Mem && (d.op == Op::Xadd || d.op == Op::Xchg)) put(cpu, memory, d, d.src, old);
    if (d.op == Op::Cmpxchg && !(flags & zf)) write_reg(cpu, Rax, old, bits);
    cpu.rflags = flags;
}

void pair(Cpu& cpu, unsigned bits, Word low, Word high) {
    if (bits == 8) write_reg(cpu, Rax, (low & 0xff) | (high << 8), 16);
    else {
        write_reg(cpu, Rax, low, bits);
        write_reg(cpu, Rdx, high, bits);
    }
}

void multiply(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.src.width;
    const bool wide = d.dst.kind == Kind::None;
    const bool three = d.aux.kind != Kind::None;
    const auto rhs = get(cpu, memory, d, three ? d.aux : d.src);
    const auto lhs = wide ? cpu.gpr[Rax] & mask(bits) : get(cpu, memory, d, three ? d.src : d.dst);
    const auto signed_wide = [bits](Word v) -> Wide {
        return static_cast<Wide>(std::bit_cast<std::int64_t>(extend(v, bits)));
    };
    const bool sign = d.op == Op::Imul;
    const Wide product = sign ? signed_wide(lhs) * signed_wide(rhs) : Wide{lhs} * rhs;
    const Word low = static_cast<Word>(product) & mask(bits);
    const Word high = static_cast<Word>(product >> bits) & mask(bits);
    const bool overflow = sign ? product != signed_wide(low) : high != 0;
    if (wide) pair(cpu, bits, low, high);
    else put(cpu, memory, d, d.dst, low);
    // Only CF and OF are architecturally defined by IMUL and MUL.
    merge(cpu.rflags, cf | of, overflow ? cf | of : 0);
}

void divide(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.src.width;
    const auto full = mask(bits);
    const bool sign = d.op == Op::Idiv;
    Word divisor = get(cpu, memory, d, d.src);
    if (!divisor) throw CpuFault(0xc0000094, d.rip, "x64 #DE division by zero");
    const auto high = bits == 8 ? (cpu.gpr[Rax] >> 8) & 255 : cpu.gpr[Rdx] & full;
    Wide dividend = (Wide{high} << bits) | (cpu.gpr[Rax] & full);
    const bool negative = sign && (high & top(bits));
    const bool opposite = sign && (divisor & top(bits));
    // Unsigned magnitudes avoid signed overflow on minint128 / -1.
    if (negative) dividend = -dividend & (~Wide{} >> (128 - 2 * bits));
    if (opposite) divisor = -divisor & full;
    const bool negate = negative != opposite;
    const auto quotient = dividend / divisor;
    if (quotient > (sign ? top(bits) - !negate : full))
        throw CpuFault(0xc0000094, d.rip, "x64 #DE quotient overflow");
    const Word rem = dividend % divisor;
    pair(cpu, bits, negate ? -quotient : quotient, negative ? -rem : rem);
}

void shift(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.dst.width;
    const auto full = mask(bits);
    const bool two = d.op == Op::Shld || d.op == Op::Shrd;
    const auto count = get(cpu, memory, d, two ? d.aux : d.src) & (bits == 64 ? 63 : 31);
    const auto original = d.dst.kind == Kind::Mem
        ? load(memory, effective_address(cpu,d,d.dst), bits, true) : get(cpu, memory, d, d.dst);
    Word result = original, flags = cpu.rflags;
    const bool through = d.op == Op::Rcl || d.op == Op::Rcr;
    const bool rotate = through || d.op == Op::Rol || d.op == Op::Ror;
    const bool left = d.op == Op::Rol || d.op == Op::Rcl || d.op == Op::Shl || d.op == Op::Shld;
    if (rotate) {
        const auto n = count % (bits + through);
        // RCL/RCR rotate through CF as an additional bit. Use a one-bit
        // recurrence to make widths 8 through 65 equally well-defined.
        Word carry = flags & cf;
        for (Word i = 0; i < n; ++i) {
            const Word out = left ? result >> (bits - 1) : result & 1;
            const Word in = through ? carry : out;
            result = left ? ((result << 1) | in) & full : (result >> 1) | (in << (bits - 1));
            carry = out;
        }
        if (n || (count && !through)) {
            if (!n) carry = left ? result & 1 : result >> (bits - 1);
            merge(flags, cf, carry);
            if (count == 1) {
                const auto second = left ? carry : (result >> (bits - 2)) & 1;
                merge(flags, of, (second ^ (result >> (bits - 1))) ? of : 0);
            }
        }
    } else if (count) {
        Word carry{};
        if (two) {
            const auto other = get(cpu, memory, d, d.src);
            const Wide both = left ? (Wide{original} << bits) | other : (Wide{other} << bits) | original;
            result = static_cast<Word>(left ? (both << count) >> bits : both >> count) & full;
            carry = (both >> (left ? bits * 2 - count : count - 1)) & 1;
        } else if (left) {
            result = (original << count) & full;
            if (count <= bits) carry = (original >> (bits - count)) & 1;
        } else {
            const auto v = d.op == Op::Sar ? extend(original, bits) : original;
            result = d.op == Op::Sar ? std::bit_cast<std::int64_t>(v) >> count : v >> count;
            result &= full;
            carry = (v >> (count - 1)) & 1;
        }
        merge(flags, cf | sf | zf | pf, carry | szp(result, bits));
        if (count == 1) merge(flags, of, ((result ^ original) & top(bits)) ? of : 0);
    }
    put(cpu, memory, d, d.dst, result);
    cpu.rflags = flags;
}

Word bit_manipulation(Cpu& cpu, Memory& memory, const Decoded& d) {
    const unsigned bits = d.dst.width;
    const auto src = get(cpu,memory,d,d.src);
    if (d.op == Op::Adcx || d.op == Op::Adox) {
        const auto flag = d.op == Op::Adcx ? cf : of;
        const auto sum = Wide{get(cpu,memory,d,d.dst)} + src + bool(cpu.rflags & flag);
        merge(cpu.rflags,flag,(sum >> bits) ? flag : 0);
        return static_cast<Word>(sum);
    }
    if (d.op == Op::Mulx) {
        // Read both sources before committing either result. If the two
        // destinations alias, only the upper half is observable.
        const auto product = Wide{src} * (cpu.gpr[Rdx] & mask(bits));
        write_reg(cpu,d.aux.reg,static_cast<Word>(product),bits);
        return static_cast<Word>(product >> bits);
    }
    const auto extra = d.aux.kind != Kind::None ? get(cpu,memory,d,d.aux) : 0;
    const auto count = extra & (bits - 1);
    Word value{}, carry{};
    switch (d.op) {
    case Op::Rorx: return bits == 64 ? std::rotr(src,count) : std::rotr(std::uint32_t(src),count);
    case Op::Shlx: return src << count;
    case Op::Shrx: return src >> count;
    case Op::Sarx: return std::bit_cast<std::int64_t>(extend(src,bits)) >> count;
    case Op::Pdep: case Op::Pext: {
        // Walk bit positions in ascending order. Only selected positions
        // advance the index in the densely packed operand.
        unsigned packed{};
        for (unsigned i = 0; i < bits; ++i) if ((src >> i) & 1) {
            const auto from = d.op == Op::Pdep ? packed : i;
            const auto to = d.op == Op::Pdep ? i : packed;
            value |= ((extra >> from) & 1) << to;
            ++packed;
        }
        return value;
    }
    case Op::Bextr: {
        const unsigned start = extra & 255, length = (extra >> 8) & 255;
        if (start < bits && length) value = (src >> start) & mask(std::min(length,bits));
        merge(cpu.rflags,of | cf | zf,value ? 0 : zf);
        return value;
    }
    case Op::Bzhi: {
        const unsigned index = extra & 255;
        carry = index >= bits;
        value = carry ? src : src & ((Word{1} << index) - 1);
        break;
    }
    case Op::Andn: value = ~extra & src; break;
    case Op::Blsi: value = src & -src; carry = src != 0; break;
    case Op::Blsmsk: value = (src ^ (src-1)) & mask(bits); carry = src == 0; break;
    case Op::Blsr: value = src & (src-1); carry = src == 0; break;
    default: throw std::logic_error("x64 invalid bit manipulation operation");
    }
    // Preserve architecturally undefined AF/PF for deterministic replay.
    merge(cpu.rflags,of | cf | sf | zf,carry | (szp(value,bits) & (sf | zf)));
    return value;
}

void scan(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto value = get(cpu, memory, d, d.src);
    const auto bits = d.src.width;
    const auto leading = std::countl_zero(value) - (64 - bits);
    const auto trailing = value ? std::countr_zero(value) : bits;
    if (d.op == Op::Popcnt) {
        put(cpu, memory, d, d.dst, std::popcount(value));
        merge(cpu.rflags, status, value ? 0 : zf);
    } else if (d.op == Op::Bsf || d.op == Op::Bsr) {
        if (value) put(cpu, memory, d, d.dst, d.op == Op::Bsf ? trailing : bits - 1 - leading);
        merge(cpu.rflags, zf, value ? 0 : zf);
    } else {
        const Word result = d.op == Op::Lzcnt ? leading : trailing;
        put(cpu, memory, d, d.dst, result);
        merge(cpu.rflags, cf | zf, (value ? 0 : cf) | (result ? 0 : zf));
    }
}

void push(Cpu& cpu, Memory& memory, Word value, unsigned bits) {
    const auto sp = cpu.gpr[Rsp] - bits / 8;
    store(memory, sp, value, bits);
    cpu.gpr[Rsp] = sp;
}

// Intel SDM Vol. 2, ENTER. The display is copied in order and may
// overlap its source. A fault leaves RSP and RBP at the instruction start.
void enter(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.dst.width;
    const auto bytes = bits / 8;
    const auto bp = cpu.gpr[Rbp];
    const auto frame = cpu.gpr[Rsp] - bytes;
    store(memory,frame,bp,bits);
    auto sp = frame;
    for (Word i = 1; i < d.aux.imm; ++i) {
        const auto value = load(memory,bp-i*bytes,bits);
        sp -= bytes;
        store(memory,sp,value,bits);
    }
    if (d.aux.imm) {
        sp -= bytes;
        store(memory,sp,frame,bits);
    }
    sp -= d.src.imm;
    memory.check_write(sp,1);
    write_reg(cpu,Rbp,frame,bits);
    cpu.gpr[Rsp] = sp;
}

void pop(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.dst.width;
    const auto sp = d.op == Op::Leave ? cpu.gpr[Rbp] : cpu.gpr[Rsp];
    const auto value = load(memory, sp, bits);
    const auto next = sp + bits / 8;
    if (d.op == Op::Popf) {
        // Ring 3 cannot change IF, IOPL, VIP or VIF with POPF.
        const auto allowed = Word{0x244dd5} & mask(bits);
        merge(cpu.rflags, allowed, value & allowed);
    } else if (d.dst.kind == Kind::Mem) {
        auto updated = cpu;
        updated.gpr[Rsp] = next;
        put(updated, memory, d, d.dst, value);
    } else {
        cpu.gpr[Rsp] = next;
        put(cpu, memory, d, d.dst, value);
        return;
    }
    cpu.gpr[Rsp] = next;
}

// One REP iteration per step preserves the faulting RIP, precise count and
// index registers, and allows the engine to enforce its instruction budget.
Word string_step(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto bits = d.dst.width;
    const auto aw = d.addr32 ? 32 : 64;
    const auto count = cpu.gpr[Rcx] & mask(aw);
    if (d.rep && !count) return d.next;
    const Word delta = cpu.rflags & df ? -Word(bits / 8) : Word(bits / 8);
    const bool source = d.op == Op::Movs || d.op == Op::Lods || d.op == Op::Cmps;
    const bool compare = d.op == Op::Cmps || d.op == Op::Scas;
    const Word v = source ? get(cpu, memory, d, d.src) : cpu.gpr[Rax] & mask(bits);
    const Word other = compare ? get(cpu, memory, d, d.dst) : 0;
    if (d.op == Op::Lods) write_reg(cpu, Rax, v, bits);
    else if (!compare) put(cpu, memory, d, d.dst, v);
    if (source) write_reg(cpu, Rsi, cpu.gpr[Rsi] + delta, aw);
    if (d.op != Op::Lods) write_reg(cpu, Rdi, cpu.gpr[Rdi] + delta, aw);
    if (d.rep) {
        write_reg(cpu, Rcx, count - 1, aw);
        if (count > 1 && (!compare || (v == other) == (d.rep == 0xf3))) return d.rip;
    }
    // A fault in any later iteration must expose the flags from before
    // the REP instruction. Only publish the final comparison.
    if (compare) alu(Op::Cmp, v, other, bits, cpu.rflags);
    return d.next;
}

void cpuid(Cpu& cpu) {
    const auto leaf = static_cast<std::uint32_t>(cpu.gpr[Rax]);
    const auto subleaf = indexed_feature_leaf(leaf) ? static_cast<std::uint32_t>(cpu.gpr[Rcx]) : 0u;
    cpu.gpr[Rax] = cpu.gpr[Rbx] = cpu.gpr[Rcx] = cpu.gpr[Rdx] = 0;
    for (const auto& entry : feature_leaves) {
        if (entry.selector != leaf || entry.subleaf != subleaf) continue;
        cpu.gpr[Rax] = entry.values[0];
        cpu.gpr[Rbx] = entry.values[1];
        cpu.gpr[Rcx] = entry.values[2];
        cpu.gpr[Rdx] = entry.values[3];
        return;
    }
}

} // namespace

std::uint64_t effective_address(const Cpu& cpu, const Decoded& d, const Operand& o) {
    const auto& a = o.mem;
    Word result = a.disp;
    if (a.rip_relative) result += d.next;
    if (a.base != no_reg) result += cpu.gpr[a.base];
    if (a.index != no_reg) {
        const auto index = cpu.gpr[a.index];
        result += (d.op == Op::Xlat ? index & 255 : index) * a.scale;
    }
    if (a.addr32) result = static_cast<std::uint32_t>(result);
    if (d.op != Op::Lea) result += a.segment_base(cpu);
    return result;
}

bool condition(std::uint64_t flags, std::uint8_t cc) {
    const bool overflow = flags & of, carry = flags & cf, zero = flags & zf, sign = flags & sf;
    const std::array values{overflow, carry, zero, carry || zero, sign, bool(flags & pf),
                            sign != overflow, zero || (sign != overflow)};
    return values[(cc >> 1) & 7] != bool(cc & 1);
}

std::uint64_t read_tsc() noexcept {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ticks).count();
}

void interpret(Cpu& cpu, Memory& memory, const Decoded& d) {
    const auto read = [&](const Operand& o) { return get(cpu, memory, d, o); };
    const auto write = [&](Word value) { put(cpu, memory, d, d.dst, value); };
    const auto target = [&](Word value) {
        if (!canonical_address(value)) throw CpuFault(0xc0000005,d.rip,"x64 #GP noncanonical target");
        return value;
    };
    auto next = d.next;
    switch (d.op) {
    case Op::Nop: break;
    case Op::Mov: case Op::Movzx: case Op::Xlat: write(read(d.src)); break;
    case Op::Movsx: case Op::Cbw: write(extend(read(d.src), d.src.width)); break;
    case Op::Cwd: write((read(d.src) & top(d.src.width)) ? UINT64_MAX : 0); break;
    case Op::Lea: write(effective_address(cpu, d, d.src)); break;
    case Op::Add: case Op::Sub: case Op::Adc: case Op::Sbb: case Op::Cmp: case Op::Test:
    case Op::And: case Op::Or: case Op::Xor: case Op::Not: case Op::Neg: case Op::Inc: case Op::Dec:
    case Op::Xchg: case Op::Xadd: case Op::Cmpxchg: case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc:
        modify(cpu, memory, d);
        break;
    case Op::Imul: case Op::Mul: multiply(cpu, memory, d); break;
    case Op::Idiv: case Op::Div: divide(cpu, memory, d); break;
    case Op::Shl: case Op::Shr: case Op::Sar: case Op::Rol: case Op::Ror:
    case Op::Rcl: case Op::Rcr: case Op::Shld: case Op::Shrd:
        shift(cpu, memory, d);
        break;
    case Op::Bsf: case Op::Bsr: case Op::Tzcnt: case Op::Lzcnt: case Op::Popcnt:
        scan(cpu, memory, d);
        break;
    case Op::Adcx: case Op::Adox: case Op::Andn: case Op::Bextr: case Op::Blsi:
    case Op::Blsmsk: case Op::Blsr: case Op::Bzhi: case Op::Mulx: case Op::Pdep:
    case Op::Pext: case Op::Rorx: case Op::Sarx: case Op::Shlx: case Op::Shrx:
        write(bit_manipulation(cpu,memory,d));
        break;
    case Op::Crc32: {
        // Intel SDM CRC32 processes the least significant bit first,
        // with no initial or final complement. 0x82f63b78 is the reflected
        // Castagnoli polynomial, distinct from the ordinary ZIP CRC-32.
        auto remainder = static_cast<std::uint32_t>(read(d.dst));
        const auto source = read(d.src);
        for (unsigned bit = 0; bit < d.src.width; ++bit) {
            const bool feedback = (remainder ^ (source >> bit)) & 1;
            remainder = (remainder >> 1) ^ (feedback ? 0x82f63b78u : 0u);
        }
        write(remainder);
        break;
    }
    case Op::Movbe: case Op::Bswap: {
        const auto value = read(d.op == Op::Movbe ? d.src : d.dst);
        write(d.dst.width == 64 ? __builtin_bswap64(value) :
              d.dst.width == 32 ? __builtin_bswap32(value) : __builtin_bswap16(value));
        break;
    }
    case Op::Jmp: next = target(read(d.dst)); break;
    case Op::Jcc: if (condition(cpu.rflags, d.cc)) next = target(read(d.dst)); break;
    case Op::Setcc: write(condition(cpu.rflags, d.cc)); break;
    case Op::Cmov: {
        // CMOV always loads a memory source, even on the untaken path.
        const auto value = read(d.src);
        write(condition(cpu.rflags, d.cc) ? value : read(d.dst));
        break;
    }
    case Op::Call:
        next = target(read(d.dst));
        push(cpu, memory, d.next, 64);
        break;
    case Op::Ret:
        next = target(memory.read<Word>(cpu.gpr[Rsp]));
        cpu.gpr[Rsp] += 8 + d.src.imm;
        break;
    case Op::Push: push(cpu, memory, read(d.dst), d.dst.width); break;
    case Op::Pushf: push(cpu, memory, cpu.rflags & 0xfcffff, d.dst.width); break;
    case Op::Enter: enter(cpu,memory,d); break;
    case Op::Pop: case Op::Popf: case Op::Leave: pop(cpu, memory, d); break;
    case Op::Clc: cpu.rflags &= ~cf; break;
    case Op::Stc: cpu.rflags |= cf; break;
    case Op::Cmc: cpu.rflags ^= cf; break;
    case Op::Cld: cpu.rflags &= ~df; break;
    case Op::Std: cpu.rflags |= df; break;
    case Op::Lahf: write_reg(cpu, Rax, cpu.rflags & 0xd7, 8, true); break;
    case Op::Sahf: merge(cpu.rflags, 0xd5, (cpu.gpr[Rax] >> 8) & 0xd5); break;
    case Op::Movs: case Op::Stos: case Op::Lods: case Op::Cmps: case Op::Scas:
        next = string_step(cpu, memory, d);
        break;
    case Op::Loop: case Op::Jcxz: {
        const auto bits = d.addr32 ? 32 : 64;
        const auto n = (cpu.gpr[Rcx] - (d.op == Op::Loop)) & mask(bits);
        if (d.op == Op::Jcxz ? !n : n && (d.cc == 2 || bool(cpu.rflags & zf) == (d.cc == 1)))
            next = target(read(d.dst));
        if (d.op == Op::Loop) write_reg(cpu, Rcx, n, bits);
        break;
    }
    case Op::Lar: case Op::Lsl: case Op::Verr: case Op::Verw: {
        const auto selector = read(d.src);
        cpu.rflags &= ~zf;
        for (const auto& entry : flat_descriptors) {
            // All DPLs here permit any RPL. Keep the table indicator.
            if ((selector >> 2) != (entry.selector >> 2)) continue;
            if (d.op == Op::Verw && entry.code) break;
            if (d.op == Op::Lar) write(entry.access_rights());
            if (d.op == Op::Lsl) write(UINT32_MAX);
            cpu.rflags |= zf;
            break;
        }
        break;
    }
    case Op::Cpuid: cpuid(cpu); break;
    case Op::Rdpid: write(cpu.tsc_aux); break;
    case Op::Rdtsc: case Op::Rdtscp: {
        // RDTSCP waits for preceding loads before sampling the counter.
        if (d.op == Op::Rdtscp) std::atomic_thread_fence(std::memory_order_acquire);
        const Word ns = read_tsc();
        if (d.op == Op::Rdtscp) cpu.gpr[Rcx] = cpu.tsc_aux;
        cpu.gpr[Rax] = static_cast<std::uint32_t>(ns);
        cpu.gpr[Rdx] = ns >> 32;
        break;
    }
    case Op::Clflush: memory.flush_line(effective_address(cpu,d,d.src)); break;
    case Op::CmpxchgPair: {
        const auto at = effective_address(cpu,d,d.dst);
        const bool wide = d.dst.width == 128;
        if (wide && (at & 15)) throw CpuFault(0xc0000005,d.rip,"x64 misaligned CMPXCHG16B");
        const auto pair = [&](unsigned lo, unsigned hi) -> Memory::Pair {
            if (wide) return {cpu.gpr[lo],cpu.gpr[hi]};
            return {std::uint32_t(cpu.gpr[lo]) | (cpu.gpr[hi] << 32),0};
        };
        const auto expected = pair(Rax,Rdx);
        const auto old = memory.compare_exchange_pair(at,d.dst.width/8,expected,pair(Rbx,Rcx));
        if (old == expected) cpu.rflags |= zf;
        else {
            cpu.rflags &= ~zf;
            cpu.gpr[Rax] = wide ? old[0] : std::uint32_t(old[0]);
            cpu.gpr[Rdx] = wide ? old[1] : old[0] >> 32;
        }
        break;
    }
    case Op::Fence: std::atomic_thread_fence(std::memory_order_seq_cst); break;
    case Op::FastFail: throw CpuFault(0xc0000409, d.rip, "x64 INT 29h fast-fail");
    case Op::Privileged: throw CpuFault(0xc0000096, d.rip, "x64 privileged instruction");
    case Op::Int3: throw CpuFault(0x80000003, d.rip, "x64 INT3 breakpoint");
    case Op::Ud2: throw CpuFault(0xc000001d, d.rip, "x64 #UD illegal instruction");
    case Op::Simd: interpret_simd(cpu, memory, d); break;
    case Op::X87: {
        const auto& operand = d.dst.kind == Kind::Mem ? d.dst : d.src;
        const auto address = operand.kind == Kind::Mem ? effective_address(cpu,d,operand) : 0;
        x87::primitives.at(d.variant)(cpu,memory,address,d.aux.imm);
        break;
    }
    }
    cpu.rip = next;
}

} // namespace transmute::win64
