#include "win64/x64/x87.hpp"
#include "win64/x64/binary80.hpp"

#include <bit>
#include <cstring>
#include <utility>

namespace transmute::win64::x87 {
namespace {

using U16 = std::uint16_t;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
constexpr U16 summary = 0x8080; // ES and busy mirror pending unmasked exceptions.

unsigned top(const X87State& f) { return (f.status >> 11) & 7; }

unsigned classify(Binary80 value) {
    const auto exponent = value.sign_exponent & 0x7fff;
    if (!exponent && !value.significand) return 1; // zero
    if (!exponent || exponent == 0x7fff || !(value.significand & integer_bit)) return 2; // special
    return 0; // normal
}

U16 control_word(unsigned raw) { return (raw & 0x1f3f) | 0x0040; }

void update_pending(X87State& f) {
    const bool pending = f.status & ~f.control & 63;
    f.status = (f.status & ~summary) | (pending ? summary : 0);
}

void wait(const Cpu& cpu) {
    const auto& f = cpu.x87;
    const unsigned pending = f.status & ~f.control & 63;
    if (!pending) return;
    constexpr U32 codes[]{0xc0000090,0xc000008d,0xc000008e,0xc0000091,0xc0000093,0xc000008f};
    const auto code = (pending & 1) && (f.status & 0x40) ? 0xc0000092 : codes[std::countr_zero(pending)];
    throw CpuFault(code,cpu.rip,"x87 pending floating-point exception");
}

// Intel SDM vol. 2, FXSAVE/FXRSTOR 64-bit layout. The tag bits identify
// physical registers, while payloads appear in logical ST(i) order.
// Bytes 464..511 belong to the caller and must never be overwritten.
template<std::size_t N>
struct Image {
    std::array<std::uint8_t,N> bytes{};
    template<class T> void put(unsigned offset, T value) {
        std::memcpy(bytes.data()+offset,&value,sizeof(T));
    }
    template<class T> T get(unsigned offset) const {
        T value;
        std::memcpy(&value,bytes.data()+offset,sizeof(T));
        return value;
    }
};

template<std::size_t N>
void encode_legacy(const Cpu& cpu, unsigned controls, Image<N>& image) {
    const auto& f = cpu.x87;
    image.put(0,f.control);
    image.put(2,f.status);
    image.put(6,f.opcode);
    const auto mask = controls & wide_pointer ? UINT64_MAX : UINT32_MAX;
    image.template put<U64>(8,f.ip & mask);
    image.template put<U64>(16,f.dp & mask);
    if (!(controls & wide_pointer)) {
        image.put(12,f.ip_selector);
        image.put(20,f.dp_selector);
    }
    image.put(24,cpu.mxcsr);
    image.template put<U32>(28,0xffff);
    for (unsigned i = 0; i < 8; ++i) {
        const auto reg = (top(f)+i) & 7;
        if (((f.tags >> (2*reg)) & 3) != 3) image.bytes[4] |= 1u << reg;
        image.put(32+i*16,f.regs[reg].significand);
        image.put(40+i*16,f.regs[reg].sign_exponent);
    }
    std::memcpy(image.bytes.data()+160,cpu.xmm,sizeof(cpu.xmm));
}

template<std::size_t N>
void decode_stack(X87State& f, unsigned controls, const Image<N>& image) {
    f.control = control_word(image.template get<U16>(0));
    f.status = image.template get<U16>(2);
    f.opcode = image.template get<U16>(6) & 0x7ff;
    const auto mask = controls & wide_pointer ? UINT64_MAX : UINT32_MAX;
    f.ip = image.template get<U64>(8) & mask;
    f.dp = image.template get<U64>(16) & mask;
    f.ip_selector = controls & wide_pointer ? 0 : image.template get<U16>(12);
    f.dp_selector = controls & wide_pointer ? 0 : image.template get<U16>(20);
    f.tags = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto reg = (top(f)+i) & 7;
        f.regs[reg] = {image.template get<U64>(32+i*16),image.template get<U16>(40+i*16)};
        const auto tag = (image.bytes[4] & (1u << reg)) ? classify(f.regs[reg]) : 3;
        f.tags |= tag << (2*reg);
    }
    update_pending(f);
}

void save(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 15) throw CpuFault(0xc0000005,cpu.rip,"misaligned FXSAVE area");
    Image<464> image;
    encode_legacy(cpu,controls,image);
    memory.write(at,image.bytes);
}

