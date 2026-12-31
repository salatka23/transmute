#include "win64/abi/seh.hpp"
#include "win64/x64/x87.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace transmute::win64 {
namespace {

using Word = std::uint32_t;
using Byte = std::uint8_t;
constexpr Va address_limit = Va{1} << 47;
constexpr unsigned exception_handler = 1, termination_handler = 2, chained = 4;
constexpr std::size_t max_chain = 32;

[[noreturn]] void fail(const char* reason) {
    throw std::runtime_error(std::string("AMD64 SEH: ") + reason);
}

// Described by the public AMD64 CONTEXT and EXCEPTION_RECORD layouts. Keep
// wire offsets independent of the host ABI and of the in-process Cpu type.
template<std::size_t Size>
struct Record {
    std::array<Byte, Size> bytes{};
    template<class T>
    T get(std::size_t at) const {
        T value;
        std::memcpy(&value, bytes.data() + at, sizeof(T));
        return value;
    }
    template<class T>
    void put(std::size_t at, const T& value) {
        std::memcpy(bytes.data() + at, &value, sizeof(T));
    }
};

Va image_address(const SehModule& module, Va rva, Va size) {
    if (module.base >= address_limit || module.size > address_limit - module.base ||
        rva > module.size || size > module.size - rva)
        fail("unwind data outside image");
    return module.base + rva;
}

Va stack_address(Va start, Va displacement) {
    if (start >= address_limit || displacement >= address_limit - start)
        fail("invalid stack address");
    return start + displacement;
}

struct Function {
    Word start, end, unwind;
};
static_assert(sizeof(Function) == 12);

Function function_at(const Memory& memory, const SehModule& module, Va address) {
    const auto offset = address - module.dynamic_table;
    const bool dynamic = module.dynamic_table && offset < module.exceptions.size;
    if ((address & 3) && !dynamic) fail("invalid function entry");
    if (dynamic) {
        if (offset % sizeof(Function) || module.exceptions.size - offset < sizeof(Function))
            fail("misaligned dynamic function entry");
    } else {
        // Embedded chained records remain relative to ImageBase.
        if (address < module.base) fail("invalid function entry");
        image_address(module, address - module.base, sizeof(Function));
    }
    const auto f = memory.read<Function>(address);
    if (f.start >= f.end || f.end > module.size || (!f.unwind && !module.dynamic_table) || (f.unwind & 2))
        fail("invalid function entry");
    return f;
}

// A RUNTIME_FUNCTION a caller passes to RtlVirtualUnwind may live anywhere
// in guest memory, for example on the stack; its RVAs stay image-relative.
Function supplied_function(const Memory& memory, const SehModule& module, Va address) {
    // An entry inside the registered table must still be one of its records.
    if (module.dynamic_table && address - module.dynamic_table < module.exceptions.size)
        return function_at(memory, module, address);
    if (address & 3) fail("invalid function entry");
    const auto f = memory.read<Function>(address);
    if (f.start >= f.end || f.end > module.size || (!f.unwind && !module.dynamic_table) || (f.unwind & 2))
        fail("invalid function entry");
    return f;
}

// The Windows unwinder restores whichever general register an unwind code
// or epilog names. Hand-written stubs (for example a managed runtime's
// prestubs) push and save argument registers in their prologs.
bool restorable(unsigned reg) {
    return reg != Rsp;
}

void pop(const Memory& memory, SehFrame& frame, unsigned reg) {
    auto& sp = frame.caller.gpr[Rsp];
    frame.saved_gpr[reg] = sp;
    frame.caller.gpr[reg] = memory.read<Va>(sp);
    sp = stack_address(sp, 8);
}

void return_to_caller(const Memory& memory, SehFrame& frame, Va extra = 0) {
    auto& sp = frame.caller.gpr[Rsp];
    frame.caller.rip = memory.read<Va>(sp);
    sp = stack_address(sp, 8 + extra);
}

} // namespace

constexpr std::size_t context_written = 0x300;

