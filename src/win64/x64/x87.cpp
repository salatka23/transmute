#include "win64/x64/x87.hpp"

#include <bit>
#include <cstring>
#include <utility>

namespace transmute::win64::x87 {
namespace {

using U16 = std::uint16_t;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
constexpr U64 integer_bit = U64{1} << 63;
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
struct Image {
    std::array<std::uint8_t,464> bytes{};
    template<class T> void put(unsigned offset, T value) {
        std::memcpy(bytes.data()+offset,&value,sizeof(T));
    }
    template<class T> T get(unsigned offset) const {
        T value;
        std::memcpy(&value,bytes.data()+offset,sizeof(T));
        return value;
    }
};

void save(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 15) throw CpuFault(0xc0000005,cpu.rip,"misaligned FXSAVE area");
    const auto& f = cpu.x87;
    Image image;
    image.put(0,f.control);
    image.put(2,f.status);
    image.put(6,f.opcode);
    const auto mask = controls & wide_pointer ? UINT64_MAX : UINT32_MAX;
    image.put<U64>(8,f.ip & mask);
    image.put<U64>(16,f.dp & mask);
    image.put(24,cpu.mxcsr);
    image.put<U32>(28,0xffff);
    for (unsigned i = 0; i < 8; ++i) {
        const auto reg = (top(f)+i) & 7;
        if (((f.tags >> (2*reg)) & 3) != 3) image.bytes[4] |= 1u << reg;
        image.put(32+i*16,f.regs[reg].significand);
        image.put(40+i*16,f.regs[reg].sign_exponent);
    }
    std::memcpy(image.bytes.data()+160,cpu.xmm,sizeof(cpu.xmm));
    memory.write(at,image.bytes);
}

void restore(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    if (at & 15) throw CpuFault(0xc0000005,cpu.rip,"misaligned FXRSTOR area");
    const auto image = memory.read<Image>(at);
    const auto mxcsr = image.get<U32>(24);
    if (mxcsr & ~0xffffu) throw CpuFault(0xc0000005,cpu.rip,"FXRSTOR reserved MXCSR bits");
    // All range and value checks precede any architectural update.
    auto& f = cpu.x87;
    f.control = control_word(image.get<U16>(0));
    f.status = image.get<U16>(2);
    f.opcode = image.get<U16>(6) & 0x7ff;
    const auto mask = controls & wide_pointer ? UINT64_MAX : UINT32_MAX;
    f.ip = image.get<U64>(8) & mask;
    f.dp = image.get<U64>(16) & mask;
    f.tags = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto reg = (top(f)+i) & 7;
        f.regs[reg] = {image.get<U64>(32+i*16),image.get<U16>(40+i*16)};
        const auto tag = (image.bytes[4] & (1u << reg)) ? classify(f.regs[reg]) : 3;
        f.tags |= tag << (2*reg);
    }
    update_pending(f);
    cpu.mxcsr = mxcsr;
    std::memcpy(cpu.xmm,image.bytes.data()+160,sizeof(cpu.xmm));
}

template<Action op>
void execute(Cpu& cpu, Memory& memory, Va at, unsigned controls) {
    auto& f = cpu.x87;
    if constexpr (op == Action::Init) {
        f.control = 0x037f;
        f.status = f.opcode = 0;
        f.tags = 0xffff;
        f.ip = f.dp = 0;
    } else if constexpr (op == Action::Clear) f.status &= 0x7f00;
    else if constexpr (op == Action::StatusAx)
        cpu.gpr[Rax] = (cpu.gpr[Rax] & ~U64{0xffff}) | f.status;
    else if constexpr (op == Action::StoreStatus) memory.write(at,f.status);
    else if constexpr (op == Action::StoreControl) memory.write(at,f.control);
    else if constexpr (op == Action::Save) save(cpu,memory,at,controls);
    else if constexpr (op == Action::Restore) restore(cpu,memory,at,controls);
    else {
        wait(cpu);
        if constexpr (op == Action::LoadControl) {
            f.control = control_word(memory.read<U16>(at));
            update_pending(f);
        }
    }
}

template<std::size_t... I>
constexpr auto make_primitives(std::index_sequence<I...>) {
    return std::array<Primitive,count>{execute<static_cast<Action>(I)>...};
}

} // namespace

const std::array<Primitive,count> primitives = make_primitives(std::make_index_sequence<count>{});

} // namespace transmute::win64::x87