void restore(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 15) throw CpuFault(0xc0000005,cpu.rip,"misaligned FXRSTOR area");
    const auto image = memory.read<Image<464>>(at);
    const auto mxcsr = image.get<U32>(24);
    if (mxcsr & ~0xffffu) throw CpuFault(0xc0000005,cpu.rip,"FXRSTOR reserved MXCSR bits");
    decode_stack(cpu.x87,controls,image);
    cpu.mxcsr = mxcsr;
    std::memcpy(cpu.xmm,image.bytes.data()+160,sizeof(cpu.xmm));
}

// Intel SDM Vol. 1 sec. 13.7-8, 13.10. YMM_Hi128 is the only supported
// extended component, so it starts at offset 576 in both layouts.
// XSAVE and XSAVEOPT merge XSTATE_BV. XSAVEC replaces both header words.
constexpr U64 compact_bit = U64{1} << 63;
struct Components {
    std::array<Memory::Slice,6> pieces{};
    unsigned count{};

    Components(U64 requested, U64 present, bool saving, bool compact) {
        const auto active = requested & present;
        if (saving) pieces[count++] = compact ? Memory::Slice{512,16} : Memory::Slice{512,8,requested};
        if (active & 1) {
            pieces[count++] = {0,24};
            pieces[count++] = {32,128};
        }
        // Only standard format transfers MXCSR on a YMM-only request.
        // Neither restore form reads MXCSR_MASK.
        if (compact ? active & 2 : requested & 6) pieces[count++] = {24,saving ? 8u : 4u};
        if (active & 2) pieces[count++] = {160,256};
        if (active & 4) pieces[count++] = {576,256};
    }

    std::span<const Memory::Slice> ranges() const { return {pieces.data(),count}; }
};

// Intel SDM Vol. 1 sec. 13.6. Determine XINUSE from current state instead
// of instrumenting every register write. XSAVEC and XGETBV(1) include
// nonreset MXCSR when determining whether the SSE component is active.
U64 in_use(const Cpu& cpu, bool include_mxcsr) {
    constexpr std::array<std::uint8_t,256> zero{};
    U64 active = cpu.x87 == X87State{} ? 0 : 1;
    if ((include_mxcsr && cpu.mxcsr != 0x1f80) || std::memcmp(cpu.xmm,zero.data(),zero.size())) active |= 2;
    if (std::memcmp(cpu.ymm_hi,zero.data(),zero.size())) active |= 4;
    return active;
}

void save_extended(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 63) throw CpuFault(0xc0000005,cpu.rip,"misaligned XSAVE area");
    Image<xstate_size> image;
    encode_legacy(cpu,controls,image);
    std::memcpy(image.bytes.data()+576,cpu.ymm_hi,sizeof(cpu.ymm_hi));
    const bool compact = controls & compact_layout;
    const auto active = in_use(cpu,compact);
    const auto requested = cpu.gpr[Rax] & xcr0;
    image.put(512,active & requested);
    if (compact) image.put(520,compact_bit | requested);
    // XSAVEOPT and XSAVEC skip initial components. Conservatively treat
    // every non-initial component as modified, including after XRSTOR.
    const auto present = controls & (optimize_init | compact_layout) ? active : xcr0;
    memory.write_segments(at,image.bytes,Components(requested,present,true,compact).ranges());
}