void write_context(Memory& memory, Va address, const Cpu& cpu) {
    Record<context_size> record;
    record.put(0x30, Word{0x10000f}); // AMD64 control, integer, segments, floating point
    record.put(0x34, cpu.mxcsr);
    using enum SegmentRegister;
    record.put(0x38, std::array{guest_selector(Cs), guest_selector(Ds), guest_selector(Es),
                                guest_selector(Fs), guest_selector(Gs), guest_selector(Ss)});
    record.put(0x44, static_cast<Word>(cpu.rflags));
    record.put(0x78, cpu.gpr);
    record.put(0xf8, cpu.rip);
    record.put(0x100, x87::legacy_registers(cpu));
    // Write only what the flags describe: the header, integer and control
    // state and the 512-byte FltSave area ending at 0x300. The legacy
    // VectorRegister and debug tail is left alone, as RtlCaptureContext and
    // RtlUnwindEx do. Free Pascal's TContext ends before that tail, so a full
    // write overruns its caller's frame.
    memory.write(address, record.bytes.data(), context_written);
}

void read_context(const Memory& memory, Va address, Cpu& cpu, bool all) {
    const auto record = memory.read<Record<context_size>>(address);
    const auto flags = all ? Word{0x10000f} : record.get<Word>(0x30);
    if (!(flags & 0x100000)) {
        char text[96];
        std::snprintf(text, sizeof text, "expected AMD64 context at 0x%llx (flags 0x%x)",
                      static_cast<unsigned long long>(address), static_cast<unsigned>(flags));
        fail(text);
    }
    if (flags & 1) {
        cpu.rip = record.get<Va>(0xf8);
        cpu.gpr[Rsp] = record.get<Va>(0x98);
        cpu.rflags = record.get<Word>(0x44) | 2;
    }
    if (flags & 2) {
        for (unsigned i = 0; i < 16; ++i)
            if (i != Rsp) cpu.gpr[i] = record.get<Va>(0x78 + i * 8);
    }
    if (flags & 8) {
        cpu.mxcsr = record.get<Word>(0x34) & 0xffff;
        x87::restore_legacy_registers(cpu, record.get<x87::LegacyRegisters>(0x100));
    }
}

namespace {
// Intel SDM Vol. 1, 3.4.3: CF PF AF ZF SF TF DF OF, plus AC and ID. User mode
// always runs with IF set and IOPL zero.
constexpr Word user_flags = 0x240dd5, forced_flags = 0x202;

template<class T>
T load(std::span<const Byte, context_size> image, std::size_t at) {
    T value;
    std::memcpy(&value, image.data() + at, sizeof(T));
    return value;
}
}

void capture_context(const Cpu& cpu, unsigned flags, std::span<Byte, context_size> image) {
    using enum SegmentRegister;
    const auto put = [&](std::size_t at, const auto& value) { std::memcpy(image.data() + at, &value, sizeof(value)); };
    if (flags & context_flag::control) {
        put(0x38, guest_selector(Cs));
        put(0x42, guest_selector(Ss));
        put(0x44, static_cast<Word>((cpu.rflags & user_flags) | forced_flags));
        put(0x98, cpu.gpr[Rsp]);
        put(0xf8, cpu.rip);
    }
    if (flags & context_flag::integer) {
        for (unsigned i = 0; i < 16; ++i)
            if (i != Rsp) put(0x78 + i * 8, cpu.gpr[i]);
    }
    if (flags & context_flag::segments) {
        put(0x3a, std::array{guest_selector(Ds), guest_selector(Es), guest_selector(Fs), guest_selector(Gs)});
    }
    if (flags & context_flag::floating_point) {
        put(0x34, cpu.mxcsr);
        put(0x100, x87::legacy_registers(cpu));
    }
    if (flags & context_flag::debug_registers) std::memset(image.data() + 0x48, 0, 0x78 - 0x48);
}

void install_context(Cpu& cpu, unsigned flags, std::span<const Byte, context_size> image) {
    if (flags & context_flag::control) {
        cpu.rip = load<Va>(image, 0xf8);
        cpu.gpr[Rsp] = load<Va>(image, 0x98);
        cpu.rflags = (load<Word>(image, 0x44) & user_flags) | forced_flags;
    }
    if (flags & context_flag::integer) {
        for (unsigned i = 0; i < 16; ++i)
            if (i != Rsp) cpu.gpr[i] = load<Va>(image, 0x78 + i * 8);
    }
    if (flags & context_flag::floating_point) {
        cpu.mxcsr = load<Word>(image, 0x34) & 0xffff;
        x87::LegacyRegisters registers;
        std::memcpy(registers.data(), image.data() + 0x100, registers.size());
        x87::restore_legacy_registers(cpu, registers);
    }
}