void restore_extended(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 63) throw CpuFault(0xc0000005,cpu.rip,"misaligned XRSTOR area");
    Image<xstate_size> image;
    memory.read_segments(at,image.bytes,std::array{Memory::Slice{512,64}});
    const auto present = image.get<U64>(512);
    const auto layout = image.get<U64>(520);
    const bool compact = layout & compact_bit;
    if (compact) {
        if ((layout & ~(compact_bit | xcr0)) || (present & ~layout) ||
            image.get<std::array<U64,6>>(528) != std::array<U64,6>{})
            throw CpuFault(0xc0000005,cpu.rip,"invalid compacted XRSTOR header");
    } else if ((present & ~xcr0) || layout || image.get<U64>(528)) {
        throw CpuFault(0xc0000005,cpu.rip,"invalid standard XRSTOR header");
    }
    const auto requested = cpu.gpr[Rax] & xcr0;
    memory.read_segments(at,image.bytes,Components(requested,present,false,compact).ranges());
    const auto mxcsr = image.get<U32>(24);
    if (mxcsr & ~0xffffu) throw CpuFault(0xc0000005,cpu.rip,"XRSTOR reserved MXCSR bits");
    // All checks precede any architectural update. An absent, requested
    // vector component is restored from the zero-initialized staging area.
    if (requested & 1) {
        if (present & 1) decode_stack(cpu.x87,controls,image);
        else cpu.x87 = {};
    }
    if (compact) {
        if (requested & 2) cpu.mxcsr = present & 2 ? mxcsr : 0x1f80;
    } else if (requested & 6) cpu.mxcsr = mxcsr;
    if (requested & 2) std::memcpy(cpu.xmm,image.bytes.data()+160,sizeof(cpu.xmm));
    if (requested & 4) std::memcpy(cpu.ymm_hi,image.bytes.data()+576,sizeof(cpu.ymm_hi));
}

void initialize(X87State& f) {
    // The tags invalidate the old stack. FNINIT does not erase the raw
    // register payloads, which remain observable through a later save.
    f.control = 0x037f;
    f.status = f.opcode = 0;
    f.tags = 0xffff;
    f.ip = f.dp = 0;
    f.ip_selector = f.dp_selector = 0;
}

// Intel SDM vol. 1, protected-mode x87 state images, figures 8-9/8-10.
// The 16-bit layout omits the opcode. A full save appends eight 10-byte
// values in logical stack order without the padding used by FXSAVE.
void legacy(X87State& f, Memory& memory, Va at, unsigned bytes, bool full, bool store) {
    const auto header = bytes - (full ? 80 : 0);
    if (header != 14 && header != 28) throw std::logic_error("invalid x87 environment width");
    const unsigned stride = header/7;
    Image<108> image;
    if (store) {
        image.bytes.fill(0xff);
        image.put(0,f.control);
        image.put(stride,f.status);
        image.put(2*stride,f.tags);
        if (stride == 2) {
            image.put<U16>(6,f.ip);
            image.put<U16>(10,f.dp);
        } else {
            image.put<U32>(12,f.ip);
            image.put<U16>(18,f.opcode & 0x7ff);
            image.put<U32>(20,f.dp);
        }
        image.put(4*stride,f.ip_selector);
        image.put(6*stride,f.dp_selector);
        if (full) for (unsigned i = 0; i < 8; ++i) {
            const auto& value = f.regs[(top(f)+i) & 7];
            image.put(header+10*i,value.significand);
            image.put(header+10*i+8,value.sign_exponent);
        }
        // Keep the entire transfer restartable. A failing write cannot
        // mask a pending exception or discard the guest register stack.
        memory.write(at,image.bytes.data(),bytes);
        if (full) initialize(f);
        else {
            f.control |= 63;
            update_pending(f);
        }
        return;
    }
    memory.read(at,image.bytes.data(),bytes);
    f.control = control_word(image.get<U16>(0));
    f.status = image.get<U16>(stride);
    f.ip = stride == 2 ? image.get<U16>(6) : image.get<U32>(12);
    f.dp = stride == 2 ? image.get<U16>(10) : image.get<U32>(20);
    f.ip_selector = image.get<U16>(4*stride);
    f.dp_selector = image.get<U16>(6*stride);
    f.opcode = stride == 2 ? 0 : image.get<U16>(18) & 0x7ff;
    const auto tags = image.get<U16>(2*stride);
    f.tags = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto reg = (top(f)+i) & 7;
        if (full) f.regs[reg] = {image.get<U64>(header+10*i),image.get<U16>(header+10*i+8)};
        // Only empty/nonempty is restored from the saved tags. Every
        // nonempty value must be classified again from its actual bits.
        const auto kind = ((tags >> (2*reg)) & 3) == 3 ? 3 : classify(f.regs[reg]);
        f.tags |= kind << (2*reg);
    }
    update_pending(f);
}

unsigned tag(const X87State& f, unsigned index) { return (f.tags >> (2*index)) & 3; }

void set_tag(X87State& f, unsigned index, unsigned type) {
    const auto shift = 2*index;
    f.tags = (f.tags & ~(3u << shift)) | (type << shift);
}