Va xstate_area(const Memory& memory, Va context) {
    if (!(memory.read<std::uint32_t>(context + 0x30) & context_flag::xstate)) return 0;
    // CONTEXT_EX { CONTEXT_CHUNK All, Legacy, XState } at the end of CONTEXT.
    const auto ex = context + context_size;
    const auto offset = memory.read<std::int32_t>(ex + 16);
    const auto length = memory.read<std::uint32_t>(ex + 20);
    if (length < xstate_size || offset <= 0) return 0;
    const auto area = ex + static_cast<Va>(offset);
    return (area & 63) ? 0 : area;
}

void capture_xstate(Memory& memory, Va context, const Cpu& cpu) {
    const auto area = xstate_area(memory, context);
    if (!area) return;
    const auto requested = memory.read<std::uint64_t>(area);
    const auto stored = requested & 4;
    if (stored) memory.write(area + xstate_avx_offset, cpu.ymm_hi);
    memory.write<std::uint64_t>(area, stored);
    memory.write<std::uint64_t>(area + 8, 0); // standard (non-compacted) form
}

void install_xstate(const Memory& memory, Va context, Cpu& cpu) {
    const auto area = xstate_area(memory, context);
    if (!area || !(memory.read<std::uint64_t>(area) & 4)) return;
    memory.read(area + xstate_avx_offset, cpu.ymm_hi, sizeof(cpu.ymm_hi));
}

void write_exception_record(Memory& memory, Va address, const SehException& exception) {
    if (exception.arguments.size() > 15) fail("too many exception parameters");
    Record<exception_record_size> record;
    record.put(0, exception.code);
    record.put(4, exception.flags);
    record.put(8, exception.nested);
    record.put(16, exception.address);
    record.put(24, static_cast<Word>(exception.arguments.size()));
    for (std::size_t i = 0; i < exception.arguments.size(); ++i)
        record.put(32 + i * 8, exception.arguments[i]);
    memory.write(address, record.bytes);
}

SehException read_exception_record(const Memory& memory, Va address) {
    const auto record = memory.read<Record<exception_record_size>>(address);
    const auto count = record.get<Word>(24);
    if (count > 15) fail("too many exception parameters");
    SehException result{record.get<Word>(0), record.get<Word>(4), record.get<Va>(16), {}, record.get<Va>(8)};
    for (Word i = 0; i < count; ++i) result.arguments.push_back(record.get<Va>(32 + i * 8));
    return result;
}

namespace {

// Keep the checked record with its address for this lookup only. In
// particular, dynamically registered tables can change between unwinds.
struct FunctionEntry {
    Va address;
    Function function;
};

FunctionEntry find_function(const Memory& memory, const SehModule& module, Va pc) {
    const auto [rva, size] = module.exceptions;
    if (!size || pc < module.base || pc - module.base >= module.size) return {};
    if ((!module.dynamic_table && (rva & 3)) || size % sizeof(Function)) fail("invalid runtime function table");
    // An image's exception directory is DWORD aligned. A table registered
    // with RtlAddFunctionTable need not be (Windows accepts any address).
    const auto table = module.dynamic_table ? module.dynamic_table : image_address(module, rva, size);
    if ((!module.dynamic_table && (table & 3)) || table >= address_limit || size > address_limit - table)
        fail("invalid runtime function table address");
    const auto relative = pc - module.base;
    std::size_t lo = 0, hi = size / sizeof(Function);
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        const auto address = table + mid * sizeof(Function);
        const auto f = function_at(memory, module, address);
        if (relative < f.start) hi = mid;
        else if (relative >= f.end) lo = mid + 1;
        else return {address, f};
    }
    return {};
}

} // namespace

Va lookup_runtime_function(const Memory& memory, const SehModule& module, Va pc) {
    return find_function(memory, module, pc).address;
}

bool has_handler(const Memory& memory, const SehModule& module, Va pc) {
    const auto [entry, f] = find_function(memory, module, pc);
    if (!entry) return false;
    if (f.unwind & 1) return true; // the record of another entry
    return memory.read<Byte>(image_address(module, f.unwind, 4)) >> 3 & (exception_handler | termination_handler);
}

namespace {

// The start of the function that a chained unwind record belongs to.
Word primary_start(const Memory& memory, const SehModule& module, Function f) {
    for (unsigned depth = 0; depth < max_chain; ++depth) {
        if (f.unwind & 1) {
            f = function_at(memory, module, image_address(module, f.unwind & ~1u, sizeof(Function)));
            continue;
        }
        const auto header = memory.read<std::array<Byte, 4>>(image_address(module, f.unwind, 4));
        if (header[0] >> 3 != chained) break;
        const auto next = Va{f.unwind} + 4 + ((header[2] + 1) & ~1u) * 2;
        f = function_at(memory, module, image_address(module, next, sizeof(Function)));
    }
    return f.start;
}

// An x64 epilog may be interrupted after its stack adjustment or after any
// POP. Recognize the entire suffix before touching the emulated stack.
bool unwind_epilog(const Memory& memory, const SehModule& module, const Function& f,
                   unsigned frame_reg, SehFrame& frame) {
    const auto pc = frame.caller.rip;
    Record<64> code;
    const auto count = std::min<Va>(code.bytes.size(), module.base + f.end - pc);
    memory.fetch(pc, code.bytes.data(), count);
    const auto& b = code.bytes;
    std::size_t i = 0;
    auto sp = frame.caller.gpr[Rsp];
    if (count >= 4 && b[0] == 0x48 && (b[1] == 0x83 || b[1] == 0x81) && b[2] == 0xc4) {
        i = b[1] == 0x83 ? 4 : 7;
        if (i > count) return false;
        const auto amount = i == 4 ? code.get<std::int8_t>(3) : code.get<std::int32_t>(3);
        if (amount <= 0) return false;
        sp += amount;
    } else if (count >= 4 && (b[0] & 0xfe) == 0x48 && b[1] == 0x8d && (b[2] & 0x38) == 0x20) {
        // LEA RSP,[frame register + signed disp8/disp32].
        const unsigned reg = (b[2] & 7) + (b[0] & 1) * 8;
        if (!frame_reg || reg != frame_reg) return false;
        i = 3;
        if ((reg & 7) == 4 && b[i++] != 0x24) return false;
        const auto mode = b[2] >> 6;
        if ((mode != 1 && mode != 2) || i + (mode == 1 ? 1 : 4) > count) return false;
        const auto disp = mode == 1 ? code.get<std::int8_t>(i) : code.get<std::int32_t>(i);
        sp = frame.caller.gpr[reg] + disp;
        i += mode == 1 ? 1 : 4;
    }

    std::array<unsigned, 8> registers;
    std::size_t pops = 0;
    while (i < count && pops < registers.size()) {
        const bool prefix = (b[i] & 0xf0) == 0x40;
        const auto opcode = i + prefix;
        if (opcode >= count || (b[opcode] & 0xf8) != 0x58) break;
        const auto reg = (b[opcode] & 7) + (prefix ? (b[i] & 1) * 8 : 0);
        if (!restorable(reg)) return false;
        registers[pops++] = reg;
        i = opcode + 1;
    }
    if (i >= count) return false;
    unsigned extra = 0;
    if (b[i] == 0xc2 && i + 3 <= count) {
        extra = code.get<std::uint16_t>(i + 1);
    } else if ((b[i] == 0xeb || b[i] == 0xe9) && i + (b[i] == 0xeb ? 2 : 5) <= count) {
        const auto jump = b[i] == 0xeb ? code.get<std::int8_t>(i + 1) : code.get<std::int32_t>(i + 1);
        const auto target = pc + i + (b[i] == 0xeb ? 2 : 5) + jump;
        if (target >= module.base + f.start && target < module.base + f.end) return false;
        // A function split into chained parts also jumps between its parts.
        // Only a jump to the start of a function is a tail call.
        if (const auto entry = find_function(memory, module, target); entry.address) {
            const auto start = primary_start(memory, module, f);
            if (target != module.base + start &&
                primary_start(memory, module, entry.function) == start) return false;
        }
    } else if (b[i] != 0xc3 &&
               !(i + 2 <= count && b[i] == 0xf3 && b[i + 1] == 0xc3) &&
               !(i + 6 <= count && b[i] == 0xff && b[i + 1] == 0x25) &&
               !(i + 3 <= count && (b[i] & 0xf8) == 0x48 && b[i + 1] == 0xff &&
                 (b[i + 2] & 0xf8) == 0xe0)) {
        return false;
    }
    frame.caller.gpr[Rsp] = sp;
    for (std::size_t n = 0; n < pops; ++n) pop(memory, frame, registers[n]);
    return_to_caller(memory, frame, extra);
    return true;
}

struct Operation {
    Byte code, info, end;
    Word operand;
};

// Each primary opcode consumes one slot, plus zero to two operand slots.
// Parse the complete record before interpreting even a partial prolog.
using Operations = std::array<Operation, 255>; // CountOfCodes is one byte
std::span<const Operation> operations(const Memory& memory, Va at, unsigned version,
                                      Byte slots, Operations& result) {
    std::array<std::uint16_t, 255> data;
    memory.read(at, data.data(), slots * 2);
    unsigned count = 0;
    // Codes normally run from the end of the prolog backwards, but the
    // unwinder applies them in record order without requiring that.
    for (unsigned i = 0; i < slots;) {
        const auto slot = data[i++];
        const Byte code = (slot >> 8) & 15, info = slot >> 12, end = slot & 255;
        if (version == 2 && code == 6 && !count) continue; // epilog hints
        unsigned extra = 0;
        switch (code) {
        case 0:
        case 4:
        case 5:
            if (!restorable(info)) fail("invalid saved register");
            extra = code == 0 ? 0 : code - 3;
            break;
        case 1:
            if (info > 1) fail("invalid large allocation");
            extra = 1 + info;
            break;
        case 2:
        case 3:
            break;
        case 8:
        case 9:
            extra = code - 7; // XMM0-15; stubs also save argument registers
            break;
        case 10:
            if (info > 1 || i != slots) fail("invalid machine frame");
            break;
        default:
            fail("unsupported unwind opcode");
        }
        if (slots - i < extra) fail("truncated unwind operand");
        Word operand = extra ? data[i] : 0;
        if (extra == 2) operand |= Word{data[i + 1]} << 16;
        i += extra;
        result[count++] = {code, info, end, operand};
    }
    return {result.data(), count};
}

} // namespace