void set_reg(X87State& f, unsigned index, Binary80 value) {
    f.regs[index] = value;
    set_tag(f,index,classify(value));
}

void set_top(X87State& f, unsigned index) {
    f.status = (f.status & ~0x3800) | ((index & 7) << 11);
}

void pop(X87State& f) {
    set_tag(f,top(f),3);
    set_top(f,top(f)+1);
}

void examine(X87State& f) {
    const auto index = top(f);
    const auto value = f.regs[index];
    const auto e = value.sign_exponent & 0x7fff;
    f.status &= ~(c0 | c1 | c2 | c3);
    if (value.sign_exponent & 0x8000) f.status |= c1;
    if (tag(f,index) == 3) f.status |= c3 | c0;
    else if (!e) f.status |= value.significand ? c3 | c2 : c3;
    else if (!(value.significand & integer_bit)) return; // unsupported
    else if (e == 0x7fff) f.status |= value.significand == integer_bit ? c2 | c0 : c0;
    else f.status |= c2;
}

Binary80 read_operand(Arithmetic& env, const Memory& memory, Va at, unsigned bits, bool integer) {
    if (bits == 80) {
        const auto data = memory.read<std::array<std::uint8_t,10>>(at);
        Binary80 value;
        std::memcpy(&value.significand,data.data(),8);
        std::memcpy(&value.sign_exponent,data.data()+8,2);
        return value;
    }
    U64 raw{};
    memory.read(at,&raw,bits/8);
    return integer ? env.load_integer(raw,bits) : env.load_real(raw,bits);
}

using Decimal = std::array<std::uint8_t,10>;

Binary80 load_decimal(const Arithmetic& env, const Memory& memory, Va at) {
    const auto bytes = memory.read<Decimal>(at);
    U64 magnitude = 0;
    for (unsigned i = 9; i-- > 0;)
        magnitude = magnitude*100 + 10*(bytes[i] >> 4) + (bytes[i] & 15);
    auto value = env.load_integer(magnitude,64);
    // FBLD uses only the sign bit of byte 9 and preserves negative zero.
    value.sign_exponent |= (bytes[9] & 0x80) << 8;
    return value;
}

Decimal store_decimal(Arithmetic& env, Binary80 value) {
    const bool minus = value.sign_exponent & 0x8000;
    const auto integer = env.store_integer(value,64,false);
    auto magnitude = minus ? 0-integer : integer;
    // The limit applies after rounding under RC. Intel SDM Vol. 1,
    // Table 4-4 defines the masked invalid result FFFFC000000000000000.
    if ((env.flags & invalid) || magnitude >= 1000000000000000000) {
        env.flags = invalid;
        return {0,0,0,0,0,0,0,0xc0,0xff,0xff};
    }
    Decimal result{};
    for (unsigned i = 0; i < 9; ++i) {
        result[i] = ((magnitude / 10 % 10) << 4) | (magnitude % 10);
        magnitude /= 100;
    }
    result[9] = minus ? 0x80 : 0;
    return result;
}

// An invalid (or denormal) operation with its exception unmasked records
// the fault in the environment. FWAIT or the next waiting x87 instruction
// reports it. FLD is special: a denormal still reaches the stack.
bool signal(X87State& f, unsigned flags, unsigned suppress = invalid | denormal) {
    if (flags & invalid) flags &= invalid | stack_fault | c1;
    else if (flags & ~f.control & denormal) flags = denormal;
    f.status |= flags;
    update_pending(f);
    return flags & ~f.control & suppress;
}

template<Action op>
void compute(X87State& f, U64& rflags, const Memory& memory, Va at, unsigned controls) {
    using enum Action;
    constexpr bool remainder = op == Remainder || op == IeeeRemainder;
    constexpr bool pop_result = op == Log || op == LogOnePlus || op == Arctangent;
    const auto i = top(f), other = (i + (remainder || pop_result || op == Scale ? 1 : controls)) & 7;
    const auto bits = (controls >> 12) & 255;
    const auto opcode = (controls >> 8) & 7;
    Arithmetic env(f.control);
    Binary80 rhs{};
    if (bits) rhs = read_operand(env,memory,at,bits,opcode == 2 || opcode == 6);
    else if constexpr (op != TestZero) rhs = f.regs[other];
    const bool empty = tag(f,i) == 3 || (!bits && op != TestZero && tag(f,other) == 3);
    if (empty) env.flags = invalid | stack_fault;
    if constexpr (pop_result) {
        const auto result = empty ? indefinite : op == Arctangent ? env.angle(f.regs[i],rhs) :
                            env.log_product(f.regs[i],rhs,op == LogOnePlus);
        if (signal(f,env.flags,invalid | denormal | divide_by_zero)) return;
        set_reg(f,other,result);
        pop(f);
    } else if constexpr (op == Scale) {
        const auto result = empty ? indefinite : env.scale(f.regs[i],rhs);
        if (!signal(f,env.flags)) set_reg(f,i,result);
    } else if constexpr (remainder) {
        const auto result = empty ? indefinite : env.remainder(f.regs[i],rhs,op == IeeeRemainder);
        constexpr unsigned conditions = c0 | c1 | c2 | c3;
        if (signal(f,env.flags & ~conditions)) return;
        f.status = (f.status & ~conditions) | (env.flags & conditions);
        set_reg(f,i,result);
    } else if constexpr (op == ConditionalMove) {
        constexpr unsigned masks[]{1,0x40,0x41,4};
        const bool test = rflags & masks[(controls >> 3) & 3];
        if (signal(f,env.flags)) return;
        if (empty) set_reg(f,i,indefinite);
        else if (test != (opcode == 3)) set_reg(f,i,rhs);
    } else if constexpr (op >= Compare && op <= TestZero) {
        constexpr bool quiet = op == CompareQuiet || op == CompareQuietPop || op == CompareQuietPopTwice ||
                               op == CompareQuietFlags || op == CompareQuietFlagsPop;
        const auto relation = empty ? 0x45 : env.compare(f.regs[i],rhs,quiet);
        if (signal(f,env.flags)) return;
        if constexpr (op >= CompareFlags && op <= CompareQuietFlagsPop)
            rflags = (rflags & ~U64{0x8d5}) | relation;
        else f.status = (f.status & ~(c0 | c2 | c3)) | (relation << 8);
        if constexpr (op == ComparePopTwice || op == CompareQuietPopTwice) pop(f);
        if constexpr (op == ComparePop || op == CompareQuietPop || op == ComparePopTwice ||
                      op == CompareQuietPopTwice || op == CompareFlagsPop || op == CompareQuietFlagsPop) pop(f);
    } else {
        static_assert(op >= Add && op <= ReverseDivide);
        constexpr auto operation = op == Add ? Math::Add : op == Multiply ? Math::Multiply :
            op == Subtract || op == ReverseSubtract ? Math::Subtract : Math::Divide;
        constexpr bool reverse = op == ReverseSubtract || op == ReverseDivide;
        const auto lhs = f.regs[i];
        const auto result = empty ? indefinite : env.binary(operation,reverse ? rhs : lhs,reverse ? lhs : rhs);
        if (signal(f,env.flags,invalid | denormal | divide_by_zero)) return;
        set_reg(f,bits || !opcode ? i : other,result);
        if (!bits && opcode == 6) pop(f);
    }
}