// https://learn.microsoft.com/cpp/build/exception-handling-x64
SehFrame virtual_unwind(const Memory& memory, const SehModule& module, const Cpu& cpu,
                        Va function_entry) {
    SehFrame frame;
    frame.caller = cpu;
    frame.establisher = cpu.gpr[Rsp];
    const auto entry = function_entry
        ? FunctionEntry{function_entry, supplied_function(memory, module, function_entry)}
        : find_function(memory, module, cpu.rip);
    frame.function_entry = entry.address;
    if (!entry.address) {
        return_to_caller(memory, frame);
        return frame;
    }

    auto& sp = frame.caller.gpr[Rsp];
    bool machine_frame = false;
    bool first = true;
    bool in_prolog = false;
    for (unsigned depth = 0; depth < max_chain; ++depth) {
        const auto f = depth ? function_at(memory, module, function_entry) : entry.function;
        if (f.unwind & 1) {
            function_entry = image_address(module, f.unwind & ~1u, sizeof(Function));
            continue;
        }
        const auto at = image_address(module, f.unwind, 4);
        const auto header = memory.read<std::array<Byte, 4>>(at);
        const unsigned version = header[0] & 7, flags = header[0] >> 3;
        const Byte prolog = header[1], slots = header[2];
        const unsigned fp = header[3] & 15, offset = (header[3] >> 4) * 16;
        if (version != 1 && version != 2) fail("unsupported unwind version");
        if (flags > chained || fp == Rsp || (!fp && offset))
            fail("invalid unwind header");
        const auto trailer = image_address(module, Va{f.unwind} + 4 + ((slots + 1) & ~1u) * 2,
                                           flags == chained ? 12 : flags ? 4 : 0);
        Operations storage;
        const auto codes = operations(memory, at + 4, version, slots, storage);
        const Va progress = first ? cpu.rip - (module.base + f.start) : 256;
        if (first) {
            in_prolog = progress < prolog;
            if (!in_prolog && progress < f.end - f.start && unwind_epilog(memory, module, f, fp, frame))
                return frame;
            // In a partially executed prolog the frame pointer may still be
            // the caller's. After SET_FPREG, use the fixed frame even when
            // the callee has made additional dynamic stack allocations.
            const bool established = !in_prolog || std::any_of(codes.begin(), codes.end(),
                [progress](const auto& op) { return op.code == 3 && op.end <= progress; });
            if (fp && established) {
                if (cpu.gpr[fp] < offset) fail("invalid frame pointer");
                frame.establisher = cpu.gpr[fp] - offset;
            }
        }
        for (const auto& [code, info, end, operand] : codes) {
            if (end > progress) continue;
            switch (code) {
            case 0:
                pop(memory, frame, info);
                break;
            case 1:
                if (!operand || (info && operand % 8)) fail("invalid stack allocation");
                sp = stack_address(sp, info ? operand : operand * 8);
                break;
            case 2:
                sp = stack_address(sp, 8 + info * 8);
                break;
            case 3:
                if (!fp) fail("missing frame pointer");
                sp = frame.establisher;
                break;
            case 4:
            case 5: {
                const auto saved = stack_address(frame.establisher, code == 4 ? operand * 8 : operand);
                frame.saved_gpr[info] = saved;
                frame.caller.gpr[info] = memory.read<Va>(saved);
                break;
            }
            case 8:
            case 9: {
                const auto saved = stack_address(frame.establisher, code == 8 ? operand * 16 : operand);
                frame.saved_xmm[info] = saved;
                memory.read(saved, frame.caller.xmm[info], 16);
                break;
            }
            case 10: {
                const auto saved = stack_address(sp, info * 8);
                frame.caller.rip = memory.read<Va>(saved);
                frame.caller.rflags = memory.read<Word>(saved + 16) | 2;
                sp = memory.read<Va>(saved + 24);
                machine_frame = true;
                break;
            }
            }
        }
        if (flags == chained) {
            if (machine_frame) fail("invalid machine frame chain");
            function_entry = trailer;
            first = false;
            continue;
        }
        if (!in_prolog && flags) {
            frame.flags = flags;
            const auto handler_rva = memory.read<Word>(trailer);
            // An RVA of zero is valid: CoreCLR registers its JIT code heaps
            // with the personality thunk itself as the table base.
            frame.handler = image_address(module, handler_rva, 1);
            frame.handler_data = trailer + 4;
        }
        if (!machine_frame) return_to_caller(memory, frame);
        return frame;
    }
    fail("cyclic or excessive unwind chain");
}

namespace {

struct Scope {
    Word start, end, routine, target;
    bool includes(Va rva) const { return start <= rva && rva < end; }
};
static_assert(sizeof(Scope) == 16);

std::vector<Scope> read_scopes(const Memory& memory, const SehModule& module, Va data) {
    const Va rva = data - module.base;
    const auto count = memory.read<Word>(image_address(module, rva, 4));
    if (count > 65536) fail("excessive C scope count");
    const auto address = image_address(module, rva + 4, count * sizeof(Scope));
    std::vector<Scope> scopes(count);
    if (count) memory.read(address, scopes.data(), count * sizeof(Scope));
    for (const auto& s : scopes) {
        if (s.start >= s.end || s.end > module.size || s.target >= module.size ||
            s.routine >= module.size || (!s.target && s.routine <= 1))
            fail("invalid C scope");
    }
    return scopes;
}

// Whether `pc` is a function that `is` recognizes, or an import thunk of one.
bool names(const Memory& memory, const std::function<bool(Va)>& is, Va pc) {
    if (!is) return false;
    if (is(pc)) return true;
    // COFF imports are commonly reached through a linker-generated
    // "jmp qword ptr [rip + disp32]" even when .xdata names the handler.
    std::array<Byte, 2> jump;
    memory.fetch(pc, jump.data(), jump.size());
    if (jump[0] != 0xff || jump[1] != 0x25) return false;
    std::int32_t disp;
    memory.fetch(pc + 2, &disp, sizeof(disp));
    return is(memory.read<Va>(pc + 6 + disp));
}
bool c_specific(const Memory& memory, const SehCallbacks& hooks, Va pc) {
    return names(memory, hooks.is_c_specific, pc);
}

struct Handler {
    SehModule module;
    Cpu context;
    SehFrame frame;
    bool is_c{};
};

struct Dispatch {
    Memory& memory;
    const SehException& exception;
    const SehCallbacks& hooks;
    Va context, record, pointers, dispatcher, walk_context, history{};

    Va invoke(Va pc, std::initializer_list<Va> args) const {
        if (!hooks.invoke) fail("missing guest callback bridge");
        return hooks.invoke(pc, std::span(args.begin(), args.size()));
    }

    Word language_handler(const Handler& h, Va target = 0, bool unwinding = false,
                          const Cpu* frame_context = nullptr) const {
        write_context(memory, walk_context, frame_context ? *frame_context : h.context);
        const auto& f = h.frame;
        const std::array<Va, 10> fields{h.context.rip, h.module.base, f.function_entry,
            f.establisher, target, walk_context, f.handler, f.handler_data, history, 0};
        memory.write(dispatcher, fields);
        return static_cast<Word>(invoke(f.handler,
            {record, f.establisher, unwinding ? walk_context : context, dispatcher}));
    }