template<Action op>
void stack(X87State& f, Memory& memory, Va at, unsigned controls) {
    using enum Action;
    const auto i = top(f);
    const auto operand = controls & 7;
    const auto other = (i+operand) & 7;
    const auto bits = (controls >> 12) & 255;
    Arithmetic env(f.control);
    if constexpr (op == IncTop || op == DecTop) set_top(f,i + (op == IncTop ? 1 : 7));
    else if constexpr (op == Examine) examine(f);
    else if constexpr (op == Free || op == FreePop) {
        set_tag(f,other,3);
        if constexpr (op == FreePop) pop(f);
    } else if constexpr (op == Sine || op == Cosine || op == Tangent || op == SineCosine) {
        constexpr bool push = op == Tangent || op == SineCosine;
        constexpr auto operation = op == Sine ? Circular::Sine : op == Cosine ? Circular::Cosine :
                                   op == Tangent ? Circular::Tangent : Circular::SineCosine;
        const auto dest = (i+7) & 7;
        Arithmetic::CircularResult pair{indefinite,indefinite};
        if (push && tag(f,dest) != 3) env.flags = invalid | stack_fault | c1;
        else if (tag(f,i) == 3) env.flags = invalid | stack_fault;
        else pair = env.circular(operation,f.regs[i]);
        if (signal(f,env.flags) || (env.flags & c2)) return;
        f.status &= ~c2;
        set_reg(f,i,pair.result);
        if constexpr (push) {
            set_top(f,dest);
            set_reg(f,dest,pair.pushed);
        }
    } else if constexpr (op == Extract) {
        const auto dest = (i+7) & 7;
        Arithmetic::Parts parts{indefinite,indefinite};
        if (tag(f,dest) != 3) env.flags = invalid | stack_fault | c1;
        else if (tag(f,i) == 3) env.flags = invalid | stack_fault;
        else parts = env.extract(f.regs[i]);
        if (signal(f,env.flags,invalid | denormal | divide_by_zero)) return;
        set_reg(f,i,parts.exponent);
        set_top(f,dest);
        set_reg(f,dest,parts.significand);
    } else if constexpr (op == LoadReal || op == LoadInteger || op == LoadConstant ||
                         op == LoadReg || op == LoadDecimal) {
        Binary80 value;
        if constexpr (op == LoadConstant) value = env.constant(operand);
        else if constexpr (op == LoadDecimal) value = load_decimal(env,memory,at);
        else if constexpr (op == LoadReg) {
            value = f.regs[other];
            if (tag(f,other) == 3) env.flags = invalid | stack_fault;
        } else {
            value = read_operand(env,memory,at,bits,op == LoadInteger);
            // FLD m32/m64 converts a masked SNaN into a quiet NaN. An
            // m80 operand is transferred unchanged and does not set IE.
            if (env.flags & invalid) value.significand |= integer_bit >> 1;
        }
        const auto dest = (i+7) & 7;
        if (tag(f,dest) != 3) env.flags = invalid | stack_fault | c1;
        if (signal(f,env.flags,invalid)) return;
        set_top(f,dest);
        set_reg(f,dest,env.flags & stack_fault ? indefinite : value);
    } else {
        const bool empty = tag(f,i) == 3;
        const Binary80 value = empty ? indefinite : f.regs[i];
        // D9 D8+i has the FSTP register effect without stack underflow.
        const bool quiet_pop = op == PopReg && (controls & 0x7f8) == 0x1d8;
        if (empty && !quiet_pop && signal(f,invalid | stack_fault)) return;
        if constexpr (op == Exchange) {
            const bool missing = tag(f,other) == 3;
            if (missing && signal(f,invalid | stack_fault)) return;
            set_reg(f,i,missing ? indefinite : f.regs[other]);
            set_reg(f,other,value);
        } else if constexpr (op == StoreReg || op == PopReg) {
            set_reg(f,other,value);
            if constexpr (op == PopReg) pop(f);
        } else if constexpr (op == ChangeSign || op == Abs) {
            auto result = value;
            if (!empty) {
                if constexpr (op == Abs) result.sign_exponent &= 0x7fff;
                else result.sign_exponent ^= 0x8000;
            }
            set_reg(f,i,result);
        } else if constexpr (op == Round || op == SquareRoot || op == ExpMinusOne) {
            const auto result = op == Round ? env.round_integer(value) :
                                op == ExpMinusOne ? env.exp_minus_one(value) : env.square_root(value);
            if (!signal(f,env.flags)) set_reg(f,i,result);
        } else if constexpr (op == PopDecimal) {
            const auto digits = store_decimal(env,value);
            if (signal(f,env.flags,invalid)) return;
            memory.write(at,digits);
            pop(f);
        } else {
            static_assert(op == StoreReal || op == PopReal || op == StoreInteger ||
                          op == PopInteger || op == TruncateInteger);
            if (bits == 80) {
                std::array<std::uint8_t,10> bytes;
                std::memcpy(bytes.data(),&value.significand,8);
                std::memcpy(bytes.data()+8,&value.sign_exponent,2);
                memory.write(at,bytes);
            } else {
                const auto raw = op == StoreReal || op == PopReal ? env.store_real(value,bits) :
                    env.store_integer(value,bits,op == TruncateInteger);
                if (signal(f,env.flags,invalid | overflow | underflow)) return;
                memory.write(at,&raw,bits/8);
            }
            if constexpr (op != StoreReal && op != StoreInteger) pop(f);
        }
    }
}