    bool resume(Cpu& cpu) const {
        if (exception.flags & 1) fail("cannot resume noncontinuable exception");
        read_context(memory, context, cpu);
        return true;
    }

    // Only the second pass performs cleanups. A rejected filter or a
    // continue-execution request must not execute a __finally funclet.
    //
    // At the target frame RtlUnwindEx hands the language handler the context
    // it is about to install, already holding TargetIp and ReturnValue, and
    // resumes in that context as the handler leaves it. GCC's SEH
    // personality installs its landing pad and exception registers there.
    void cleanup(const std::vector<Handler>& pending, const Handler& current, Va target,
                 Cpu* resume_context = nullptr) const {
        for (const auto& h : pending) {
            const bool last = h.frame.establisher == current.frame.establisher;
            if (h.is_c) {
                for (const auto& scope : read_scopes(memory, h.module, h.frame.handler_data)) {
                    if (scope.target || !scope.includes(h.context.rip - h.module.base)) continue;
                    if (last && scope.includes(target - h.module.base)) continue;
                    invoke(h.module.base + scope.routine, {1, h.frame.establisher});
                }
            } else {
                memory.write(record + 4, exception.flags | 2u | (last ? 0x20u : 0u));
                const bool install = last && resume_context;
                const auto disposition = language_handler(h, target, true, install ? resume_context : nullptr);
                if (install) read_context(memory, walk_context, *resume_context);
                if (disposition != 1) {
                    char text[160];
                    std::snprintf(text, sizeof text, "unsupported termination disposition %u from handler 0x%llx at pc 0x%llx",
                                  static_cast<unsigned>(disposition), static_cast<unsigned long long>(h.frame.handler),
                                  static_cast<unsigned long long>(h.context.rip));
                    fail(text);
                }
            }
        }
    }

    bool search(Cpu& cpu) const {
        Cpu cursor = cpu;
        std::vector<Handler> pending;
        for (unsigned depth = 0; cursor.rip && depth < 4096; ++depth) {
            const auto module = hooks.lookup(cursor.rip);
            if (!module && !(memory.rights(cursor.rip) & Execute)) {
                if (hooks.guarded_bridge && hooks.guarded_bridge(cursor)) {
                    cleanup(pending, Handler{}, cursor.rip);
                    cpu = cursor;
                    cpu.gpr[Rax] = 0;
                    return true;
                }
                if (hooks.unwind_bridge && hooks.unwind_bridge(cursor)) continue;
                return false;
            }
            // Guest-generated code can be a leaf without a PE registration.
            const auto view = module.value_or(SehModule{});
            const auto frame = virtual_unwind(memory, view, cursor);
            if (frame.handler) {
                Handler h{view, cursor, frame, c_specific(memory, hooks, frame.handler)};
                if (frame.flags & termination_handler) pending.push_back(h);
                if (frame.flags & exception_handler) {
                    if (!h.is_c) {
                        const auto disposition = language_handler(h);
                        if (!disposition) return resume(cpu);
                        if (disposition != 1) {
                            char text[160];
                            std::snprintf(text, sizeof text, "unsupported exception disposition %u from handler 0x%llx at pc 0x%llx",
                                          static_cast<unsigned>(disposition), static_cast<unsigned long long>(h.frame.handler),
                                          static_cast<unsigned long long>(h.context.rip));
                            fail(text);
                        }
                    } else {
                        for (const auto& scope : read_scopes(memory, view, frame.handler_data)) {
                            if (!scope.target || !scope.includes(cursor.rip - view.base)) continue;
                            const auto filter = scope.routine <= 1 ? static_cast<int>(scope.routine)
                                : static_cast<std::int32_t>(invoke(view.base + scope.routine,
                                                                   {pointers, frame.establisher}));
                            if (filter < 0) return resume(cpu);
                            if (!filter) continue;
                            const auto target = view.base + scope.target;
                            if (!(memory.rights(target) & Execute)) fail("invalid scope jump target");
                            cleanup(pending, h, target);
                            cpu = cursor;
                            cpu.gpr[Rax] = exception.code;
                            cpu.rip = target;
                            return true;
                        }
                        if (names(memory, hooks.is_noexcept, frame.handler)) {
                            hooks.terminate();
                            fail("terminate returned");
                        }
                    }
                }
            }
            if (frame.caller.gpr[Rsp] <= cursor.gpr[Rsp]) fail("nonprogressing exception walk");
            cursor = frame.caller;
        }
        if (cursor.rip) fail("excessive exception depth");
        return false;
    }
};

} // namespace