template<Action op>
void execute(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    auto& f = cpu.x87;
    if constexpr (op == Action::Init) initialize(f);
    else if constexpr (op == Action::Clear) f.status &= 0x7f00;
    else if constexpr (op == Action::StatusAx)
        cpu.gpr[Rax] = (cpu.gpr[Rax] & ~U64{0xffff}) | f.status;
    else if constexpr (op == Action::StoreStatus) memory.write(at,f.status);
    else if constexpr (op == Action::StoreControl) memory.write(at,f.control);
    else if constexpr (op == Action::Save) save(cpu,memory,at,controls);
    else if constexpr (op == Action::Restore) restore(cpu,memory,at,controls);
    else if constexpr (op == Action::SaveExtended) save_extended(cpu,memory,at,controls);
    else if constexpr (op == Action::RestoreExtended) restore_extended(cpu,memory,at,controls);
    else if constexpr (op == Action::ReadXcr) {
        const auto selector = static_cast<U32>(cpu.gpr[Rcx]);
        if (selector > 1) throw CpuFault(0xc0000005,cpu.rip,"invalid XGETBV selector");
        cpu.gpr[Rax] = selector ? in_use(cpu,true) : xcr0;
        cpu.gpr[Rdx] = 0;
    } else if constexpr (op == Action::WriteXcr) {
        throw CpuFault(0xc0000096,cpu.rip,"privileged XSETBV instruction");
    } else if constexpr (op == Action::StoreEnvironment || op == Action::SaveLegacy)
        legacy(f,memory,at,controls >> 15,op == Action::SaveLegacy,true);
    else {
        wait(cpu);
        if constexpr (op == Action::LoadEnvironment || op == Action::RestoreLegacy) {
            legacy(f,memory,at,controls >> 15,op == Action::RestoreLegacy,false);
        } else if constexpr (op == Action::LoadControl) {
            f.control = control_word(memory.read<U16>(at));
            update_pending(f);
        } else if constexpr (op != Action::Wait) {
            // An unaligned m80 may cross a guest page. Stage the stack and
            // pointers until the checked transfer succeeds in its entirety.
            X87State next = f;
            next.ip = cpu.rip;
            next.ip_selector = guest_selector(SegmentRegister::Cs);
            next.opcode = controls & 0x7ff;
            if (controls >> 12) {
                next.dp = at;
                next.dp_selector = guest_selector(SegmentRegister::Ds);
            }
            if constexpr (op != Action::Noop) {
                next.status &= ~c1;
                if constexpr ((op >= Action::Add && op <= Action::IeeeRemainder) ||
                              op == Action::Scale || op == Action::Log || op == Action::LogOnePlus ||
                              op == Action::Arctangent)
                    compute<op>(next,cpu.rflags,memory,at,controls);
                else stack<op>(next,memory,at,controls);
            }
            f = next;
        }
    }
}

template<std::size_t... I>
constexpr auto make_primitives(std::index_sequence<I...>) {
    return std::array<Primitive,count>{execute<static_cast<Action>(I)>...};
}

} // namespace

LegacyRegisters legacy_registers(const Cpu& cpu) {
    Image<LegacyRegisters{}.size()> image;
    encode_legacy(cpu,0,image);
    return image.bytes;
}

void restore_legacy_registers(Cpu& cpu, const LegacyRegisters& registers) {
    auto& f = cpu.x87;
    const auto previous = f;
    decode_stack(f,0,Image<LegacyRegisters{}.size()>{registers});
    // A handler editing a legacy context cannot represent the upper halves
    // of the x87 pointers. Retain them only for unchanged addresses.
    if (f.ip == U32(previous.ip) && f.ip_selector == previous.ip_selector) f.ip = previous.ip;
    if (f.dp == U32(previous.dp) && f.dp_selector == previous.dp_selector) f.dp = previous.dp;
    // MMX sets every physical tag to valid even for special bit patterns.
    // Keep that distinction when the handler preserved the aliased register.
    for (unsigned r = 0; r < 8; ++r)
        if (tag(f,r) != 3 && tag(previous,r) != 3 && f.regs[r] == previous.regs[r])
            set_tag(f,r,tag(previous,r));
    std::memcpy(cpu.xmm,registers.data()+160,sizeof(cpu.xmm));
}

const std::array<Primitive,count> primitives = make_primitives(std::make_index_sequence<count>{});

} // namespace transmute::win64::x87