bool dispatch_seh(Cpu& cpu, Memory& memory, const SehException& exception,
                  const SehCallbacks& callbacks, Va scratch, std::size_t scratch_size) {
    if (scratch_size < seh_scratch_size || (scratch & 15) || scratch > address_limit - seh_scratch_size)
        fail("invalid dispatch scratch");
    if (!callbacks.lookup) fail("missing module lookup");
    const Dispatch d{memory, exception, callbacks, scratch, scratch + 0x4d0, scratch + 0x570,
                     scratch + 0x580, scratch + 0x600};
    write_context(memory, d.context, cpu);
    write_exception_record(memory, d.record, exception);
    memory.write(d.pointers, std::array<Va, 2>{d.record, d.context});
    return d.search(cpu);
}

void unwind_seh(Cpu& cpu, Memory& memory, const SehException& exception,
                const SehCallbacks& callbacks, Va scratch, Va target_frame, Va target_ip,
                Va result, Va record, Va history) {
    if ((scratch & 15) || scratch > address_limit - seh_scratch_size || !callbacks.lookup)
        fail("invalid unwind scratch");
    if (target_frame && ((target_frame & 7) || target_frame < cpu.gpr[Rsp] ||
                         target_frame >= address_limit))
        fail("invalid target frame");
    if (!record) {
        record = scratch + 0x4d0;
        write_exception_record(memory, record, exception);
    }
    const Dispatch d{memory, exception, callbacks, scratch, record, scratch + 0x570,
                     scratch + 0x580, scratch + 0x600, history};
    Cpu cursor = cpu;
    std::vector<Handler> pending;
    const auto unreachable = [&](Va establisher) {
        char text[128];
        std::snprintf(text,sizeof text,"unreachable target frame 0x%llx (at rip 0x%llx rsp 0x%llx frame 0x%llx)",
                      static_cast<unsigned long long>(target_frame),static_cast<unsigned long long>(cursor.rip),
                      static_cast<unsigned long long>(cursor.gpr[Rsp]),static_cast<unsigned long long>(establisher));
        fail(text);
    };
    // The target may be a leaf, or own a dynamic stack allocation below
    // the fixed frame. Always compare against the unwind establisher.
    for (unsigned depth = 0; depth < 4096; ++depth) {
        const auto module = callbacks.lookup(cursor.rip);
        if (!module && !(memory.rights(cursor.rip) & Execute)) {
            if (callbacks.unwind_bridge && callbacks.unwind_bridge(cursor)) continue;
            if (target_frame) unreachable(0);
            Handler exit{};
            d.cleanup(pending, exit, 0);
            fail("exit unwind reached the guest thread boundary");
        }
        const auto view = module.value_or(SehModule{});
        const auto frame = virtual_unwind(memory, view, cursor);
        if (target_frame && frame.establisher > target_frame) unreachable(frame.establisher);
        Handler h{view, cursor, frame, false};
        if (frame.handler && (frame.flags & termination_handler)) {
            h.is_c = c_specific(memory, callbacks, frame.handler);
            pending.push_back(h);
        }
        if (frame.establisher == target_frame) {
            // A language handler at the target frame may take control itself:
            // a managed runtime passes a sentinel TargetIp it never resumes.
            // Otherwise reject a bad destination before any cleanup runs.
            const bool language = frame.handler && (frame.flags & termination_handler) && !h.is_c;
            if (!language && !(memory.rights(target_ip) & Execute) && exception.code != 0x80000029u)
                fail("invalid unwind destination");
            // Resume in the target frame's own context, as RtlUnwindEx does.
            Cpu resume = cursor;
            resume.gpr[Rax] = result;
            resume.rip = target_ip;
            d.cleanup(pending, h, target_ip, &resume);
            cpu = resume;
            return;
        }
        if (frame.caller.gpr[Rsp] <= cursor.gpr[Rsp]) fail("nonprogressing unwind");
        cursor = frame.caller;
    }
    fail("excessive unwind depth");
}

} // namespace transmute::win64
