#include "win64/jit/integer.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/chain.hpp"
#include "win64/jit/neon.hpp"
#include "win64/jit/loop.hpp"
#include "win64/x64/x87.hpp"
#include "win64/x64/simd.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <memory_resource>
#include <new>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace transmute::win64::jit {

void emit_status_bits(a64::Code& c, unsigned cpu, unsigned frame, unsigned value, bool subtract,
                      bool unit, std::optional<unsigned> carry) {
    c.load(9,cpu,offsetof(Cpu,rflags));
    c.read_nzcv(10);
    static_assert(sizeof(Frame::StatusPair) == 24);
    const int at = offsetof(Frame,status) + unit * sizeof(Frame::StatusPair);
    if (subtract) c.ldp(17,16,frame,at + 8);
    else c.ldp(16,17,frame,at);
    c.insert(10,value,8,20);
    c.lsr(10,10,20);
    c.emit(0x786a7a0a); // LDRH w10,[x16,x10,LSL #1]
    if (carry) c.insert(10,*carry,1,0);
    c.rr(0x0a200000,9,9,17);
    c.rr(0x2a000000,9,9,10);
}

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

bool logical(Op op) { return op == Op::Test || op == Op::And || op == Op::Or || op == Op::Xor; }
bool rotates(Op op) { return op == Op::Rol || op == Op::Ror; }
bool shifts(Op op) { return op == Op::Shl || op == Op::Shr || op == Op::Sar; }
bool steps(Op op) { return op == Op::Inc || op == Op::Dec; }
bool strings(Op op) {
    return op == Op::Movs || op == Op::Lods || op == Op::Stos || op == Op::Cmps || op == Op::Scas;
}

// What NZCV holds. Sign has just N and Z of the result, Zero just Z, and Float
// is the result of an FCMP.
enum class Nzcv : std::uint8_t { None, Sub, Add, Logic, IncDec, Sign, Zero, Float };

Nzcv nzcv_for(Op op) {
    switch (op) {
    case Op::Sub: case Op::Cmp: case Op::Neg: return Nzcv::Sub;
    case Op::Add: return Nzcv::Add;
    case Op::Test: case Op::And: case Op::Or: case Op::Xor: return Nzcv::Logic;
    case Op::Inc: case Op::Dec: return Nzcv::IncDec;
    default: return Nzcv::None;
    }
}

// Map an x64 condition code (0..15) directly onto an A64 condition code when
// NZCV still reflects the preceding producer. Returns -1 if cpu.rflags is needed.
int map_nzcv_cc(Nzcv kind, unsigned cc) {
    // P / NP are in NZCV only after an FCMP.
    if (kind == Nzcv::None || ((cc == 10 || cc == 11) && kind != Nzcv::Float)) return -1;
    if (kind == Nzcv::Sub) {
        // SUBS: N=SF, Z=ZF, V=OF, C=!CF (borrow is C==0).
        static constexpr std::array<int, 16> kSub{
            6, 7, 3, 2, 0, 1, 9, 8, 4, 5, -1, -1, 11, 10, 13, 12
        };
        return kSub[cc];
    }
    if (kind == Nzcv::Add) {
        // ADDS: N=SF, Z=ZF, V=OF, C=CF. BE (CF||ZF) and A (!CF&&!ZF) have no single A64 cc.
        static constexpr std::array<int, 16> kAdd{
            6, 7, 2, 3, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12
        };
        return kAdd[cc];
    }
    if (kind == Nzcv::Logic) {
        // ANDS/CMN(0,val): N=SF, Z=ZF, C=0 (CF=0), V=0 (OF=0).
        static constexpr std::array<int, 16> kLogic{
            6, 7, 2, 3, 0, 1, 0, 1, 4, 5, -1, -1, 4, 5, 13, 12
        };
        return kLogic[cc];
    }
    if (kind == Nzcv::Sign || kind == Nzcv::Zero) {
        if (cc == 4 || cc == 5) return static_cast<int>(cc - 4);
        return kind == Nzcv::Sign && (cc == 8 || cc == 9) ? static_cast<int>(cc - 4) : -1;
    }
    if (kind == Nzcv::Float) {
        // Unordered sets ZF, PF and CF, less sets CF and equal sets ZF.
        static constexpr std::array<int, 16> kFloat{
            -1, -1, 11, 10, -1, -1, 13, 12, -1, -1, 6, 7, -1, -1, -1, -1
        };
        return kFloat[cc];
    }
    // IncDec: preserves CF; only non-CF, non-PF conditions map directly.
    static constexpr std::array<int, 16> kIncDec{
        6, 7, -1, -1, 0, 1, -1, -1, 4, 5, -1, -1, 11, 10, 13, 12
    };
    return kIncDec[cc];
}

// FCMP sets Z on ordered equality and V on unordered. x86 sets ZF
// on either, and clears both SF and OF so LE is the same predicate.
bool float_equality(Nzcv kind, unsigned cc) {
    return kind == Nzcv::Float && (cc / 2 == 2 || cc / 2 == 7);
}

// A standalone register loop with no reads of the previous iteration's
// flags can use the normal pin allocator and inline flag settlement. No
// memory means x14/x15 are free for the iteration grant and countdown.
bool counted_loop(std::span<const Decoded> block) {
    const auto& jump = block.back();
    if (block.size() < 2 || jump.op != Op::Jcc || jump.dst.kind != Kind::Imm ||
        jump.dst.imm != block.front().rip || !canonical_address(jump.dst.imm)) return false;
    const auto body = block.first(block.size() - 1);
    if (!defines_status(body.back().op) || map_nzcv_cc(nzcv_for(body.back().op),jump.cc) < 0) return false;
    return std::ranges::all_of(body,[](const Decoded& d) {
        return (defines_status(d.op) || d.op == Op::Mov || d.op == Op::Lea) &&
            d.dst.kind == Kind::Reg && d.dst.width >= 32 && !may_fault(d) && !d.lock;
    });
}

// Stop at any observable flags use or potential fault. Partial flag writes
// (INC/DEC, shifts, IMUL) cannot by themselves kill the preceding status.
bool need_flags(std::span<const Decoded> block, std::size_t& next) {
    for (; next < block.size(); ++next) {
        const auto& d = block[next];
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

// An operation whose status flags are not computed yet. The registers keep
// their values until something reads the flags, or a later operation replaces
// them, which costs nothing. See ChainState for the forms.
struct Held {
    Op op{};
    std::uint8_t bits{}, form{};
    std::uint8_t lhs{31}, rhs{31}, carry{31}; // host registers
    bool immediate{};                         // value is rhs
    std::int64_t value{};

    // Whether no earlier flag survives it.
    bool replaces_all() const {
        return defines_status(op) || op == Op::Adc || op == Op::Sbb || op == Op::Simd;
    }
    bool uses(unsigned r) const { return lhs == r || rhs == r || carry == r; }
    // The flags that others than INC and DEC change, as bits CF, SF:ZF:PF, OF.
    unsigned writes(bool surely) const {
        if (op == Op::Bt) return 1;
        if (op == Op::Imul || op == Op::Mul) return 5;
        const unsigned most = rotates(op) ? 5 : 7;
        if (!immediate) return surely ? 0 : most;
        return value == 1 ? most : most & 3;
    }
    Va tag(bool based) const {
        Va t = static_cast<Va>(std::countr_zero(unsigned{bits}) - 3) | form | (static_cast<Va>(op) << flag_op);
        if (immediate) t |= flag_immediate | (static_cast<Va>(static_cast<std::uint32_t>(value)) << 16);
        if (!steps(op) || based) t |= flag_carry;
        return based ? t | flag_based : t;
    }
    bool operator==(const Held&) const = default;
};

// The state of the status flags. With count zero they are in Cpu::rflags if
// `settled`, and otherwise as Frame::state says. The first held operation may
// leave some of those flags, the second one always leaves some of the first.
struct Flags {
    unsigned count{};
    bool settled{}; // Frame::state is empty
    std::array<Held,2> held{};
    bool operator==(const Flags&) const = default;
};

// Where the 128 bits of an XMM register or a YMM upper half are. The low 4 or 8
// bytes may be in a register of their own, with zeros above them. That avoids
// an insertion after each scalar operation.
struct Half {
    enum State : std::uint8_t { Memory, Register, Zero } state{};
    std::uint8_t reg{}, low{}, low_bytes{};
    bool dirty{};     // Cpu does not have the value of `state`
    bool low_dirty{}; // nor the low bytes
    bool uses(unsigned v) const { return (state == Register && reg == v) || (low_bytes && low == v); }
    bool operator==(const Half&) const = default;
};
using Halves = std::array<Half,32>; // XMM0..15, then the upper halves

// Memory instructions name an operand of a fixed-size read or write.
constexpr unsigned reads = 1, writes = 2;

// An operand of an integer operation.
struct Source {
    a64::Code::U reg{a64::Code::zr};
    bool immediate{};
    std::int64_t value{};
};

// Guest registers map to host registers as in regs.hpp. Inside a block:
//   x0, x1, x9, x10, x16, x17  scratch. x1 has a guest address during its access.
//   x11                        checked stack or structure range
//   x12, x13                   R14/R15, or extra ranges in the ten-pin layout
//   x13                        guard_window instead, in code that uses it
//   x14, x15                   flat_table (or a held operand) and flat_base
//   x21..x24                   R10..R13, or held operands in the ten-pin layout
//   v0..v7, v16..v18           scratch
//   v8..v15                    linked XMM homes
//   v19..v31                   cached vectors
// The emitters in integer.cpp use x9..x15 and x21..x24 freely. Before one runs,
// detach() empties all of those.
class Emitter final : public IntegerCode {
public:
    std::vector<DirectExit> exits;

    // The standalone prologue is emitted last, once the saved registers
    // are known. Copy it first instead of rotating the whole code buffer.
    void copy_to(std::vector<U>& out) {
        // A linked body is already in publication order. Recycle the
        // caller's previous buffer when it can hold another such block.
        if (!prologue && out.capacity() >= words.size() && out.capacity() <= 16384) {
            words.swap(out);
            return;
        }
        out.reserve(words.size());
        const auto start = words.begin() + prologue;
        out.assign(start,words.end());
        if (prologue) out.insert(out.end(),words.begin(),start);
    }

    void compile(std::span<const Decoded> instructions, bool is_linked, bool is_ordered, bool is_guest, Guard guard,
                 bool carefully, bool count_iterations) {
        block = instructions;
        linked = is_linked;
        ordered = is_ordered;
        guest = is_guest;
        counted = count_iterations;
        if (guard == Guard::On && (!linked || ordered))
            throw std::logic_error("guarded accesses in the wrong kind of code");
        // A few long or crowded blocks need far branches and no state that
        // lasts beyond one instruction. So if every single instruction fits,
        // any block does. Such code has no guarded accesses either, whose
        // positions have just 16 bits.
        bool try_loop = true, try_extended = linked && !carefully;
        for (careful = carefully;;) {
            guard_mode = careful && guard == Guard::On ? Guard::Avoid : guard;
            reset();
            try {
                return lower_block(try_loop,try_extended);
            } catch (const Retry&) {
                if (careful) throw std::logic_error("A64 block does not fit");
                if (extended) try_extended = false;
                else if (linked && loop_head) try_loop = false;
                else careful = true;
            }
        }
    }

private:
    struct Retry {};
    // Branches that go to the same place, and an access that does if it faults.
    struct Sites {
        std::array<std::size_t,6> at{};
        unsigned count{};
        std::size_t fault{};
        std::size_t window{}; // one-based index of a deferred CBZ
        void add(std::size_t branch) { at.at(count++) = branch; }
    };
    // Consecutive integer instructions can share the same vector state.
    struct SavedHalves {
        Halves values;
        U dirty;
    };
    // What a fault has to write back, and where it happened.
    struct Snapshot {
        Flags flags;
        const SavedHalves* halves{};
        Va rip{};
        std::size_t retired{};
        bool fp_replay{}, transfer_frame{};
        std::size_t stub{};
        bool operator==(const Snapshot& other) const {
            return retired == other.retired && rip == other.rip && fp_replay == other.fp_replay &&
                transfer_frame == other.transfer_frame && flags == other.flags && halves == other.halves;
        }
    };
    // Both registers of a scaled address can advance independently, or
    // even be the same register. Only full-width, unsegmented addresses.
    struct Base {
        U reg, index, scale;
        constexpr Base(U r = no_reg, U i = no_reg, U s = 1) : reg(r), index(i), scale(i == no_reg ? 1 : s) {
            // [a+b] and [b+a] share both the check and the host pointer.
            if (i != no_reg && s == 1 && i < r) std::swap(reg,index);
        }
        bool operator==(const Base&) const = default;
        U factor(U g) const { return (reg == g) + (index == g ? scale : 0); }
    };
    // A range of guest memory at [lo, hi) from the current value of a Base
    // that one check found to be plain memory in one or two pages.
    // The host register has the address of its start, or zero if it is not.
    // A guarded one may be any memory below guard_bits. If it is not `tested`
    // each access faults after a failed check, and stores have to be aligned.
    struct Window {
        bool open{};
        Base base{};
        std::int64_t lo{}, hi{};
        unsigned rights{};
        U align{1}; // that the start is known to have
        unsigned used{};
        bool guarded{}, tested{true};
    };
    // One guest memory operand, either in a window or at an address in a register.
    struct Access {
        U bytes{};
        bool window{};
        U host{}, at{};
        U address{};
        bool constant{}; // the address is low, aligned and does not cross a page
        Base base{};
        std::int64_t disp{};
        bool guarded{}, tested{true}; // as in Window
    };
    // A sequence of vector instructions with native floating point. FPSR shows
    // at its end whether x64 could have had another result, more exceptions or
    // a fault. If so, or if a load is not of plain memory, all of it runs again
    // from the start in the exact way.
    struct Group {
        std::size_t first{}, last{};
        const Decoded* delayed{};
        const SavedHalves* start{};
        Flags flags;
        U locks{};                    // vector registers with values that Cpu does not have at the start
        U opened{}, untested{};       // host registers of the windows opened since the start
        bool save_nzcv{}, save_flat{}, save_guard{};
        U save_windows{};
        std::size_t first_fault{}, fault_count{};
    };
    // Lets the emitters in neon.cpp use the cached vectors.
    struct Hooks final : a64::Code::Vectors {
        Emitter* emitter{};
        bool load(U v, U base, U offset) override { return emitter->load_half(v,base,offset); }
        bool store(U v, U base, U offset) override { return emitter->store_half(v,base,offset); }
        void constant(U v, const std::array<std::uint8_t,16>& bytes) override { emitter->constant(v,bytes); }
    };

    std::span<const Decoded> block;
    bool linked{}, ordered{}, guest{}, careful{}, counted{};
    // In a standalone leaf, two otherwise unused caller-saved pins can
    // carry the arguments. All native entries and helpers use regs.hpp.
    U cpu{}, frame{};
    bool borrowed() const { return cpu != regs::cpu; }
    // Arguments that can stay in their incoming registers on a leaf's
    // straight-line path. Cold helpers still get the usual register map.
    bool direct_cpu{}, direct_frame{};
    bool cold_arguments() const { return direct_cpu && direct_frame && !borrowed(); }
    Guard guard_mode{};
    std::size_t retired{}, straight_end{};
    Va current_rip{};
    std::size_t loop_head{}, loop_probe{};

    // Cold emitters can enqueue more work as they run. Keep their captures
    // at stable addresses without a heap allocation for every operand.
    struct Cold {
        void (*run)(void*);
        void* capture;
    };
    alignas(std::max_align_t) std::byte cold_storage[4096];
    std::size_t cold_used{};
    std::pmr::monotonic_buffer_resource cold_overflow;
    std::vector<Cold> cold_code;
    std::vector<Snapshot> snapshots;
    std::vector<std::pair<std::size_t,std::size_t>> fault_sites; // branch, snapshot
    std::size_t prologue{}, epilogue{}, fault_tail{}, settled_at{}, final_compare{}, miss_tail{};
    std::vector<std::pair<std::size_t,std::size_t>> guard_faults; // access, where it continues
    std::vector<std::size_t> guard_misses;                        // calls of the code after those

    Flags flags;
    Nzcv live{};      // the current flags are also in NZCV
    bool need{};      // something may read the flags after the current instruction
    std::size_t next_flags{}; // next instruction that observes or replaces status
    bool keep{};      // and some of them are older
    U spare_locks{}, spares_used{};
    // A block that needs the fixed-register integer emitters can borrow
    // the extension registers for the duration of this block. Common ALU,
    // branch, load/store and vector blocks address their homes directly.
    std::array<U,regs::chain_pins> pins{};
    static constexpr U base_pins = (1u << regs::pinned_count) - 1;
    static constexpr U all_pins = (1u << regs::chain_pins) - 1;
    U resident{};
    bool extended{}, high_live{}, fixed_ready{};
    static constexpr U all_xmm = (1u << regs::xmm_pins) - 1;
    U xmm_live{};
    U borrowed_mask{};
    std::size_t save_at{}, saved_words{}, budget_branch{};
    bool pinned(U g) const { return g < pins.size() && (resident & (1u << g)); }
    std::array<U,4> spares{};
    U overwritten{};
    std::array<std::size_t,regs::chain_pins> first_write{};

    std::array<Window,3> windows{}; // in x11, x12 and x13
    struct WindowEntry {
        std::size_t start{}, miss{};
        U host{};
        bool direct{};
    };
    std::vector<WindowEntry> window_entries;
    unsigned window_clock{};
    bool flat_ready{}, guard_ready{}, guard_seen{}, simple_trace{};
    bool plain_accesses{}; // generated code with internal branches cannot open windows

    Halves halves{};
    U dirty_halves{};
    const SavedHalves* saved_halves{};
    bool has_vectors{};
    std::array<std::uint8_t,32> references{};
    U referenced{};
    std::array<unsigned,32> vector_used{};
    unsigned vector_clock{};
    U vector_locks{}, loop_locks{}; // until the end of the instruction or loop
    // Keep space for other inputs, temporaries and FP replay when selecting
    // the halves that can stay live over the back edge.
    struct Accumulator { U half, home; };
    std::array<Accumulator,6> accumulators{};
    unsigned carried{};
    std::optional<Group> group;
    std::vector<std::size_t> group_faults;
    // Branches from the cold code of the loads in a group, which comes right
    // before the cold code of that group.
    std::vector<std::size_t> refused_loads;
    std::array<U,2> scratch_in{}, scratch_out{}; // registers in place of Frame::vector_scratch
    std::vector<std::pair<std::size_t,std::array<U,4>>> constants; // where each is loaded, and its value
    std::vector<std::pair<std::size_t,Va>> literals;
    bool standalone_fp{}, leaf{};
    Hooks hooks;

    void reset() {
        reset_code();
        vectors = nullptr;
        exits.clear();
        retired = 0;
        straight_end = block.size();
        current_rip = 0;
        loop_head = loop_probe = 0;
        cold_code.clear();
        if (cold_used > sizeof cold_storage) cold_overflow.release();
        cold_used = 0;
        snapshots.clear();
        fault_sites.clear();
        prologue = epilogue = fault_tail = settled_at = final_compare = miss_tail = 0;
        guard_faults.clear();
        guard_misses.clear();
        cpu = regs::cpu;
        frame = regs::frame;
        direct_cpu = direct_frame = false;
        flags = {};
        flags.settled = !linked;
        live = Nzcv::None;
        need = keep = false;
        next_flags = 0;
        spare_locks = spares_used = 0;
        pins_read = pins_written = 0;
        overwritten = 0;
        for (U g = 0; g < pins.size(); ++g) pins[g] = regs::chain_pin(g);
        resident = base_pins;
        extended = high_live = fixed_ready = false;
        xmm_live = 0;
        borrowed_mask = 0;
        save_at = saved_words = budget_branch = 0;
        spares = {lhs,rhs,result,aux};
        windows = {};
        window_entries.clear();
        window_clock = 0;
        flat_ready = guard_ready = guard_seen = simple_trace = plain_accesses = false;
        if (has_vectors) {
            halves = {};
            references = {};
            referenced = 0;
            has_vectors = false;
        }
        dirty_halves = 0;
        saved_halves = nullptr;
        vector_clock = 0;
        vector_locks = loop_locks = 0;
        carried = 0;
        group.reset();
        group_faults.clear();
        refused_loads.clear();
        constants.clear();
        literals.clear();
        standalone_fp = leaf = false;
        hooks.emitter = this;
    }

    // ---- branches and cold code ----

    void bind(std::size_t at, std::size_t target) {
        const U word = words[at];
        if ((word & 0x7c000000) == 0x14000000) return fix26(at,target);
        if ((word & 0x7e000000) != 0x36000000) return fix19(at,target);
        if (target - at >= (1u << 13)) throw Retry{};
        fix14(at,target);
    }
    void bind(const Sites& sites) {
        if (sites.fault) guard_miss({&sites.fault,1});
        for (unsigned i = 0; i < sites.count; ++i) bind(sites.at[i],mark());
        if (sites.count) save_arguments();
        // A window miss comes from another cold path, after saving the
        // arguments and using x1 for the address.
        if (sites.window) bind(window_entries[sites.window - 1].miss,mark());
    }
    void save_arguments() {
        if (cold_arguments()) {
            if (standalone_fp) stp(cpu,frame,31,96);
            else stp_pre(cpu,frame,31,-16);
        }
        if (direct_cpu) mov(cpu,0);
        if (direct_frame) mov(frame,1);
    }
    void restore_arguments() {
        if (!cold_arguments()) return;
        if (standalone_fp) ldp(cpu,frame,31,96);
        else ldp_post(cpu,frame,31,16);
    }
    // Guarded accesses that faulted continue here, once each. See
    // ArenaStubs::guard_miss.
    void guard_miss(std::span<const std::size_t> accesses) {
        for (const auto at : accesses) guard_faults.emplace_back(at,mark());
        guard_misses.push_back(jump(0x94000000)); // BL
    }
    void jump_back(std::size_t target) {
        if (target < epilogue) {
            if (direct_cpu) mov(0,cpu);
            if (direct_frame) mov(1,frame);
            restore_arguments();
        }
        bind(b(),target);
    }
    // Branch to cold code if a bit has the value.
    std::size_t branch_bit(U r, U bit, bool set) {
        if (!careful) return set ? tbnz(r,bit) : tbz(r,bit);
        const auto skip = set ? tbz(r,bit) : tbnz(r,bit);
        const auto far = b();
        fix14(skip,mark());
        return far;
    }
    // Keep the common case of a small block out of the polymorphic
    // allocator. Larger blocks can still grow without relocating captures.
    template<class T> void* cold_space() {
        static_assert(std::is_trivially_destructible_v<T> && alignof(T) <= alignof(std::max_align_t));
        const auto start = (cold_used + alignof(T) - 1) & ~(alignof(T) - 1);
        if (start + sizeof(T) <= sizeof cold_storage) {
            cold_used = start + sizeof(T);
            return cold_storage + start;
        }
        cold_used = sizeof cold_storage + 1;
        return cold_overflow.allocate(sizeof(T),alignof(T));
    }
    template<class F> void cold(F f) {
        auto* p = new (cold_space<F>()) F(std::move(f));
        cold_code.push_back({[](void* data) { (*static_cast<F*>(data))(); },p});
    }

    // A standalone block that has no calls on its main path needs a
    // frame record only while an out-of-line helper is running.
    void pop_frame() {
        if (borrowed()) ldp(regs::cpu,regs::frame,31,16);
        ldp_post(29,30,31,borrowed() ? 32 : 16);
    }
    template<class F> void with_frame(F f) {
        if (leaf) {
            stp_pre(29,30,31,borrowed() ? -32 : -16);
            emit(0x910003fd); // mov x29,sp
            if (borrowed()) {
                stp(regs::cpu,regs::frame,31,16);
                mov(regs::cpu,cpu);
                mov(regs::frame,frame);
            }
            leaf = false;
            f();
            leaf = true;
            pop_frame();
            return;
        }
        f();
    }
    void trampoline(std::size_t stub) {
        with_frame([&] { IntegerCode::trampoline(stub); });
    }

    const SavedHalves* save_halves() {
        if (!dirty_halves) return nullptr;
        if (!saved_halves)
            saved_halves = new (cold_space<SavedHalves>()) SavedHalves{halves,dirty_halves};
        return saved_halves;
    }
    std::size_t snapshot() {
        Snapshot s{flags,save_halves(),current_rip,retired};
        if (snapshots.empty() || !(snapshots.back() == s)) snapshots.push_back(s);
        return snapshots.size() - 1;
    }
    // Leave with the state of the snapshot if x16 is not zero.
    void fault(std::size_t s) { fault_sites.emplace_back(cbnz(16),s); }
    void fault_if_failed(std::size_t s) {
        load(16,frame,offsetof(Frame,failed));
        fault(s);
    }

    // At standalone exits RIP and the newly settled RFLAGS are adjacent.
    // Only fold the fallthrough store, never across a cold rejoin.
    bool pair_status() {
        static_assert(flags_at == rip_at + 8);
        if (linked || epilogue || !settled_at || mark() != settled_at || words.back() !=
            (0xf9000000u | ((flags_at / 8) << 10) | (cpu << 5) | 9)) return false;
        words.pop_back();
        return true;
    }
    // PCs and flag tags often need multiple MOVs. A literal plus a single
    // load costs no more space and can be shared by cold exits.
    void literal(U rd, Va value) {
        // The usual 32-bit PC and flag tag need two nonzero halfwords.
        // Avoid assembling and then discarding their MOVZ/MOVK pair.
        const bool wide = value > UINT32_MAX;
        const auto start = mark();
        if (!wide) {
            if (value <= 0xffff || !(value & 0xffff)) return imm(rd,value);
        } else {
            imm(rd,value);
            if (mark() - start <= 2) return;
            words.resize(start);
        }
        literals.emplace_back(start,value);
        emit((wide ? 0x58000000u : 0x18000000u) | rd);
    }
    void store_rip(Va pc) {
        if (pair_status()) {
            literal(10,pc);
            return stp(10,9,cpu,rip_at);
        }
        literal(9,pc);
        store(9,cpu,rip_at);
    }
    // ADD/SUB #imm12,LSL #12 can charge up to 15 instructions at once.
    // Longer traces materialize their charge in one MOVZ.
    void adjust_budget(std::size_t count, bool subtract = false, U dest = regs::budget) {
        const auto amount = Va{count} << regs::budget_shift;
        if (amount < (1u << 24)) {
            emit((subtract ? 0xd1400000u : 0x91400000u) | (static_cast<U>(amount >> 12) << 10) |
                 (regs::budget << 5) | dest);
        } else {
            imm(16,amount);
            rr(subtract ? 0x4b000000 : 0x0b000000,dest,regs::budget,16);
        }
    }
    // Give back the budget of the instructions after the first `done`.
    void refund(std::size_t done) {
        restore_loop_budget();
        if (const auto rest = block.size() - done) adjust_budget(rest);
    }
    void leave_chain(std::size_t stub) {
        load(16,frame,chain_at(stub));
        br(16);
    }

    void emit_fault(const Snapshot& s) {
        if (s.transfer_frame) pop_frame();
        if (s.fp_replay) finish_replay();
        flags = s.flags;
        live = Nzcv::None; // the failing access need not have the hot tail's NZCV
        const bool settled = !linked && (flags.count ? settle_inline() : flags.settled);
        if (!settled) store_flags(flags);
        write_back(s.halves);
        store_rip(s.rip);
        if (linked) {
            refund(s.retired);
            // All fault exits have finished restoring their own snapshot.
            if (fault_tail) return jump_back(fault_tail);
            fault_tail = mark();
            shared_pins();
            leave_chain(offsetof(ChainContext,leave));
            return;
        }
        if (!settled) trampoline(offsetof(ArenaStubs,settle));
        // The common epilogue stores every output. Inputs omitted from
        // the prologue still live in Cpu if the defining load faulted
        // or we never reached it.
        if (overwritten) {
            U missing = 0;
            for (U g = 0; g < pins.size(); ++g)
                if ((overwritten & (1u << g)) && first_write[g] >= s.retired) missing |= 1u << g;
            transfer_pins(missing,false);
        }
        imm(0,s.retired);
        if (direct_cpu) {
            // x0 is the return count now. All faults have the same Cpu
            // base and can share the stores the hot path did through x0.
            if (fault_tail) return jump_back(fault_tail);
            fault_tail = mark();
            transfer_pins(pins_written,true);
            restore_arguments();
        }
        jump_back(epilogue);
    }

    // ---- integer operations with an immediate or register operand ----

    void arithmetic(bool plus, U rd, U rn, const Source& s, bool wide, bool set) {
        const U flagged = set ? 0x20000000u : 0;
        if (s.immediate) {
            const auto value = static_cast<Va>(wide ? s.value : std::int64_t{static_cast<std::int32_t>(s.value)});
            // Adding the opposite of a nonzero value gives the same C and V.
            for (const bool negate : {false, true}) {
                const Va amount = negate ? Va{0} - value : value;
                const bool shifted = amount >= 4096 && !(amount & 4095);
                const Va field = shifted ? amount >> 12 : amount;
                if (field >= 4096) continue;
                return emit((wide ? 0x80000000u : 0u) | (plus != negate ? 0x11000000u : 0x51000000u) | flagged |
                            (shifted ? 1u << 22 : 0u) | (static_cast<U>(field) << 10) | (rn << 5) | rd);
            }
            imm(17,value);
        }
        rr((plus ? 0x0b000000u : 0x4b000000u) | flagged,rd,rn,s.immediate ? 17 : s.reg,wide);
    }
    // Only an AND can set NZCV.
    void bitwise(Op op, U rd, U rn, const Source& s, bool wide, bool set) {
        const U word = op == Op::Or ? 0x2a000000u : op == Op::Xor ? 0x4a000000u : set ? 0x6a000000u : 0x0a000000u;
        if (s.immediate) {
            const Va value = wide ? static_cast<Va>(s.value) : static_cast<std::uint32_t>(s.value);
            if (const auto field = a64::logical_immediate(value,wide))
                return emit((wide ? 0x80000000u : 0u) | (word + 0x08000000u) | *field | (rn << 5) | rd);
            if (op == Op::Or && value == (wide ? ~Va{0} : Va{UINT32_MAX})) return imm(rd,value);
            imm(17,value);
        }
        rr(word,rd,rn,s.immediate ? 17 : s.reg,wide);
    }
    // Narrow operands may have anything above them, and so may narrow results.
    void shift_constant(Op op, U rd, U rn, U bits, U count) {
        const bool wide = bits == 64;
        if (op == Op::Shl) return lsl(rd,rn,count,wide);
        if (bits >= 32) return op == Op::Shr ? lsr(rd,rn,count,wide) : asr(rd,rn,count,wide);
        if (op == Op::Shr) return extract(rd,rn,bits - count,count);
        emit(0x13000000 | (count << 16) | ((bits - 1) << 10) | (rn << 5) | rd); // SBFX Wd
    }
    // Zero or sign extend a field. The latter to 64 bits, or to 32 and zeroes.
    void extend(U rd, U rn, U bits, U lsb, bool sign, bool wide) {
        if (!sign || wide) return extract(rd,rn,bits,lsb,sign);
        emit(0x13000000 | (lsb << 16) | ((lsb + bits - 1) << 10) | (rn << 5) | rd);
    }

    // ---- status flags ----

    static constexpr U state_at = offsetof(Frame,state), tag_at = state_at;

    const Held& top() const { return flags.held[flags.count-1]; }
    bool held_in(U r) const {
        for (unsigned i = 0; i < flags.count; ++i) if (flags.held[i].uses(r)) return true;
        return false;
    }
    // Reserve a spare register until the end of the instruction.
    U spare() {
        if (extended) {
            if ((spare_locks & (1u << 14)) || held_in(14)) throw Retry{};
            spare_locks |= 1u << 14;
            spares_used |= 1u << 14;
            return 14;
        }
        for (U r : spares) {
            if ((spare_locks & (1u << r)) || held_in(r)) continue;
            spare_locks |= 1u << r;
            spares_used |= 1u << r;
            return r;
        }
        throw Retry{};
    }
    // A pin is about to change. Copy it if the held flags still need it.
    U protect(U r) {
        if (!held_in(r)) return zr;
        const U copy = spare();
        mov(copy,r);
        for (unsigned i = 0; i < flags.count; ++i) {
            auto& h = flags.held[i];
            for (auto* use : {&h.lhs,&h.rhs,&h.carry}) if (*use == r) *use = static_cast<std::uint8_t>(copy);
        }
        return copy;
    }
    U copy_of(U r) {
        const U copy = spare();
        mov(copy,r);
        return copy;
    }
    void forget_flags() {
        flags.count = 0;
        flags.held = {};
        live = Nzcv::None;
    }

    void store_held(const Held& h, bool based, U at) {
        literal(9,h.tag(based));
        stp(9,h.lhs,frame,static_cast<int>(state_at + at));
        if (!h.immediate && h.form != flag_only) store(h.rhs,frame,state_at + at + 16);
        if (h.op == Op::Adc || h.op == Op::Sbb)
            store(h.carry,frame,state_at + (at ? offsetof(ChainState,base_carry) : offsetof(ChainState,base_lhs)));
    }
    // Leave the flags to settle_flags(). Changes only x9.
    void store_flags(const Flags& f) {
        if (!f.count) return;
        const auto& first = f.held[0];
        if (!f.settled && !first.replaces_all()) {
            // Frame::state has room for just one operation below another. INC
            // and DEC only need CF from below.
            load(9,frame,tag_at);
            const auto unsettled = steps(first.op) ? branch_bit(9,std::countr_zero(flag_carry),true) : cbnz(9);
            const auto back = mark();
            cold([=,this] {
                bind(unsettled,mark());
                save_arguments();
                trampoline(offsetof(ArenaStubs,settle));
                jump_back(back);
            });
        }
        const bool based = f.count == 2;
        store_held(f.held[based],based,0);
        if (based) store_held(first,false,offsetof(ChainState,base_tag));
    }
#include "win64/jit/status.inc"
    // Settle all held operations here, if that is short.
    bool settle_inline() {
        const auto& first = flags.held[0];
        if (flags.count == 1 && first.op == Op::Simd) {
            if (live != Nzcv::Float) derive();
            // FCMP gives LT for less or unordered, EQ only for ordered
            // equality, and VS only for unordered. No instruction here
            // changes NZCV, so a following Jcc can still branch on it.
            load(9,cpu,flags_at);
            imm(10,0x8d5);
            rr(0x0a200000,9,9,10);
            cset(10,11);
            imm(17,0x40);
            csel(10,17,10,0);
            imm(17,0x45);
            csel(10,17,10,6);
            rr(0x2a000000,9,9,10);
            store(9,cpu,flags_at);
            if (!flags.settled) store(zr,frame,tag_at);
            return true;
        }
        if (!defines_status(first.op) && !(steps(first.op) && flags.settled)) return false;
        if (flags.count == 2 && !steps(top().op)) return false;
        if (flags.count == 1 && logical(first.op) && live == Nzcv::None) {
            test_result(first.lhs,first.bits);
            live = Nzcv::Logic;
        }
        if (flags.count == 1 && live == nzcv_for(first.op)) settle_live(first);
        else for (unsigned i = 0; i < flags.count; ++i) settle_inline(flags.held[i]);
        if (!flags.settled) store(zr,frame,tag_at);
        return true;
    }
    // The producer already supplied N,Z,C,V. Preserve them and the checked
    // windows. Only AF and parity depend on the actual operand bits.
    void settle_live(const Held& h) {
        const bool compare = h.op == Op::Cmp, step = steps(h.op);
        const Source right = step ? Source{zr,true,1} : Source{h.rhs,h.immediate,h.value};
        U value = h.lhs;
        if (compare) {
            value = 1;
            // A final CMP also needs its difference for AF and parity.
            // Give SUBS a destination instead of repeating the subtraction.
            if (mark() != final_compare) arithmetic(false,value,h.lhs,right,h.bits == 64,false);
        }
        const bool subtract = !logical(h.op) && h.op != Op::Add && h.op != Op::Inc;
        const bool unit = !logical(h.op) && right.immediate && (right.value & 15) == 1;
        emit_status_bits(*this,cpu,frame,value,subtract,unit,step ? std::optional(9u) : std::nullopt);
        if (right.immediate && !logical(h.op) && (right.value & 15) == 8) {
            // At a half-nibble step, AF is exactly bit 3 of a difference,
            // or its inverse for a sum. Common in stack adjustments.
            if (subtract) lsr(17,value,3);
            else rr(0x2a600000 | (3 << 10),17,zr,value);
            insert(9,17,1,4);
        } else if (!unit && !logical(h.op) && (!right.immediate || (right.value & 15))) {
            U left = h.lhs;
            if (!compare) arithmetic(h.op != Op::Add && h.op != Op::Inc,left = 16,value,right,false,false);
            rr(0x4a000000,17,left,value,false);
            if (!right.immediate) rr(0x4a000000,17,17,right.reg,false);
            else if (right.value & 16) rr(0x2a200000,17,zr,17,false);
            and_imm(17,17,16);
            rr(0x2a000000,9,9,17);
        }
        store(9,cpu,flags_at);
    }
    void settle_inline(const Held& h) {
        const bool wide = h.bits == 64;
        U left = h.lhs, right = h.rhs, value = h.lhs;
        if (steps(h.op)) {
            left = 16;
            arithmetic(h.op == Op::Dec,left,value,{zr,true,1},wide,false);
        } else if (!logical(h.op)) {
            if (h.immediate) imm(right = 17,static_cast<Va>(h.value));
            if (h.op == Op::Cmp) rr(0x4b000000,value = 1,left,right,wide);
            else rr(h.op == Op::Add ? 0x4b000000 : 0x0b000000,left = 16,value,right,wide);
        }
        if (steps(h.op)) imm(right = 17,1);
        // The narrow status sequence uses x12 for parity.
        if (extended) mov(0,12);
        inline_status(h.op,h.bits,left,right,value);
        if (extended) mov(12,0);
        live = nzcv_for(h.op);
        close_windows(1u << 11 | 1u << 12);
    }
    // Make Cpu::rflags current. Changes x0, x1, x9..x12, x16 and x17. NZCV only
    // changes to what `live` says afterwards.
    void settle() {
        if (!flags.count) {
            if (flags.settled) return;
            load(9,frame,tag_at);
            const auto unsettled = cbnz(9);
            const auto back = mark();
            cold([=,this] {
                bind(unsettled,mark());
                save_arguments();
                trampoline(offsetof(ArenaStubs,settle));
                jump_back(back);
            });
        } else if (!settle_inline()) {
            store_flags(flags);
            trampoline(offsetof(ArenaStubs,settle));
        } else settled_at = mark();
        flags = {};
        flags.settled = true;
    }
    // Generated code just wrote all status flags to Cpu::rflags.
    void flags_written() {
        if (!flags.settled) store(zr,frame,tag_at);
        flags = {};
        flags.settled = true;
        live = Nzcv::None;
    }

    // Drop the last held operation if the next one replaces all its flags.
    void supersede(const Held& next) {
        if (!flags.count) return;
        const auto& old = top();
        if (steps(next.op) ? !steps(old.op) : old.replaces_all() || steps(old.op) ||
                (old.writes(false) & ~next.writes(true))) return;
        flags.held[--flags.count] = {};
        live = Nzcv::None;
    }
    void hold(const Held& h, Nzcv kind = Nzcv::None) {
        if (h.replaces_all()) {
            flags.held = {};
            flags.count = 0;
        } else {
            supersede(h);
            if (flags.count == 2 || (flags.count && !flags.held[0].replaces_all())) settle();
        }
        flags.held[flags.count++] = h;
        live = kind;
    }
    // Consecutive register selects can consume NZCV without protecting the
    // operands they overwrite. A fault or trace exit still needs a full Held.
    bool only_conditions(Nzcv kind) const {
        if (careful || kind == Nzcv::None) return false;
        for (const auto& next : block.subspan(retired + 1)) {
            if (may_fault(next)) return false;
            if (defines_status(next.op)) return true;
            if ((next.op != Op::Setcc && next.op != Op::Cmov) ||
                (map_nzcv_cc(kind,next.cc) < 0 && !float_equality(kind,next.cc))) return false;
        }
        return false;
    }
    // The current instruction replaced flags, which may be needed.
    void set_flags(const Held& h, Nzcv kind = Nzcv::None) {
        if (!need) return forget_flags();
        if (kind == Nzcv::None && logical(h.op) && only_conditions(Nzcv::Logic)) {
            // ORR, EOR and TEST of a register against itself.
            test_result(h.lhs,h.bits);
            kind = Nzcv::Logic;
        }
        if (only_conditions(kind)) {
            forget_flags();
            live = kind;
        } else hold(h,kind);
    }
    // Free the held operands. NZCV stays.
    void spill_flags() {
        if (!flags.count) return;
        close_group(); // its cold code can skip what follows
        store_flags(flags);
        flags = {};
    }
    // Do so if fewer than `wanted` of them are free.
    void make_room(unsigned wanted) {
        if (extended) {
            if (held_in(14)) spill_flags();
            return;
        }
        for (U r : spares) wanted += held_in(r);
        if (wanted > 4) spill_flags();
    }

    void test_result(U r, U bits) { // N and Z of the value, C and V clear
        rr(0x2b000000 | ((bits < 32 ? 32 - bits : 0) << 10),zr,zr,r,bits == 64);
    }
    // Compute NZCV of the last held operation again. Changes x9, x10 and x17.
    bool derive() {
        const auto& h = top();
        if (h.op == Op::Simd) {
            write_nzcv(h.lhs);
            live = Nzcv::Float;
            return true;
        }
        if (logical(h.op)) {
            test_result(h.lhs,h.bits);
            live = Nzcv::Logic;
            return true;
        }
        if (!defines_status(h.op) && !steps(h.op)) return false;
        const bool plus = h.op == Op::Add || h.op == Op::Inc, wide = h.bits == 64;
        const Source right = steps(h.op) ? Source{zr,true,1} : Source{h.rhs,h.immediate,h.value};
        U left = h.lhs;
        if (h.op != Op::Cmp) {
            arithmetic(!plus,9,left,right,wide,false);
            left = 9;
        }
        if (h.bits < 32) { // align the sign bits with N
            const U shift = 32 - h.bits, word = plus ? 0x2b000000 : 0x6b000000;
            lsl(9,left,shift,false);
            if (right.immediate) {
                imm(10,(static_cast<Va>(right.value) << shift) & UINT32_MAX);
                rr(word,zr,9,10,false);
            } else rr(word | (shift << 10),zr,9,right.reg,false);
        } else arithmetic(plus,zr,left,right,wide,true);
        live = nzcv_for(h.op);
        return true;
    }

    // rd = the CF of one operation, if that is easy. Changes NZCV and x17.
    bool carry_of(const Held& h, U rd) {
        if (logical(h.op)) {
            mov(rd,zr);
            return true;
        }
        if (h.op == Op::Bt) {
            extract(rd,h.lhs,1);
            return true;
        }
        if (h.bits < 32) return false;
        const bool wide = h.bits == 64;
        const Source right{h.rhs,h.immediate,h.value};
        U condition = 3; // LO
        switch (h.op) {
        case Op::Add: case Op::Cmp: arithmetic(false,zr,h.lhs,right,wide,true); break; // sum < operand
        case Op::Sub: // difference + operand carries
            arithmetic(true,zr,h.lhs,right,wide,true);
            condition = 2;
            break;
        case Op::Neg:
            sub_imm(zr,h.lhs,0,wide,true);
            condition = 1;
            break;
        case Op::Adc: case Op::Sbb: { // the same with the carry added to the operand
            const bool plus = h.op == Op::Sbb;
            const U operand = in_register(right,17);
            if (plus) sub_imm(zr,h.carry,1,true,true);
            else rr(0x6b000000,zr,zr,h.carry);
            rr(plus ? 0x3a000000 : 0x7a000000,zr,h.lhs,operand,wide); // ADCS or SBCS
            if (plus) condition = 2;
            break;
        }
        default: return false;
        }
        cset(rd,condition);
        live = Nzcv::None;
        return true;
    }
    U in_register(const Source& s, U scratch) {
        if (!s.immediate) return s.reg;
        if (!s.value) return zr;
        imm(scratch,static_cast<Va>(s.value));
        return scratch;
    }

    // rd = CF. Changes what carry_of() and settle() do.
    void read_carry(U rd) {
        switch (live) {
        case Nzcv::Add: return cset(rd,2);
        case Nzcv::Sub: return cset(rd,3);
        case Nzcv::Logic: return mov(rd,zr);
        case Nzcv::Float: return cset(rd,11);
        default: break;
        }
        const bool below = flags.count && steps(top().op); // INC and DEC leave CF
        if (flags.count > unsigned{below} && carry_of(flags.held[flags.count - 1 - below],rd)) return;
        if (!below || flags.count > 1 || !flags.settled) settle();
        load(9,cpu,flags_at);
        extract(rd,9,1);
    }
    // Put CF in C for ADC, or its inverse for SBC. Also in rd, unless that is x9.
    void carry_in(bool subtract, U rd) {
        const bool ready = live == (subtract ? Nzcv::Sub : Nzcv::Add);
        if (ready && rd == 9) return;
        read_carry(rd);
        if (ready) return;
        if (subtract) rr(0x6b000000,zr,zr,rd);
        else sub_imm(zr,rd,1,true,true);
        live = Nzcv::None;
    }

    U compare_zero(U r, bool nonzero) {
        sub_imm(zr,r,0,true,true);
        live = Nzcv::None;
        return nonzero ? 1 : 0;
    }
    // Return the A64 condition for an x64 one, computing NZCV if necessary.
    // Changes x0, x1, x9..x12, x16 and x17.
    U condition(U cc) {
        const auto direct = [&] { return map_nzcv_cc(live,cc); };
        if (const auto c = direct(); c >= 0) return static_cast<U>(c);
        // ADDS has C=CF, so BE is C || Z. FCMP sets V on unordered
        // and Z on ordered equality, while x86 sets ZF for either.
        const auto compound = [&] {
            const bool fp = live == Nzcv::Float;
            cset(9,fp ? 0 : 2);
            ccmp_imm(9,1,4,fp ? 7 : 1); // VC or NE, otherwise force Z
            live = Nzcv::None;
            return cc & 1;
        };
        const auto combines = [&] {
            return (live == Nzcv::Add && cc / 2 == 3) ||
                   float_equality(live,cc);
        };
        if (combines()) return compound();
        if (flags.count) {
            const Held h = top();
            const bool odd = cc & 1, by_result = cc == 4 || cc == 5 || cc == 8 || cc == 9;
            if (shifts(h.op) && h.immediate) {
                const U count = static_cast<U>(h.value);
                if (count < h.bits && by_result) {
                    shift_constant(h.op,9,h.lhs,h.bits,count);
                    test_result(9,h.bits);
                    live = Nzcv::Sign;
                    return static_cast<U>(direct());
                }
                if (count < h.bits && cc / 2 == 1) { // the last bit shifted out
                    extract(9,h.lhs,1,h.op == Op::Shl ? h.bits - count : count - 1);
                    return compare_zero(9,!odd);
                }
            }
            if (h.op == Op::Mul && cc < 4) return compare_zero(h.lhs,!odd); // the high half
            if (h.op == Op::Bt && cc / 2 == 1) {
                emit(0xf240001f | (h.lhs << 5)); // TST lhs,#1
                live = Nzcv::None;
                return odd ? 0 : 1;
            }
            if (h.op == Op::Imul && cc < 4 && h.bits >= 32) { // whether the product fits
                U right = h.rhs;
                if (h.immediate) imm(right = 10,static_cast<Va>(h.value));
                if (h.bits == 32) {
                    emit(0x9b207c00 | (right << 16) | (h.lhs << 5) | 9); // SMULL x9
                    emit(0xeb29c13f);                                    // CMP x9,w9,SXTW
                } else {
                    emit(0x9b407c00 | (right << 16) | (h.lhs << 5) | 9); // SMULH x9
                    rr(0x1b007c00,10,h.lhs,right);
                    rr(0x6b800000 | (63 << 10),zr,9,10);                 // CMP x9,x10,ASR #63
                }
                live = Nzcv::None;
                return odd ? 0 : 1;
            }
            const bool has_result = steps(h.op) || h.op == Op::Adc || h.op == Op::Sbb ||
                (defines_status(h.op) && !logical(h.op) && h.op != Op::Cmp);
            if (has_result && by_result) {
                test_result(h.lhs,h.bits);
                live = Nzcv::Sign;
                return static_cast<U>(direct());
            }
            if (cc / 2 == 5 && (has_result || defines_status(h.op))) {
                U value = h.lhs;
                if (h.op == Op::Cmp) arithmetic(false,value = 9,h.lhs,{h.rhs,h.immediate,h.value},h.bits == 64,false);
                rr(0x4a400000 | (4 << 10),9,value,value,false); // fold the low byte into bit 0
                rr(0x4a400000 | (2 << 10),9,9,9,false);
                rr(0x4a400000 | (1 << 10),9,9,9,false);
                emit(0x7200013f);                               // TST w9,#1
                live = Nzcv::None;
                return odd ? 1 : 0;
            }
            if (derive()) {
                if (const auto c = direct(); c >= 0) return static_cast<U>(c);
                if (combines()) return compound();
            }
        }
        settle();
        if (const auto c = direct(); c >= 0) return static_cast<U>(c);
        return test_flags(cc);
    }
    U test_flags(U cc) {
        // O, B, E, BE, S, P, L, LE. Odd condition codes invert the test.
        constexpr std::array<U,8> bit{11,0,6,0,7,2,7,6};
        const auto kind = (cc >> 1) & 7;
        load(9,cpu,flags_at);
        if (kind == 3) {
            rr(0x2a400000 | (6 << 10),9,9,9); // ORR CF | ZF at bit 0
        } else if (kind >= 6) {
            rr(0x4a400000 | (4 << 10),10,9,9); // EOR SF ^ OF at bit 7
            if (kind == 7)
                rr(0x2a400000 | (1 << 10),10,9,10); // ORR original ZF | (SF ^ OF) at bit 6
        }
        const U src = kind >= 6 ? 10 : 9;
        const U rotation = (64 - bit[kind]) & 63;
        emit(0xf240001f | (rotation << 16) | (src << 5)); // TST Xsrc,#(1 << bit)
        live = Nzcv::None;
        return (cc & 1) ^ 1; // NE for the positive predicate, EQ for its inverse
    }

    // ---- guest registers ----

    // First use in the chain, outside any local back edge. The stubs
    // save the caller's registers, load the guest bank and clear the slot.
    void acquire(U slot) {
        load(16,frame,slot);
        const auto live = cbz(16);
        call(16);
        bind(live,mark());
    }
    // Only operands accessed through Cpu need to lose their vector home.
    // Masked moves use the vector hooks. VZERO* updates the cache itself.
    // MMX and exact FP helpers can change every volatile upper half.
    static U detached_xmm(const Decoded& d) {
        if (d.mmx() || neon_fp(d)) return all_xmm;
        if (masked_lane_bytes(d) || (d.simd_map == 1 && (d.variant == 0xae || d.variant == 0x77))) return 0;
        if (vector_gather(d)) return (1u << d.dst.reg) | (1u << d.aux.reg) | (1u << d.vvvv);
        if (simd_touches_flags(d)) { // PCMPxSTRx, with implicit XMM0 for a mask
            return (1u << d.dst.reg) | (d.src.kind == Kind::Xmm ? 1u << d.src.reg : 0u) |
                   ((d.variant & 1) ? 0u : 1u);
        }
        return all_xmm;
    }
    void chain_layout(bool try_extended, bool try_loop) {
        const auto& last = block.back();
        bool fixed = careful, vectors = false, rmw = false, memory = false;
        const bool loop = try_loop && !guest && (last.op == Op::Jmp || last.op == Op::Jcc) &&
                          last.dst.kind == Kind::Imm && last.dst.imm == block.front().rip && link_options().direct;
        U high = 0, detached = 0;
        const auto extra = [](U g) { return g >= regs::pinned_count && g < regs::chain_pins; };
        for (const auto& d : block) {
            const bool simd = d.op == Op::Simd;
            vectors |= simd || d.op == Op::X87;
            const bool simple = keeps_windows(d);
            fixed |= !simple;
            rmw |= d.dst.kind == Kind::Mem && (steps(d.op) || d.op == Op::Adc || d.op == Op::Sbb);
            if (simd && !simple) {
                const auto mask = detached_xmm(d);
                detached |= mask;
                if (mask == all_xmm) borrowed_mask |= 3u << 14;
            } else if (d.op == Op::Div || d.op == Op::Idiv || d.op == Op::X87) {
                borrowed_mask |= 3u << 14; // Cpu helpers can overwrite x12,x13
                if (d.op == Op::X87) detached = all_xmm; // includes FXSAVE/FXRSTOR
            }
            for (const auto* o : {&d.dst,&d.src,&d.aux}) {
                if (o->kind == Kind::Mem) {
                    memory = true;
                    if (extra(o->mem.base)) high |= 1u << o->mem.base;
                    if (extra(o->mem.index)) high |= 1u << o->mem.index;
                } else if (o->kind == Kind::Reg && extra(o->reg)) {
                    high |= 1u << o->reg;
                    // Fixed-register NEON sequences address GPRs through Cpu.
                    fixed |= simd;
                }
            }
        }
        // Partial RMW flags may need both the preceding carry and the new
        // result on a fault. Keep them in separate registers across the store.
        // Memory loops also benefit from an invariant table and two extra
        // checked ranges. Borrow the unused high registers outside the loop.
        simple_trace = !fixed;
        extended = try_extended && !fixed && (high || !((rmw && block.size() > 1) || (loop && memory)));
        xmm_live = all_xmm & ~detached;
        if (extended) {
            resident = all_pins;
            if (loop) resident &= ~(3u << 12);
        }
        high_live = high != 0;
        if (high_live) acquire(offsetof(Frame,enter_high));
        if (vectors) acquire(offsetof(Frame,enter_vectors));
        flat_ready = true;
        if (xmm_live != all_xmm) xmm_pins(true,all_xmm ^ xmm_live);
        if (extended) borrowed_mask = all_pins & ~resident;
        else {
            borrowed_mask |= high;
            save_at = mark();
            // The fixed emitter's scratch destinations are known at its
            // first exit. Reserve one save per pair, then trim the prefix.
            emit(0);
            emit(0);
            emit(0);
            return;
        }
        borrowed_pins(true);
    }
    void xmm_pins(bool save, U mask) {
        while (mask) {
            const U h = static_cast<U>(std::countr_zero(mask)), v = regs::first_xmm + h;
            if (mask & (2u << h)) {
                if (save) stp_q(v,v + 1,cpu,half_at(h));
                else ldp_q(v,v + 1,cpu,half_at(h));
            } else mem(save ? 0x3d800000 : 0x3dc00000,v,cpu,half_at(h),16);
            mask &= ~(3u << h);
        }
    }
    // Before the first high-register user the incoming values can be
    // host state. Borrow those slots on the runner stack, never in Cpu.
    void borrowed_pins(bool save) {
        if (!borrowed_mask) return;
        if (high_live) return transfer_pins(borrowed_mask,save);
        for (U g = regs::pinned_count; g < regs::chain_pins; g += 2) {
            const U pair = (borrowed_mask >> g) & 3;
            if (!pair) continue;
            const U at = regs::borrowed_at + (g - regs::pinned_count) * 8;
            if (pair == 3) {
                if (save) stp(pins[g],pins[g + 1],31,at);
                else ldp(pins[g],pins[g + 1],31,at);
            } else {
                const U i = pair - 1;
                if (save) store(pins[g + i],31,at + i * 8);
                else load(pins[g + i],31,at + i * 8);
            }
        }
    }
    void fixed_pins() {
        // All scratch writes in the fixed sequences have Rd or Rt2.
        // Include unknown forms conservatively. Helper clobbers and guest
        // operands accessed via Cpu were already added by chain_layout.
        U written = 0;
        for (const U w : std::span(words).subspan(save_at + 3)) {
            if ((w & 0x7c000000) == 0x14000000 || (w & 0xff000010) == 0x54000000 ||
                (w & 0x7c000000) == 0x34000000) continue; // B, BL, B.cond, CBZ, TBZ
            written |= 1u << (w & 31);
            if ((w & 0x3e400000) == 0x28400000) written |= 1u << ((w >> 10) & 31);
        }
        borrowed_mask |= ((written >> 21) & 15) << 10 | ((written >> 12) & 3) << 14;
        spares_used |= written & (1u << 14);
        const auto start = mark();
        borrowed_pins(true);
        fixed_ready = true;
        saved_words = mark() - start;
        std::copy_n(words.begin() + start,saved_words,words.begin() + save_at);
        words.resize(start);
    }
    void shared_pins() {
        if (save_at && !fixed_ready) fixed_pins();
        borrowed_pins(false);
        if (xmm_live != all_xmm) xmm_pins(false,all_xmm ^ xmm_live);
        if (spares_used & (1u << 14)) load(14,frame,offsetof(Frame,flat_table));
    }
    // A standalone block need not carry the full dispatcher's register
    // assignment. In straight-line code the memory stubs preserve unused
    // caller-saved pins too. Borrow those before saving more pairs on SP.
    // Fixed-register integer emitters and FP replay keep the full ABI.
    void choose_pins() {
        U used = 0, defined = 0;
        const auto note = [&](U g) { if (g < pins.size()) used |= 1u << g; };
        for (const auto& d : block) {
            if (!keeps_windows(d)) return;
            if (d.op == Op::Push || d.op == Op::Pop || d.op == Op::Call || d.op == Op::Ret || d.op == Op::Leave)
                note(Rsp);
            if (d.op == Op::Leave) note(Rbp);
            for (const auto* o : {&d.src,&d.aux,&d.dst}) {
                if (o->kind == Kind::Mem) {
                    note(o->mem.base);
                    note(o->mem.index);
                } else if (o->kind == Kind::Reg) {
                    // emit_neon can name this pin directly.
                    if (d.op == Op::Simd && o->reg >= regs::caller_saved_pins) return;
                    if (o == &d.dst && o->width >= 32 && o->reg < pins.size() && !(used & (1u << o->reg)) &&
                        (d.op == Op::Mov || d.op == Op::Movzx || d.op == Op::Movsx || d.op == Op::Lea ||
                         d.op == Op::Movbe || d.op == Op::Simd)) {
                        defined |= 1u << o->reg;
                        first_write[o->reg] = &d - block.data();
                    }
                    note(o->reg);
                }
            }
        }
        overwritten = defined;
        U free = ~used & ((1u << regs::caller_saved_pins) - 1);
        const auto take = [&] {
            const auto r = regs::pin(static_cast<U>(std::countr_zero(free)));
            free &= free - 1;
            return r;
        };
        for (U g = regs::caller_saved_pins; free && g < pins.size(); ++g)
            if (used & (1u << g)) {
                pins[g] = take();
                resident |= 1u << g;
            }
        overwritten &= resident;
        if (std::popcount(free) >= 2) {
            cpu = take();
            frame = take();
        }
        for (auto& r : spares) if (free) r = take();
    }
    U guest_reg(U g, U scratch) {
        if (!pinned(g)) {
            load(scratch,cpu,reg(g));
            return scratch;
        }
        pins_read |= 1u << g;
        return pins[g];
    }

    static constexpr U window_register = 11;
    void close_windows(U registers) {
        for (unsigned i = 0; i < windows.size(); ++i)
            if (registers & (1u << (window_register + i))) windows[i].open = false;
    }
    // Generated code changed any of x9..x14 and NZCV.
    void clobber() {
        close_windows(~0u);
        flat_ready = guard_ready = false;
        live = Nzcv::None;
    }

    // Where to compute the next value of a guest register. The caller then
    // passes it to wrote(), with what was added if that is constant.
    U target(U g, U scratch) {
        if (!pinned(g)) return scratch;
        if (keep) protect(pins[g]);
        pins_written |= 1u << g;
        return pins[g];
    }
    void wrote(U g, U value, std::optional<std::int64_t> added = {}, const Decoded* lea = nullptr) {
        if (!pinned(g)) store(value,cpu,reg(g));
        changed(g,added,lea);
    }
    void changed(U g, std::optional<std::int64_t> added = {}, const Decoded* lea = nullptr) {
        if (!keep) forget_flags();
        for (auto& w : windows) {
            if (!w.open) continue;
            const auto factor = w.base.factor(g);
            if (!factor) continue;
            if (added) {
                w.lo -= *added * factor;
                w.hi -= *added * factor;
            } else if (lea && rebases(*lea,w.base)) {
                w.base = g;
                w.lo -= lea->src.mem.disp;
                w.hi -= lea->src.mem.disp;
            } else w.open = false;
        }
    }
    void add_to(U g, std::int64_t amount) {
        const U old = guest_reg(g,9), next = target(g,9);
        offset(next,old,amount,17);
        wrote(g,next,amount);
    }

    // Write the low bits of value to a register operand. Changes x9.
    void write_register(const Operand& o, U value) {
        if (o.width < 32) {
            guest_reg(o.reg,9);
            const U next = target(o.reg,9);
            insert(next,value,o.width,o.high ? 8 : 0);
            return wrote(o.reg,next);
        }
        U next = target(o.reg,9);
        if (o.width == 64 && !pinned(o.reg)) next = value;
        mov(next,value,o.width == 64);
        wrote(o.reg,next);
    }

    // ---- guest memory ----

    // The operations whose code below keeps the windows open.
    static bool keeps_windows(const Decoded& d) {
        if (d.lock) return false;
        switch (d.op) {
        case Op::Nop: case Op::Mov: case Op::Movzx: case Op::Movsx: case Op::Cbw: case Op::Cwd: case Op::Lea:
        case Op::Add: case Op::Sub: case Op::Cmp: case Op::Test: case Op::And: case Op::Or: case Op::Xor:
        case Op::Not: case Op::Neg: case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbb:
        case Op::Shl: case Op::Shr: case Op::Sar: case Op::Push: case Op::Leave:
        case Op::Setcc: case Op::Cmov: case Op::Jcc: case Op::Jmp: case Op::Call: case Op::Ret:
        case Op::Bswap: case Op::Movbe: return true;
        case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc:
            return d.dst.kind == Kind::Mem && d.src.kind == Kind::Imm;
        case Op::Pop: return d.dst.kind == Kind::Reg;
        case Op::Imul: return d.dst.kind != Kind::None;
        case Op::Rol: case Op::Ror: return d.dst.width >= 32;
        case Op::Simd: return !vector_gather(d) && (keeps_vectors(d) || fp_direct(d));
        default: return false;
        }
    }
    // What such an operation adds to a register. No value if that is unknown.
    static std::optional<std::int64_t> change(const Decoded& d, U g) {
        const std::int64_t bytes = d.dst.width / 8;
        const bool writes = d.dst.kind == Kind::Reg && d.dst.reg == g, wide = d.dst.width == 64;
        const auto amount = static_cast<std::int64_t>(d.src.imm);
        switch (d.op) {
        case Op::Push: return g == Rsp ? -bytes : 0;
        case Op::Call: return g == Rsp ? -8 : 0;
        case Op::Pop:
            if (writes) return {};
            return g == Rsp ? bytes : 0;
        case Op::Leave:
            if (g == Rsp || g == Rbp) return {};
            return 0;
        case Op::Cmp: case Op::Test: case Op::Jcc: case Op::Jmp: case Op::Nop: return 0;
        case Op::Add: case Op::Sub:
            if (writes && wide && d.src.kind == Kind::Imm) return d.op == Op::Add ? amount : -amount;
            break;
        case Op::Inc: case Op::Dec:
            if (writes && wide) return d.op == Op::Inc ? 1 : -1;
            break;
        case Op::Mov:
            if (writes && wide && d.src.kind == Kind::Reg && d.src.reg == g) return 0;
            break;
        case Op::Lea:
            if (writes && wide && !d.src.mem.addr32 &&
                ((d.src.mem.base == g && d.src.mem.index == no_reg) ||
                 (d.src.mem.base == no_reg && d.src.mem.index == g && d.src.mem.scale == 1)))
                return d.src.mem.disp;
            break;
        default: break;
        }
        if (writes) return {};
        return 0;
    }
    static bool window_base(const Address& m) {
        return m.base != no_reg && !m.addr32 && !m.segmented();
    }
    // LEA may replace one component of an indexed address with the entire
    // address. Keep the checked host pointer and measure future fields from
    // the new pin. Use the same rule during lookahead and emission.
    static bool rebases(const Decoded& d, Base g) {
        const auto& m = d.src.mem;
        return d.op == Op::Lea && d.dst.width == 64 && g.index != no_reg && g.factor(d.dst.reg) &&
               window_base(m) && Base{m.base,m.index,m.scale} == g;
    }
    static std::optional<std::int64_t> change(const Decoded& d, Base base) {
        const auto step = change(d,base.reg);
        if (!step || base.index == no_reg) return step;
        const auto index = change(d,base.index);
        if (!index) return {};
        return *step + *index * base.scale;
    }
    U base_address(Base base) {
        const U r = guest_reg(base.reg,1);
        if (base.index == no_reg) return r;
        add(1,r,guest_reg(base.index,17),static_cast<U>(std::countr_zero(base.scale)));
        return 1;
    }
    // At an odd field offset, a naturally aligned base usually makes
    // LDAPR/STLR unusable. Check the full byte range and use the same
    // barrier sequence as the shared cross-page stubs in that case.
    U scalar_alignment(U bytes, std::int64_t disp) const {
        return ordered && !(disp & (bytes - 1)) ? bytes : 1;
    }
    U vector_alignment(unsigned access, std::int64_t disp) const {
        const U bytes = access & 63;
        return access & 0x40 ? bytes : bytes <= 8 ? scalar_alignment(bytes,disp) : 1;
    }
    // Call f(register, displacement, bytes, rights, alignment) for each operand
    // that can be in a window.
    template<class F> void each_access(const Decoded& d, F&& f) const {
        const auto operand = [&](const Operand& o, unsigned rights) {
            if (o.kind != Kind::Mem || !window_base(o.mem)) return;
            U bytes = o.width / 8u, align = scalar_alignment(bytes,o.mem.disp);
            if (d.op == Op::Simd) {
                const auto access = vector_access(d,o);
                if (access & 0x300) return;
                bytes = access & 63;
                align = vector_alignment(access,o.mem.disp);
            }
            f(Base{o.mem.base,o.mem.index,o.mem.scale},o.mem.disp,bytes,rights,align);
        };
        const auto stack = [&](U base, std::int64_t disp, U bytes, unsigned rights) {
            f(base,disp,bytes,rights,ordered ? bytes : 1);
        };
        const U bytes = d.dst.width / 8u;
        switch (d.op) {
        case Op::Nop: case Op::Lea: break;
        case Op::Push:
            operand(d.dst,reads);
            stack(Rsp,-std::int64_t{bytes},bytes,writes);
            break;
        case Op::Call:
            operand(d.dst,reads);
            stack(Rsp,-8,8,writes);
            break;
        case Op::Pop: stack(Rsp,0,bytes,reads); break;
        case Op::Ret: stack(Rsp,0,8,reads); break;
        case Op::Leave: stack(Rbp,0,bytes,reads); break;
        case Op::Cmp: case Op::Test: case Op::Jmp: case Op::Bt:
            operand(d.dst,reads);
            operand(d.src,reads);
            break;
        case Op::Mov: case Op::Movbe: case Op::Setcc: case Op::Simd:
            operand(d.dst,writes);
            operand(d.src,reads);
            break;
        default:
            operand(d.dst,reads | writes);
            operand(d.src,reads);
        }
    }

    // A later instruction may borrow x14 even when the first access of
    // the loop did not. The back edge must never reuse it as a table.
    bool transient_table() const { return extended && (loop_head || (spares_used & (1u << 14))); }
    void flat() {
        static_assert(offsetof(Frame,flat_table) == offsetof(Frame,flat_base) + 8);
        if (transient_table()) load(17,frame,offsetof(Frame,flat_table));
        else if (!flat_ready) {
            if (linked) load(14,frame,offsetof(Frame,flat_table));
            else ldp(15,14,frame,offsetof(Frame,flat_base));
        }
        flat_ready = true;
    }
    // Reads for update need the table, which tells whether the write may fault.
    bool guards(unsigned rights) const { return guard_mode == Guard::On && rights != (reads | writes); }
    // LR is scratch between calls. A transient alias base leaves R15
    // resident and needs no restoration on a slow path or a trace join.
    U guard_base() const { return extended ? 30 : 13; }
    void guard() {
        guard_seen = true;
        if (extended) return imm(30,guard_window);
        if (!guard_ready) imm(13,guard_window);
        guard_ready = true;
    }
    // Before code whose accesses do not all follow one another.
    void prepare_accesses() {
        flat();
        if (guard_mode == Guard::On) guard();
    }
    // x17 = 0 if the address is below guard_bits and a multiple of `align`.
    void check_guarded(U address, U align) {
        and_imm(17,address,~((Va{1} << guard_bits) - 1) | (align - 1));
    }
    // The same for a store of any alignment, within one host page. A store to
    // two of them can fault after it has changed the first.
    void check_guarded_page(U address, U bytes) {
        constexpr U host_page = 16384;
        check_guarded(address,host_page);
        add_imm(17,17,bytes - 1);
        lsr(17,17,static_cast<U>(std::countr_zero(host_page)));
    }
    // Test the byte of the page. One bit says that plain reads are fine, the
    // next one plain writes.
    void check_page(U address, unsigned rights, Sites& slow) {
        flat();
        extract(16,address,34,12);
        const U table = transient_table() ? 17 : 14;
        emit(0x38606800u | (16u << 16) | (table << 5) | 16); // LDRB w16,[table,x16]
        if (rights & writes) slow.add(branch_bit(16,1,false));
        if (rights & reads) slow.add(branch_bit(16,0,false));
    }
    // Keep NZCV through a pending carry or select even if it is only
    // live inside the current instruction. Otherwise CMP can check the
    // page offset, the high address bits and the alignment together.
    bool scratch_nzcv() const {
        return !plain_accesses && live == Nzcv::None && !reads_flags(block[retired]);
    }
    void check_range(U address, U bytes, Sites& slow, U align = 1) {
        and_hi_low(17,address,12);
        if (scratch_nzcv()) {
            const U shift = static_cast<U>(std::countr_zero(align));
            if (shift) extr(17,17,17,shift); // rotate misalignment into the high bits
            sub_imm(zr,17,(page_size - bytes) >> shift,true,true);
            return slow.add(b_cond(8)); // HI
        }
        if (bytes > 1) add_imm(17,17,bytes - 1);
        lsr(17,17,12);
        slow.add(cbnz(17));
    }

    // Call f(displacement, bytes, rights, alignment) for each later operand that
    // can be in a window with the current one, relative to the current value of g.
    template<class F> void later_accesses(Base g, F&& f) const {
        auto moved = change(block[retired],g);
        for (std::size_t i = retired + 1; i < block.size() && moved && (simple_trace || keeps_windows(block[i])); ++i) {
            each_access(block[i],[&](Base base, std::int64_t at, U n, unsigned access, U a) {
                if (base == g) f(at + *moved,n,access,a);
            });
            if (rebases(block[i],g)) {
                *moved += block[i].src.mem.disp;
                g = block[i].dst.reg;
                continue;
            }
            const auto step = change(block[i],g);
            moved = step ? std::optional(*moved + *step) : std::nullopt;
        }
    }
    Window* open_window(Base g, std::int64_t disp, U bytes, unsigned rights, U align) {
        if (plain_accesses || careful) return nullptr;
        auto lo = disp, hi = disp + bytes, anchor = disp;
        unsigned count = 1;
        // The slow window check tests the first and last pages. Leave
        // space for rounding lo down to the strictest vector alignment.
        const auto fits = [&](std::int64_t at, U n) {
            return std::max(hi,at + n) - std::min(lo,at) <= static_cast<std::int64_t>(page_size) - 31;
        };
        bool guarded = guards(rights);
        if (guarded) later_accesses(g,[&](std::int64_t at, U n, unsigned access, U) {
            if (!guards(access) && fits(at,n)) guarded = false;
        });
        // Stores to a guarded window are aligned, or it is within one page. The
        // displacement tells which is likely.
        const auto aligned = [&](std::int64_t at, U n, unsigned access, U a) {
            return guarded && access == writes && n <= 8 && !(at & (n - 1)) ? n : a;
        };
        const auto loose = [&](U n, unsigned access, U a) { return guarded && access == writes && a < n; };
        align = aligned(disp,bytes,rights,align);
        bool tested = !guarded || loose(bytes,rights,align);
        later_accesses(g,[&](std::int64_t at, U n, unsigned access, U a) {
            a = aligned(at,n,access,a);
            if (!fits(at,n) || (static_cast<Va>(at - anchor) & (std::min(a,align) - 1))) return;
            if (a > align) {
                align = a;
                anchor = at;
            }
            lo = std::min(lo,at);
            hi = std::max(hi,at + n);
            rights |= access;
            tested |= loose(n,access,a);
            ++count;
        });
        if (count < 2) return nullptr;
        lo -= static_cast<std::int64_t>(static_cast<Va>(lo - anchor) & (align - 1));
        // A small positive field offset fits the host transfer itself.
        // Including the prefix in the probe saves address arithmetic and
        // cannot make a rejected access succeed. Keep the alignment phase.
        if (lo > 0 && lo <= 32 && !(lo & (align - 1)) && hi <= static_cast<std::int64_t>(page_size)) lo = 0;

        const unsigned slots = extended ? 1 : guard_mode == Guard::On ? 13 - window_register : windows.size();
        unsigned chosen = slots - 1;
        for (unsigned i = slots; i-- > 0;) {
            if (!windows[i].open) {
                chosen = i;
                break;
            }
            if (windows[i].used < windows[chosen].used) chosen = i;
        }
        const U host = window_register + chosen;
        U at = base_address(g);
        if (lo) {
            offset(1,at,lo,17);
            at = 1;
        }
        Sites slow, misaligned;
        // A naturally aligned span fits a page. An AND can test that and
        // the high bits together, even across a live carry. The out-of-line
        // check still accepts less aligned spans and two-page windows.
        const auto span = static_cast<U>(hi - lo);
        const bool natural = !guarded && span <= 16 && !(lo & (std::bit_ceil(span) - 1)) &&
            (align > 1 || g.reg == Rsp || (g.index == no_reg && span == 16));
        if (guarded) {
            guard();
            if (tested) check_guarded_page(at,static_cast<U>(hi - lo));
            else check_guarded(at,align);
            slow.add(cbnz(17));
        } else {
            check_page(at,rights,slow);
            if (natural) {
                and_hi_low(17,at,std::bit_width(std::max(span,align) - 1));
                slow.add(cbnz(17));
            } else check_range(at,span,slow,align);
        }
        const auto check_alignment = [this,align](U start, Sites& failed) {
            if (align == 1) return;
            and_mask(17,start,static_cast<U>(std::countr_zero(align)));
            failed.add(cbnz(17));
        };
        if (tested && (guarded || (!natural && !scratch_nzcv()))) check_alignment(at,misaligned);
        add(host,guarded ? guard_base() : 15,at);
        const auto back = mark();
        const auto entry = window_entries.size();
        if (tested) window_entries.push_back({back,0,host});
        cold([=,this,misaligned = misaligned]() mutable {
            bind(slow);
            if (tested) { // it may be plain memory in two pages
                Sites rejected;
                check_alignment(at,rejected);
                mov(1,at);
                imm(16,static_cast<Va>(hi - lo - 1));
                access_stub(offsetof(AccessStubs,window) + 8 * (rights - 1),17);
                mov(host,16);
                auto& first = window_entries[entry];
                if (first.direct) first.miss = cbz(host);
                jump_back(back);
                if (!rejected.count) return;
                if (misaligned.count) bind(misaligned);
                for (unsigned i = 0; i < rejected.count; ++i) bind(rejected.at[i],mark());
            }
            no_window(host,tested);
            jump_back(tested && window_entries[entry].direct ? window_entries[entry].miss : back);
        });
        windows[chosen] = {true,g,lo,hi,rights,align,++window_clock,guarded,tested};
        if (group) {
            group->opened |= 1u << host;
            group->untested = (group->untested & ~(1u << host)) | (tested ? 0u : 1u << host);
        }
        return &windows[chosen];
    }
    // Make each access in a window take its slow path.
    void no_window(U host, bool tested) {
        if (tested) mov(host,zr);
        else imm(host,guard_window - guard_margin);
    }

    bool covers(const Window& w, Base g, std::int64_t disp, U bytes, unsigned rights, U align) const {
        const U needed = w.guarded && !w.tested && rights == writes ? std::max(align,bytes) : align;
        return w.open && w.base == g && disp >= w.lo && disp + bytes <= w.hi &&
               (w.rights & rights) == rights && w.align >= needed &&
               !((disp - w.lo) & (needed - 1)) && (!w.guarded || guards(rights));
    }
    Access window_access(Base g, std::int64_t disp, U bytes, unsigned rights, U align) {
        Window* w = nullptr;
        for (auto& candidate : windows)
            if (covers(candidate,g,disp,bytes,rights,align)) w = &candidate;
        if (!w) w = open_window(g,disp,bytes,rights,align);
        if (w) {
            w->used = ++window_clock;
            const U host = window_register + static_cast<U>(w - windows.data());
            return {bytes,true,host,static_cast<U>(disp - w->lo),0,false,g,disp,w->guarded,w->tested};
        }
        return {};
    }
    // The operand at a register plus displacement. May change x1, x16 and x17.
    Access at_register(Base g, std::int64_t disp, U bytes, unsigned rights, U align) {
        const auto a = window_access(g,disp,bytes,rights,align);
        if (a.window) return a;
        U address = base_address(g);
        if (disp) {
            offset(1,address,disp,17);
            address = 1;
        }
        return {bytes,false,0,0,address,false,0,disp,guards(rights)};
    }

    // rd = the address of an operand, or its low half if not wide. Changes x9,
    // x10 and x17. The index of a gather comes in a register.
    void address(const Decoded& d, const Operand& o, U rd, bool wide = true, U vector_index = zr) {
        const auto& m = o.mem;
        const bool segmented = m.segmented() && d.op != Op::Lea;
        const bool full = wide && !m.addr32;
        const auto disp = m.disp + (m.rip_relative ? static_cast<std::int64_t>(d.next) : 0);
        U base = m.base == no_reg ? zr : guest_reg(m.base,9);
        U index = m.index == no_reg ? vector_index : guest_reg(m.index,10);
        if (d.op == Op::Xlat) {
            extract(10,index,8);
            index = 10;
        }
        if (index != zr) {
            const U shift = static_cast<U>(std::countr_zero(m.scale));
            if (base == zr) lsl(rd,index,shift,full);
            else add(rd,base,index,shift,full);
            base = rd;
        }
        if (base == zr) imm(rd,full ? static_cast<Va>(disp) : static_cast<std::uint32_t>(disp));
        else if (disp || !full) arithmetic(true,rd,base,{zr,true,disp},full,false);
        else mov(rd,base);
        if (segmented) {
            load(10,cpu,m.segment == SegmentRegister::Fs ? offsetof(Cpu,fs_base) : offsetof(Cpu,gs_base));
            add(rd,rd,10);
        }
    }

    // An explicit memory operand. Changes x1, x9, x10, x16 and x17.
    Access place(const Decoded& d, const Operand& o, U bytes, unsigned rights, U align) {
        const auto& m = o.mem;
        if (window_base(m) && d.op != Op::Xlat)
            return at_register({m.base,m.index,m.scale},m.disp,bytes,rights,align);
        address(d,o,1);
        Access a{bytes,false,0,0,1,false,0,m.disp,guards(rights)};
        // A 32-bit effective address is already bounded. Unaligned reads
        // may fault and restart, stores still need the single-page proof.
        if (a.guarded && m.addr32 && !m.segmented() && align == 1 && (rights == reads || bytes == 1))
            a.constant = true;
        if (m.base == no_reg && m.index == no_reg && !m.segmented()) {
            auto at = static_cast<Va>(m.disp) + (m.rip_relative ? d.next : 0);
            if (m.addr32) at = static_cast<std::uint32_t>(at);
            a.constant = at < (Va{1} << 46) && (at & 4095) + bytes <= 4096 && !(at & (align - 1));
            a.guarded = a.guarded && at < (Va{1} << guard_bits);
        }
        return a;
    }
    Access place(const Decoded& d, const Operand& o, unsigned rights) {
        const U bytes = o.width / 8u;
        return place(d,o,bytes,rights,scalar_alignment(bytes,o.mem.disp));
    }

    // Branch to the slow path unless the host can do the access. Changes x16
    // and x17 and preserves live NZCV. The trampoline tests more exactly, for an
    // access to two pages or one that only has to be aligned if ordered.
    void check(const Access& a, unsigned rights, U align, Sites& slow) {
        if (a.window) {
            if (!a.tested) return;
            // A new window always succeeds on the hot path. Only the
            // fallback can return zero. Redirect it to this access's slow
            // code unless it would skip intervening operand preparation.
            auto& first = window_entries.back();
            if (first.start == mark() && first.host == a.host) {
                first.direct = true;
                slow.window = window_entries.size();
            } else slow.add(cbz(a.host));
            return;
        }
        const U natural = a.bytes <= 8 ? a.bytes : align;
        if (a.guarded) {
            guard();
            if (a.constant) return;
            if (rights == reads) check_guarded(a.address,align);
            else if (natural >= a.bytes) check_guarded(a.address,natural);
            else check_guarded_page(a.address,a.bytes);
            return slow.add(cbnz(17));
        }
        check_page(a.address,rights,slow);
        if (a.constant) return;
        if (a.bytes == 1) lsr(17,a.address,46);
        else if (natural > 1 && (align > 1 || !(a.disp & (natural - 1))))
            and_hi_low(17,a.address,static_cast<U>(std::countr_zero(natural)));
        else return check_range(a.address,a.bytes,slow);
        slow.add(cbnz(17));
    }
    void form_address(const Access& a) {
        if (!a.window) return mov(1,a.address);
        const auto base = base_address(a.base);
        if (a.disp) offset(1,base,a.disp,17);
        else mov(1,base);
    }
    U base_of(const Access& a) const { return a.guarded ? guard_base() : 15; }
    // The last instruction is the access, which goes to the slow path if it faults.
    void may_miss(const Access& a, Sites& slow) {
        if (a.guarded) slow.fault = mark() - 1;
    }
    // A load or store, given as its form with an unsigned scaled offset.
    void host_access(U word, U rt, const Access& a, Sites& slow) {
        const U size = static_cast<U>(std::countr_zero(a.bytes));
        const U unscaled = word - 0x01000000;
        if (!a.window) emit(unscaled | 0x00206800 | (a.address << 16) | (base_of(a) << 5) | rt);
        else if (!(a.at & (a.bytes - 1))) emit(word | ((a.at >> size) << 10) | (a.host << 5) | rt);
        else if (a.at < 256) emit(unscaled | (a.at << 12) | (a.host << 5) | rt);
        else {
            offset(17,a.host,a.at,17);
            emit(word | (17u << 5) | rt);
        }
        may_miss(a,slow);
    }
    // x64 loads are acquires and stores are releases. LDAPR and STLR keep that
    // order between guest threads without the VM lock.
    void ordered_access(bool store, U rt, const Access& a, bool sign = false, bool wide = true) {
        if (a.disp & (a.bytes - 1)) {
            const auto index = static_cast<U>(std::countr_zero(a.bytes));
            const auto word = store ? plain_stores[index] : plain_loads[index] +
                (sign ? wide ? 0x00400000u : 0x00800000u : 0u);
            Sites unused;
            if (store) dmb_ish();
            host_access(word,rt,a,unused);
            if (!store) dmb_ishld();
            return;
        }
        const U size = static_cast<U>(std::countr_zero(a.bytes)) << 30;
        U base = a.host;
        U at = a.at;
        if (!a.window) add(base = 17,15,a.address);
        else if (at >= 256) offset(17,base,at,17), base = 17, at = 0;
        if (at || sign) {
            // LDAPUR[S]{B,H,W} / STLUR with an unscaled byte offset.
            const U opc = store ? 0 : !sign ? 1 : wide ? 2 : 3;
            return emit(0x19000000u | size | (opc << 22) | (at << 12) | (base << 5) | rt);
        }
        emit((store ? 0x089ffc00u : 0x38bfc000u) | size | (base << 5) | rt);
    }

    static constexpr std::array<U,4> plain_loads{0x39400000,0x79400000,0xb9400000,0xf9400000};
    static constexpr std::array<U,4> plain_stores{0x39000000,0x79000000,0xb9000000,0xf9000000};

    // Consecutive transfers in the same checked window. Its nonzero host
    // address proves that *all* accesses can complete. On failure replay
    // them individually, updating the pins (including RSP) after each one.
    struct Transfer {
        Base base{};
        U pin{}, bytes{}, rights{};
        std::int64_t disp{};
        int step{};
        bool sign{}, wide{};
        std::size_t fault{};
    };
    bool transfer(const Decoded& d, Transfer& t) const {
        if (d.lock) return false;
        // A trailing RET is one more stack read. Only retire its POP
        // predecessors here: canonicality still precedes committing RET.
        if (d.op == Op::Ret) {
            t = {Rsp,10,8,reads,0,8,false,true};
            return true;
        }
        const bool stack = d.op == Op::Push || d.op == Op::Pop;
        if (!stack && d.op != Op::Mov && d.op != Op::Movsx && d.op != Op::Movzx) return false;
        const bool store = stack ? d.op == Op::Push : d.dst.kind == Kind::Mem;
        const auto& r = stack || !store ? d.dst : d.src;
        if (!in_pin(r) || (!store && (r.width < 32 || held_in(pins[r.reg])))) return false;
        t.pin = pins[r.reg];
        t.rights = store ? writes : reads;
        t.wide = r.width == 64;
        if (stack) {
            if (!t.wide || r.reg == Rsp) return false;
            t.base = Rsp;
            t.bytes = 8;
            t.disp = store ? -8 : 0;
            t.step = store ? -8 : 8;
        } else {
            const auto& m = store ? d.dst : d.src;
            if (m.kind != Kind::Mem || !window_base(m.mem)) return false;
            t.base = {m.mem.base,m.mem.index,m.mem.scale};
            t.disp = m.mem.disp;
            t.bytes = m.width / 8;
            t.sign = d.op == Op::Movsx && (t.wide || t.bytes < 4);
            if (!store && t.base.factor(r.reg)) return false;
        }
        return true;
    }
    bool transfer_run(const Decoded& d) {
        if (careful || guard_mode == Guard::On || retired + 1 >= straight_end) return false;
        Transfer head;
        if (!transfer(d,head)) return false;
        Transfer second;
        if (!transfer(block[retired + 1],second) || head.base != second.base || head.step != second.step)
            return false;
        std::array<Transfer,8> run{head,second};
        const auto& first = run[0];
        const auto align = [&](const Transfer& t) { return scalar_alignment(t.bytes,t.disp); };
        const auto a = window_access(first.base,first.disp,first.bytes,first.rights,align(first));
        if (!a.window) return false;
        const auto& w = windows[a.host - window_register];
        std::size_t n = 1;
        for (; n < run.size() && retired + n < straight_end; ++n) {
            auto& t = run[n];
            if (n > 1 && !transfer(block[retired + n],t)) break;
            if (t.base != first.base || t.step != first.step) break;
            const auto at = t.disp + static_cast<std::int64_t>(n) * t.step;
            if (!covers(w,t.base,at,t.bytes,t.rights,align(t))) break;
        }
        if (n < 2) return false;
        const bool returning = block[retired + n - 1].op == Op::Ret;
        if (returning) {
            leave_state(false);
            if (!w.open) return false;
        } else if (first.step) protect(regs::pin(Rsp));
        const auto at = [&](std::size_t i) {
            return static_cast<U>(run[i].disp + static_cast<std::int64_t>(i) * first.step - w.lo);
        };
        for (std::size_t i = 0; i < n; ++i) {
            const auto& insn = block[retired + i];
            if (insn.op != Op::Ret) {
                const auto reg = run[i].rights == reads || first.step ? insn.dst.reg : insn.src.reg;
                (run[i].rights == reads ? pins_written : pins_read) |= 1u << reg;
                if (run[i].rights == reads) changed(reg);
            }
            run[i].fault = snapshots.size();
            // The checked transfer may have its own temporary call
            // frame. Keep its failure distinct from a later target fault
            // at the same RET. The cold emitter sets the final frame bit.
            snapshots.push_back({flags,save_halves(),insn.rip,retired + i,false,true});
        }
        Sites miss;
        check(a,first.rights,align(first),miss);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& t = run[i];
            const U size = static_cast<U>(std::countr_zero(t.bytes));
            const bool store = t.rights == writes;
            Access current = a;
            current.at = at(i);
            current.disp = t.disp;
            current.bytes = t.bytes;
            if (ordered) {
                ordered_access(store,t.pin,current,t.sign,t.wide);
                continue;
            }
            if (i + 1 < n && (t.bytes == 8 || t.bytes == 4) && t.rights == run[i+1].rights &&
                run[i+1].bytes == t.bytes && t.sign == run[i+1].sign &&
                (store || t.pin != run[i+1].pin)) {
                const U lo = std::min(at(i),at(i+1));
                if (!(lo & (t.bytes - 1)) && lo / t.bytes <= 63 && std::max(at(i),at(i+1)) == lo + t.bytes) {
                    const U r1 = run[i + (at(i) != lo)].pin, r2 = run[i + (at(i) == lo)].pin;
                    if (t.bytes == 4) {
                        const U op = store ? 0x29000000 : t.sign ? 0x69400000 : 0x29400000; // STP/LDP W or LDPSW
                        emit(op | ((lo / 4) << 15) | (r2 << 10) | (a.host << 5) | r1);
                    } else if (store) stp(r1,r2,a.host,lo);
                    else ldp(r1,r2,a.host,lo);
                    ++i;
                    continue;
                }
            }
            Sites unused;
            const U word = store ? plain_stores[size] : plain_loads[size] +
                (t.sign ? t.wide ? 0x00400000u : 0x00800000u : 0u);
            host_access(word,t.pin,current,unused);
        }
        if (first.step) add_to(Rsp,static_cast<int>(n - returning) * first.step);
        const auto back = mark();
        cold([=,this] {
            bind(miss);
            const bool framed = leaf;
            with_frame([&] {
                // Checked memory stubs preserve x10. All transfers share
                // the table, and a homogeneous run shares the entry too.
                const auto stub = [this](const Transfer& t) {
                    return offsetof(AccessStubs,scalar) + 8u * ((t.rights == writes ? 8u : 0u) +
                        std::countr_zero(t.bytes) + (ordered ? 12u : 0u));
                };
                const bool same = std::all_of(run.begin() + 1,run.begin() + n,
                    [&](const Transfer& t) { return stub(t) == stub(run.front()); });
                load(10,frame,offsetof(Frame,access));
                if (same) load(10,10,static_cast<U>(stub(run.front())));
                for (std::size_t i = 0; i < n; ++i) {
                    const auto& t = run[i];
                    if (t.rights == writes) mov(0,t.pin);
                    const U base = base_address(t.base);
                    if (t.disp) offset(1,base,t.disp,17);
                    else mov(1,base);
                    if (!same) load(16,10,static_cast<U>(stub(t)));
                    call(same ? 10 : 16);
                    snapshots[t.fault].transfer_frame = framed;
                    fault(t.fault);
                    if (t.sign) extend(t.pin,0,t.bytes * 8,0,true,t.wide);
                    else if (t.rights == reads) mov(t.pin,0);
                    if (t.step && (!returning || i + 1 < n)) offset(regs::pin(Rsp),regs::pin(Rsp),t.step);
                }
            });
            jump_back(back);
        });
        retired += n - 1;
        if (returning) {
            current_rip = block[retired].rip;
            return_to(block[retired]);
        }
        return true;
    }

    void access_stub(std::size_t stub, U pointer = 16) {
        with_frame([&] {
            load(pointer,regs::frame,offsetof(Frame,access));
            load(pointer,pointer,static_cast<U>(stub));
            call(pointer);
        });
    }
    void slow_access(U kind) { access_stub(offsetof(AccessStubs,scalar) + 8 * (kind + (ordered ? 12 : 0))); }

    // rd = [a], extended to 64 bits, or with zeros above a sign extension to 32.
    void scalar_load(const Access& a, U rd, bool sign = false, bool wide = true, bool update = false) {
        const U size = static_cast<U>(std::countr_zero(a.bytes)), bits = 8 * a.bytes;
        sign = sign && (wide || bits < 32);
        const auto s = snapshot();
        Sites slow;
        check(a,update ? reads | writes : reads,scalar_alignment(a.bytes,a.disp),slow);
        if (ordered) ordered_access(false,rd,a,sign,wide);
        else host_access(plain_loads[size] + (sign ? wide ? 0x00400000u : 0x00800000u : 0u),rd,a,slow);
        const auto back = mark();
        cold([=,this] {
            bind(slow);
            form_address(a);
            slow_access(size + (update ? 4 : 0));
            fault(s);
            if (sign) extend(rd,0,bits,0,true,wide);
            else mov(rd,0);
            jump_back(back);
        });
    }
    void scalar_store(const Access& a, U rs, bool pushed = false) {
        const U size = static_cast<U>(std::countr_zero(a.bytes));
        const auto s = snapshot();
        Sites slow;
        check(a,writes,scalar_alignment(a.bytes,a.disp),slow);
        if (ordered) ordered_access(true,rs,a);
        else host_access(plain_stores[size],rs,a,slow);
        const auto back = mark();
        cold([=,this] {
            bind(slow);
            mov(0,rs);
            form_address(a);
            if (pushed) add_imm(a.address,a.address,a.bytes);
            slow_access(8 + size);
            fault(s);
            if (pushed) sub_imm(a.address,a.address,a.bytes);
            jump_back(back);
        });
    }
    // x0 = [a], then f(), which computes value from it, then [a] = value.
    template<class F> void scalar_update(const Access& a, U value, F f) {
        const U size = static_cast<U>(std::countr_zero(a.bytes));
        const auto s = snapshot();
        Sites slow;
        check(a,reads | writes,scalar_alignment(a.bytes,a.disp),slow);
        if (ordered) ordered_access(false,0,a);
        else host_access(plain_loads[size],0,a,slow);
        f();
        if (ordered) ordered_access(true,value,a);
        else host_access(plain_stores[size],value,a,slow);
        const auto back = mark();
        cold([=,this] {
            bind(slow);
            form_address(a);
            slow_access(4 + size);
            fault(s);
            f();
            mov(0,value);
            slow_access(8 + size);
            fault(s);
            jump_back(back);
        });
    }

    // ---- guest vectors ----

    static constexpr U scratch_at = offsetof(Frame,vector_scratch);
    bool in_xmm(U h) const { return h < regs::xmm_pins && (xmm_live & (1u << h)); }
    // A rename may outlive the next write to a home (or swap two homes).
    // Only the ordinary cache registers can own such aliases. Read-only
    // consumers can take a home directly until the end of the instruction.
    void load_half_value(U v, U h) {
        if (in_xmm(h)) mov_v(v,regs::first_xmm + h);
        else mem(0x3dc00000,v,cpu,half_at(h),16);
    }
    void commit_xmm(U h, const Half& x) {
        const U home = regs::first_xmm + h;
        if (x.dirty) {
            if (x.state == Half::Register) mov_v(home,x.reg);
            else if (x.low_bytes) return mov_v(home,x.low);
            else zero_v(home);
        }
        if (x.low_bytes && (x.dirty || x.low_dirty)) insert_low(home,x.low,x.low_bytes);
    }
    static U half_at(U h) { return h < 16 ? offsetof(Cpu,xmm) + 16 * h : offsetof(Cpu,ymm_hi) + 16 * (h - 16); }

    bool vector_locked(U v) const { return ((vector_locks | loop_locks | (group ? group->locks : 0)) >> v) & 1; }
    // Use a register in the current instruction, which keeps it until its end.
    U touch(U v) {
        vector_locks |= 1u << v;
        vector_used[v] = ++vector_clock;
        return v;
    }
    void count_references(const Half& h, int n) {
        const auto adjust = [&](U v) {
            references[v] = static_cast<std::uint8_t>(references[v] + n);
            if (references[v]) referenced |= 1u << v;
            else referenced &= ~(1u << v);
        };
        if (h.state == Half::Register) adjust(h.reg);
        if (h.low_bytes) adjust(h.low);
    }
    void set_half(U h, const Half& value) {
        has_vectors = true;
        if (value.state == Half::Zero && !value.low_bytes &&
            halves[h].state == Half::Zero && !halves[h].low_bytes) return;
        count_references(value,1);
        count_references(halves[h],-1);
        halves[h] = value;
        saved_halves = nullptr;
        if (value.dirty || value.low_dirty) dirty_halves |= 1u << h;
        else dirty_halves &= ~(1u << h);
    }
    static Half whole(U v) { return {Half::Register,static_cast<std::uint8_t>(v),0,0,true,false}; }
    static Half zeros() { return {Half::Zero,0,0,0,true,false}; }

    // No store may happen inside a group, whose exact version starts from the
    // state in Cpu.
    U unlocked() const {
        return (~0u << regs::first_cached_vector) & ~(vector_locks | loop_locks | (group ? group->locks : 0));
    }
    U evictable() const {
        U mask = unlocked();
        if (group) for (U bits = dirty_halves; bits; bits &= bits - 1) {
            const auto& h = halves[std::countr_zero(bits)];
            if (h.state == Half::Register) mask &= ~(1u << h.reg);
            if (h.low_bytes) mask &= ~(1u << h.low);
        }
        return mask;
    }
    unsigned available() const {
        return static_cast<unsigned>(std::popcount(evictable()));
    }
    // The registers that one more instruction of a group may take.
    static unsigned room_for(const Decoded& d) {
        const unsigned count = d.vector_bits / 128u;
        // One register per source half and one per result. Materializing a
        // partially cached half takes one too, in place of its source load.
        if (fp_direct(d)) {
            const auto s = fp_shape(d);
            return (2u + s.reads_first + s.fused) * count + (s.scalar ? 2 : 0);
        }
        if (vector_word(d)) return 3 * count;
        return 4 * count + 2;
    }
    U valloc() {
        if (const U free = unlocked() & ~referenced) return touch(static_cast<U>(std::countr_zero(free)));
        U best = 0;
        for (U bits = evictable(); bits; bits &= bits - 1) {
            const U v = static_cast<U>(std::countr_zero(bits));
            if (!best || vector_used[v] < vector_used[best]) best = v;
        }
        if (!best) throw Retry{};
        if (references[best]) {
            Halves old{};
            for (U h = 0; h < 32; ++h) if (halves[h].uses(best)) old[h] = halves[h];
            write_back(old,dirty_halves);
            for (U h = 0; h < 32; ++h) if (halves[h].uses(best)) set_half(h,{});
        }
        return touch(best);
    }
    void insert_low(U vd, U vn, U bytes) { emit(0x6e000400 | (bytes << 16) | (vn << 5) | vd); } // INS Vd.T[0],Vn.T[0]

    // Store what Cpu does not have. Changes v17 and v18 only.
    void write_back(const SavedHalves* s) {
        if (s) write_back(s->values,s->dirty);
    }
    void write_back(const Halves& hs, U dirty) {
        if (!has_vectors) return;
        bool zero = false;
        U pending = 0, pending_at = 0; // the last store, which may become a pair
        const auto put = [&](U v, U at) {
            if (pending && at == pending_at + 16) {
                stp_q(pending,v,cpu,static_cast<int>(pending_at));
                pending = 0;
                return;
            }
            if (pending) mem(0x3d800000,pending,cpu,pending_at,16);
            pending = v;
            pending_at = at;
        };
        for (; dirty; dirty &= dirty - 1) {
            const auto h = static_cast<U>(std::countr_zero(dirty));
            const auto& x = hs[h];
            if (in_xmm(h)) {
                commit_xmm(h,x);
                continue;
            }
            if (!x.dirty) {
                if (x.low_dirty) mem(x.low_bytes == 4 ? 0xbd000000 : 0xfd000000,x.low,cpu,half_at(h),x.low_bytes);
            } else if (x.state == Half::Register && x.low_bytes) {
                mov_v(18,x.reg);
                insert_low(18,x.low,x.low_bytes);
                mem(0x3d800000,18,cpu,half_at(h),16);
            } else if (x.state == Half::Zero && !x.low_bytes) {
                if (!zero) zero_v(17);
                zero = true;
                put(17,half_at(h));
            } else put(x.low_bytes ? x.low : x.reg,half_at(h));
        }
        if (pending) mem(0x3d800000,pending,cpu,pending_at,16);
    }
    void flush() {
        if (!dirty_halves) return;
        for (auto mask = dirty_halves; mask; mask &= mask - 1) {
            const auto h = static_cast<U>(std::countr_zero(mask));
            const auto& x = halves[h];
            if (x.dirty && x.state == Half::Register && x.low_bytes && references[x.reg] == 1) vread(h);
        }
        write_back(halves,dirty_halves);
        for (; dirty_halves; dirty_halves &= dirty_halves - 1) {
            auto& x = halves[std::countr_zero(dirty_halves)];
            x.dirty = x.low_dirty = false;
        }
        saved_halves = nullptr;
    }
    void drop_vectors() {
        if (!has_vectors) return;
        flush();
        halves = {};
        references = {};
        referenced = 0;
    }

    U vector_input(U h) {
        const auto& x = halves[h];
        if (in_xmm(h) && x.state == Half::Memory && !x.low_bytes) return regs::first_xmm + h;
        return vread(h);
    }
    // The register with all 128 bits.
    U vread(U h) {
        const Half x = halves[h];
        if (x.state == Half::Register && !x.low_bytes) return touch(x.reg);
        if (x.state == Half::Zero && x.low_bytes) {
            set_half(h,whole(x.low));
            return touch(x.low);
        }
        const bool in_place = x.state == Half::Register && references[x.reg] == 1 && !vector_locked(x.reg);
        if (x.state == Half::Register) touch(x.reg);
        if (x.low_bytes) touch(x.low);
        const U v = in_place ? x.reg : valloc();
        if (x.state == Half::Memory) load_half_value(v,h);
        else if (x.state == Half::Zero) zero_v(v);
        else mov_v(v,x.reg);
        if (x.low_bytes) insert_low(v,x.low,x.low_bytes);
        auto next = whole(v);
        next.dirty = x.dirty || x.low_dirty;
        set_half(h,next);
        return v;
    }
    // Adjacent register operands often come from consecutive halves in
    // Cpu. Only combine loads within one operation, after memory checks.
    void pair_inputs(std::size_t start) {
        if (mark() - start < 2) return;
        const auto a = words[mark() - 2], b = words.back();
        const auto load = 0x3dc00000u | (cpu << 5);
        if ((a & 0xffc003e0) != load || (b & 0xffc003e0) != load || (a & 31) == (b & 31)) return;
        const auto lo = std::min(a,b), hi = std::max(a,b);
        if ((hi >> 10) != (lo >> 10) + 1) return;
        static_assert(offsetof(Cpu,ymm_hi) + 15 * 16 <= 1008);
        words.resize(mark() - 2);
        ldp_q(lo & 31,hi & 31,cpu,static_cast<int>(((lo >> 10) & 4095) * 16));
    }
    // A register with the right low bytes. The others may be anything.
    U vread_low(U h, U bytes) {
        const Half x = halves[h];
        if (x.low_bytes >= bytes) return touch(x.low);
        if (x.low_bytes || x.state == Half::Zero) return vread(h);
        if (x.state == Half::Register) return touch(x.reg);
        if (in_xmm(h)) return regs::first_xmm + h;
        const U v = valloc();
        mem(bytes == 8 ? 0xfd400000 : 0xbd400000,v,cpu,half_at(h),bytes);
        set_half(h,{Half::Memory,0,static_cast<std::uint8_t>(v),static_cast<std::uint8_t>(bytes),false,false});
        return v;
    }
    // Replace the low bytes with a register that has zeros above them.
    void set_low(U h, U v, U bytes) {
        if (halves[h].low_bytes > bytes) vread(h);
        Half x = halves[h];
        x.low = static_cast<std::uint8_t>(v);
        x.low_bytes = static_cast<std::uint8_t>(bytes);
        x.low_dirty = true;
        set_half(h,x);
    }
    void copy_half(U to, U from) {
        if (to == from) return;
        if (halves[from].state == Half::Memory) vread(from);
        Half x = halves[from];
        x.dirty = true;
        x.low_dirty = x.low_bytes != 0;
        set_half(to,x);
    }

    static U half_index(U offset) {
        if (offset & 15) return 32;
        if (offset - half_at(0) < 256) return (offset - half_at(0)) / 16;
        if (offset - half_at(16) < 256) return 16 + (offset - half_at(16)) / 16;
        return 32;
    }
    bool load_half(U v, U base, U offset) {
        if (base == frame) {
            if (offset - scratch_at >= 32) return false;
            mov_v(v,scratch_in[(offset - scratch_at) / 16]);
            return true;
        }
        const U h = half_index(offset);
        if (h >= 32) return false;
        if (halves[h].state == Half::Zero && !halves[h].low_bytes) zero_v(v);
        else mov_v(v,vector_input(h));
        return true;
    }
    bool store_half(U v, U base, U offset) {
        if (base == frame) {
            if (offset - scratch_at >= 32) return false;
            mov_v(scratch_out[(offset - scratch_at) / 16] = valloc(),v);
            return true;
        }
        const U h = half_index(offset);
        if (h >= 32) return false;
        if (words.back() == (0x6f00e400u | v)) { // MOVI just before
            words.pop_back();
            set_half(h,zeros());
        } else {
            const U r = valloc();
            mov_v(r,v);
            set_half(h,whole(r));
        }
        return true;
    }

    // The value comes after all code.
    void constant(U v, const std::array<std::uint8_t,16>& bytes) {
        constants.emplace_back(mark(),std::bit_cast<std::array<U,4>>(bytes));
        emit(0x9c000000 | v); // LDR Qv,literal
    }
    void place_constants() {
        // Reuse the consumed fixups as the literal directory. There
        // are usually one or two distinct shuffle masks per block.
        auto placed = constants.begin();
        for (const auto& [at,value] : constants) {
            auto known = std::find_if(constants.begin(),placed,[&](const auto& p) { return p.second == value; });
            if (known != placed) {
                fix19(at,known->first);
                continue;
            }
            const auto position = mark();
            fix19(at,position);
            for (const U w : value) emit(w);
            *placed++ = {position,value};
        }
        if (literals.size() > 2) std::ranges::sort(literals,{},&std::pair<std::size_t,Va>::second);
        Va last = 0;
        std::size_t position = 0;
        for (const auto& [at,value] : literals) {
            if (value != last) {
                last = value;
                position = mark();
                emit(static_cast<U>(value));
                if (value > UINT32_MAX) emit(static_cast<U>(value >> 32));
            }
            fix19(at,position);
        }
    }

    // How an instruction of emit_neon() uses vector registers: whether it
    // reads Vn, Vm and the one after Vn, and what it does with Vd.
    struct VectorUse {
        enum State : std::uint8_t { Unknown, None, Read, Write, Update } d{};
        bool n{}, m{}, pair{};
    };
    static VectorUse vector_use(U w) {
        using enum VectorUse::State;
        const bool q = w & (1u << 30), u = w & (1u << 29);
        const U op = (w >> 11) & 31;
        if ((w & 0x1c000000) == 0x10000000 || (w & 0x0e000000) == 0x0a000000 ||
            (w & 0x0e000000) == 0x08000000 || (w >> 24) == 0xd5) return {None};                     // GPRs only
        if ((w >> 24) == 0x9c) return {Write};                                                      // LDR literal
        if ((w & 0x3f000000) == 0x3d000000) return {w & (1u << 22) ? Write : Read};                 // LDR and STR
        if ((w & 0xffbffc00) == 0x1e204000 || (w & 0xffe0fc00) == 0x5e000400) return {Write,true};  // FMOV, scalar DUP
        if ((w & 0xfffffc00) == 0x1e260000 || (w & 0xfffffc00) == 0x9e660000) return {None,true};   // FMOV to a GPR
        if ((w & 0xfffffc00) == 0x1e270000 || (w & 0xfffffc00) == 0x9e670000) return {Write};       // and from one
        if ((w & 0x9f800400) == 0x0f000400) {
            if (!((w >> 19) & 15)) return {(op & 2) && op < 24 ? Update : Write};                   // ORR and BIC, or MOVI
            const bool inserts = op == 2 || op == 6 || op == 8 || (op == 10 && u) || (op >= 16 && op < 20 && q);
            return {inserts ? Update : Write,true};                                                 // shifts
        }
        if ((w & 0x9f200400) == 0x0e200400) { // three registers. BIT and BSL, SABA, MLA and FMLA add to Vd
            const bool updates = (op == 3 && u && (w & 0xc00000)) || op == 15 || op == 18 || op == 25;
            return {updates ? Update : Write,true,true};
        }
        if ((w & 0x9f20fc00) == 0x0e20c000) return {Write,true,true};                               // SMULL and UMULL
        if ((w & 0x9f200c00) == 0x0e200800) { // two registers, or across lanes
            const U kind = (w >> 17) & 15, code = (w >> 12) & 31;
            if ((kind && kind != 8) || (!kind && (code == 3 || code == 6))) return {};
            const bool upper = !kind && q && (code == 18 || code == 20 || code == 22);              // XTN2 and others
            return {upper ? Update : Write,true};
        }
        if ((w & 0x9fe08400) == 0x0e000400) { // INS, SMOV and UMOV, DUP
            if (u) return {Update,true};
            switch (op) {
            case 0: return {Write,true};
            case 1: return {Write};
            case 3: return {Update};
            case 5: case 7: return {None,true};
            default: return {};
            }
        }
        if ((w & 0xbfe08400) == 0x2e000000) return {Write,true,true};                               // EXT
        if ((w & 0xbf208c00) == 0x0e000800) return {Write,true,true};                               // ZIP, UZP and TRN
        if ((w & 0xbfe0cc00) == 0x0e000000)                                                         // TBL and TBX
            return {w & 0x1000 ? Update : Write,true,true,(w & 0x2000) != 0};
        return {};
    }
    // Let the code of emit_neon() since `start` use the cached registers
    // instead of copies in v0..v7, which nothing needs afterwards.
    void merge_copies(std::size_t start) {
        const std::size_t count = mark() - start;
        std::array<VectorUse,64> uses;
        if (count > uses.size()) return;
        const auto code = std::span(words).subspan(start);
        for (std::size_t i = 0; i < count; ++i)
            if ((uses[i] = vector_use(code[i])).d == VectorUse::Unknown) return;
        const auto vd = [](U w) { return w & 31; };
        const auto vn = [](U w) { return (w >> 5) & 31; };
        const auto vm = [](U w) { return (w >> 16) & 31; };
        const auto copies = [&](U w) { return (w & 0xffe0fc00) == 0x4ea01c00 && vn(w) == vm(w); };
        const auto reads = [&](std::size_t i, U v) {
            const auto& u = uses[i];
            const U w = code[i];
            return (u.n && vn(w) == v) || (u.m && vm(w) == v) || (u.pair && ((vn(w) + 1) & 31) == v) ||
                ((u.d == VectorUse::Read || u.d == VectorUse::Update) && vd(w) == v);
        };
        const auto writes = [&](std::size_t i, U v) { return uses[i].d >= VectorUse::Write && vd(code[i]) == v; };
        const auto rename = [&](std::size_t i, auto name) { // of what it only reads
            U& w = code[i];
            if (uses[i].n && !uses[i].pair) w = (w & ~(31u << 5)) | name(vn(w)) << 5;
            if (uses[i].m) w = (w & ~(31u << 16)) | name(vm(w)) << 16;
        };

        std::array<U,32> same; // the register with the original of a copy
        for (U v = 0; v < 32; ++v) same[v] = v;
        for (std::size_t i = 0; i < count; ++i) {
            rename(i,[&](U v) { return same[v]; });
            if (uses[i].d < VectorUse::Write) continue;
            const U d = vd(code[i]);
            for (U v = 0; v < 32; ++v) if (same[v] == d) same[v] = v;
            same[d] = d < 8 && copies(code[i]) ? vn(code[i]) : d;
        }
        // Compute each result where a copy would put it.
        for (std::size_t i = 1; i < count; ++i) {
            const U from = vn(code[i]), to = vd(code[i]);
            if (!copies(code[i]) || from >= 8 || to < 8) continue;
            std::size_t first = i;
            for (bool starts = false; first && !starts;) {
                const auto& u = uses[--first];
                starts = writes(first,from) && u.d == VectorUse::Write;
                if (reads(first,to) || writes(first,to) ||
                    (!starts && (!first || ((u.pair || u.d == VectorUse::Read) && reads(first,from))))) first = i;
                if (first == i) break;
            }
            for (std::size_t later = i + 1; later < count && first != i; ++later) {
                if (reads(later,from)) first = i;
                else if (writes(later,from)) break;
            }
            if (first == i) continue;
            for (std::size_t at = first; at <= i; ++at) {
                if (at != first) rename(at,[&](U v) { return v == from ? to : v; });
                if (writes(at,from)) code[at] = (code[at] & ~31u) | to;
            }
        }
        std::uint64_t dropped = 0;
        U used = ~0xffu;
        for (std::size_t i = count; i-- > 0;) {
            const U d = vd(code[i]);
            if (copies(code[i]) && (vn(code[i]) == d || !(used & (1u << d)))) {
                dropped |= std::uint64_t{1} << i;
                continue;
            }
            // Only v0..v7 have their reads tracked below. A spill can
            // rebuild several partial halves in v18, reading each copy
            // before the next one overwrites it.
            if (d < 8 && uses[i].d == VectorUse::Write) used &= ~(1u << d);
            for (U v = 0; v < 8; ++v) if (reads(i,v)) used |= 1u << v;
        }
        if (!dropped) return;
        for (auto& [at,value] : constants)
            if (at >= start) at -= static_cast<std::size_t>(std::popcount(dropped & ((std::uint64_t{1} << (at - start)) - 1)));
        std::size_t next = start;
        for (std::size_t i = 0; i < count; ++i) if (!(dropped >> i & 1)) words[next++] = words[start + i];
        words.resize(next);
    }

    static constexpr std::array<U,5> vector_loads{0x3d400000,0x7d400000,0xbd400000,0xfd400000,0x3dc00000};
    static constexpr std::array<U,5> vector_stores{0x3d000000,0x7d000000,0xbd000000,0xfd000000,0x3d800000};

    // Frame::vector_io at x1. The trampoline takes the PC in x17.
    void vector_call(U access, Va rip) {
        imm(0,vector_descriptor(access));
        literal(17,rip);
        access_stub(offsetof(AccessStubs,vector));
    }
    U vector_descriptor(U access) const { return access | (ordered ? ordered_vector : 0); }
    void vector_pair(U word, U first, U second, const Access& a, Sites& slow) { // LDP or STP of Q registers
        U base = a.host, at = a.at;
        if (!a.window || (at & 15) || at > 1008) {
            if (a.window) offset(17,a.host,at,17);
            else add(17,base_of(a),a.address);
            base = 17;
            at = 0;
        }
        emit(word | (at / 16 << 15) | (second << 10) | (base << 5) | first);
        may_miss(a,slow);
    }
    // Load a memory operand into scratch_in. In a group, a call makes all of it
    // run again.
    void vector_load(const Decoded& d) {
        const U access = vector_access(d,d.src), bytes = access & 63, align = vector_alignment(access,d.src.mem.disp);
        const U first = scratch_in[0] = valloc(), second = scratch_in[1] = bytes == 32 ? valloc() : first;
        const Access a = place(d,d.src,bytes,reads,align);
        const U size = static_cast<U>(std::countr_zero(bytes));
        const auto s = group ? 0 : snapshot();
        Sites slow;
        check(a,reads,align,slow);
        if (bytes == 32) vector_pair(0xad400000,first,second,a,slow);
        else if (ordered && bytes <= 8 && align == bytes) {
            ordered_access(false,16,a);
            fmov_to_vector(first,16,bytes == 8);
        } else host_access(vector_loads[size],first,a,slow);
        if (ordered && (bytes > 8 || align < bytes)) dmb_ishld();
        const auto back = mark();
        if (group) {
            if (slow.fault) group_faults.push_back(std::exchange(slow.fault,0));
            cold([=,this] {
                bind(slow);
                form_address(a);
                imm(0,vector_descriptor(access));
                access_stub(offsetof(AccessStubs,try_vector));
                refused_loads.push_back(cbnz(16));
                mem(0x3dc00000,first,frame,scratch_at,16);
                if (bytes == 32) mem(0x3dc00000,second,frame,scratch_at + 16,16);
                jump_back(back);
            });
            return;
        }
        cold([=,this,rip = d.rip] {
            bind(slow);
            form_address(a);
            if (bytes <= 8) slow_access(size);
            else vector_call(access,rip);
            fault(s);
            if (bytes <= 8) fmov_to_vector(first,0,bytes == 8);
            else mem(0x3dc00000,first,frame,scratch_at,16);
            if (bytes == 32) mem(0x3dc00000,second,frame,scratch_at + 16,16);
            jump_back(back);
        });
    }
    void vector_store(const Decoded& d, U first, U second = 0) {
        const U access = vector_access(d,d.dst), bytes = access & 63, align = vector_alignment(access,d.dst.mem.disp);
        const Access a = place(d,d.dst,bytes,writes,align);
        const U size = static_cast<U>(std::countr_zero(bytes));
        const auto s = snapshot();
        Sites slow;
        check(a,writes,align,slow);
        if (ordered && (bytes > 8 || align < bytes)) dmb_ish();
        if (bytes == 32) vector_pair(0xad000000,first,second,a,slow);
        else if (ordered && bytes <= 8 && align == bytes) {
            fmov_from_vector(16,first,bytes == 8);
            ordered_access(true,16,a);
        } else host_access(vector_stores[size],first,a,slow);
        const auto back = mark();
        cold([=,this,rip = d.rip] {
            bind(slow);
            if (bytes <= 8) fmov_from_vector(0,first,bytes == 8);
            else mem(0x3d800000,first,frame,scratch_at,16);
            if (bytes == 32) mem(0x3d800000,second,frame,scratch_at + 16,16);
            form_address(a);
            if (bytes <= 8) slow_access(8 + size);
            else vector_call(access,rip);
            fault(s);
            jump_back(back);
        });
    }

    // ---- floating point groups ----

    void start_fp() {
        if (linked) return trampoline(offsetof(ArenaStubs,fp_sync));
        imm(9,1u << 24); // nearest, FZ, exceptions disabled
        emit(0xd51b4409); // MSR FPCR,x9
        emit(0xd51b443f); // MSR FPSR,XZR
    }

    // C++ code and the exact sequences expect the default host environment.
    template<class F> void default_environment(F f) {
        const bool native = linked || standalone_fp;
        if (native) emit(0xd51b441f); // MSR FPCR,XZR
        f();
        if (native) start_fp();
    }
    // Cold code will call C++ with the guest registers in Cpu.
    void uses_all_pins() { pins_read = pins_written = (1u << regs::pinned_count) - 1; }

    void open_group() {
        group.emplace();
        group->first = retired;
        group->first_fault = group_faults.size();
        group->start = save_halves();
        group->flags = flags;
        for (auto mask = dirty_halves; mask; mask &= mask - 1) {
            const auto& h = halves[std::countr_zero(mask)];
            if (h.state == Half::Register) group->locks |= 1u << h.reg;
            if (h.low_bytes) group->locks |= 1u << h.low;
        }
    }
    // Keep an FP group across an independent register copy or induction
    // update. Commit the assignment after the FPSR test. On exact replay
    // it must run at its original position, between the two possible faults.
    bool delay_assignment(const Decoded& d) {
        if (extended && (!regs::pinned(d.dst.reg) ||
            (d.src.kind == Kind::Reg && !regs::pinned(d.src.reg)) || d.src.kind == Kind::Mem)) return false;
        if (group->delayed || d.lock || !in_pin(d.dst) || d.dst.width < 32 ||
            (d.op != Op::Lea && (d.op != Op::Mov || (d.src.kind != Kind::Imm && !in_pin(d.src)))) ||
            retired + 1 == block.size()) return false;
        const auto& next = block[retired + 1];
        if (next.op != Op::Simd || next.dst.kind != Kind::Xmm || next.src.kind != Kind::Xmm ||
            !fp_direct(next) || held_in(pins[d.dst.reg])) return false;
        for (unsigned i = 0; i < group->flags.count; ++i)
            if (group->flags.held[i].uses(pins[d.dst.reg])) return false;
        pins_written |= 1u << d.dst.reg;
        keep = true;
        changed(d.dst.reg);
        group->delayed = &d;
        group->last = retired;
        return true;
    }
    void assignment(const Decoded& d) {
        const U out = pins[d.dst.reg];
        if (d.op == Op::Lea) address(d,d.src,out,d.dst.width == 64);
        else if (d.src.kind == Kind::Imm) imm(out,d.src.imm);
        else mov(out,guest_reg(d.src.reg,9),d.dst.width == 64);
    }
    // Check the results so far. `commit` emits what the exact version did not
    // leave to do. All paths preserve NZCV, including an FCMP at the end.
    template<class F> void close_group(F commit) {
        if (!group) return;
        if (linked && !extended) borrowed_mask |= 3u << 14; // cpu_call in exact replay
        Group g = std::move(*group);
        group.reset();
        g.fault_count = group_faults.size() - g.first_fault;
        g.save_nzcv = live != Nzcv::None && !simd_touches_flags(block[g.last]);
        g.save_flat = flat_ready;
        g.save_guard = guard_ready;
        for (U i = 0; i < windows.size(); ++i)
            if (windows[i].open && !(g.opened & (1u << (window_register + i)))) g.save_windows |= 1u << i;
        emit(0xd53b4429); // MRS x9,FPSR
        if (standalone_fp) {
            // Standalone code enters with a clean FPSR. Fold the MXCSR
            // control check into the test instead of calling fp_sync on
            // entry. Only the six low sticky bits may differ from 0x1f80.
            mem(0xb9400000,10,cpu,offsetof(Cpu,mxcsr),4);
            bitwise(Op::Xor,17,10,{zr,true,0x1f80},false,false);
            rr(0x2a400000 | (6 << 10),9,9,17,false);
        } else {
            load(10,frame,offsetof(Frame,fp_allowed));
            rr(0x0a200000,9,9,10); // BIC
        }
        const auto failed = cbnz(9);
        const auto checked = mark();
        if (g.delayed) assignment(*g.delayed);
        commit();
        const auto done = mark();
        cold([=,this,end = halves,held = flags.held,count = flags.count] {
            bind(failed,mark());
            // MXCSR bit 10 is the one control that overlaps FPSR.IXC.
            const auto controls = standalone_fp ? tbnz(17,10) : 0;
            sub_imm(17,9,0x10);
            const auto exact = cbnz(17);
            if (standalone_fp) {
                rr(0x2a000000 | (1 << 10),10,10,9,false); // IXC -> PE
                mem(0xb9000000,10,direct_cpu ? 0 : cpu,offsetof(Cpu,mxcsr),4);
                if (g.last + 1 < block.size()) emit(0xd51b443f); // MSR FPSR,XZR
                bind(b(),checked);
            } else {
                trampoline(offsetof(ArenaStubs,fp_inexact));
                jump_back(checked);
            }
            if (g.fault_count) guard_miss(std::span(group_faults).subspan(g.first_fault,g.fault_count));
            if (standalone_fp) bind(controls,mark());
            bind(exact,mark());
            save_arguments();
            for (auto at : refused_loads) bind(at,mark());
            refused_loads.clear();
            // They may skip a protect() of the group.
            for (unsigned i = 0; i < count; ++i) {
                const auto &from = g.flags.held[i], &to = held[i];
                if (to.lhs != from.lhs) mov(to.lhs,from.lhs);
                if (to.rhs != from.rhs) mov(to.rhs,from.rhs);
                if (to.carry != from.carry) mov(to.carry,from.carry);
            }
            run_exactly(g,end);
            jump_back(done);
        });
    }
    void close_group() { close_group([] {}); }

    // cpu_call touches every pin. Save any otherwise unused callee-saved
    // pairs here, in the wrapper's reserved slots, including on a fault.
    void replay_pins(bool save) {
        if (linked) return;
        // A leaf saved x19/x20 at SP instead of a frame record, so the
        // next pair is free. Only replay needs to call through cpu_call.
        if (leaf) {
            if (save) {
                stp(29,30,31,16);
                add_imm(29,31,16);
            } else ldp(29,30,31,16);
        }
        const auto pins = pins_read | pins_written;
        for (U g = regs::caller_saved_pins; g < regs::pinned_count; g += 2) {
            if (pins & (3u << g)) continue;
            const auto r = regs::pin(g);
            const int at = static_cast<int>(16 + 8 * (r - 19));
            if (save) stp(r,r + 1,31,at);
            else ldp(r,r + 1,31,at);
        }
    }

    void finish_replay() {
        replay_pins(false);
        if (xmm_live) xmm_pins(false,xmm_live);
        if (extended) {
            ldp_post(12,13,31,16);
            load(14,frame,offsetof(Frame,saved) + 8);
        }
    }
    void run_exactly(const Group& g, const Halves& end) {
        // The exact path uses cpu_call, which saves every pin to Cpu. Fill
        // only the missing ones here, leaving the hot wrapper out of it.
        replay_pins(true);
        if (!linked) transfer_pins(base_pins & ~(pins_read | pins_written),false);
        if (g.save_nzcv) read_nzcv(9);
        if (g.save_windows & 3) stp(11,12,frame,offsetof(Frame,saved));
        if ((g.save_windows & 4) || g.save_nzcv) stp(13,9,frame,offsetof(Frame,saved) + 16);
        write_back(g.start);
        if (xmm_live) xmm_pins(true,xmm_live);
        if (extended) {
            // x12 and x13 may hold pins from an earlier block or still
            // be uninitialized. Restore them without touching Cpu in either case.
            stp_pre(12,13,31,-16);
            store(14,frame,offsetof(Frame,saved) + 8);
        }
        default_environment([&] {
            for (auto i = g.first; i <= g.last; ++i) {
                const auto& d = block[i];
                if (d.op == Op::Nop) continue;
                if (&d == g.delayed) {
                    assignment(d);
                    continue;
                }
                snapshots.push_back({g.flags,{},d.rip,i,true});
                const auto s = snapshots.size() - 1;
                if (d.src.kind == Kind::Mem) {
                    address(d,d.src,1);
                    vector_call(vector_access(d,d.src),d.rip);
                    fault(s);
                }
                if (neon_fp(d)) {
                    store_rip(d.rip);
                    emit_neon_fp(*this,d,cpu,frame);
                    if (extended) ldp(12,13,31,0);
                    fault_if_failed(s);
                } else emit_neon(*this,d,cpu,frame);
            }
        });
        finish_replay();
        // A register can be a whole half and the upper part of others. The one
        // that uses the most of it comes last.
        std::array<U,3> whole{};
        U lows = 0;
        for (U h = 0; h < end.size(); ++h) {
            if (end[h].state == Half::Register) whole[end[h].low_bytes / 4] |= 1u << h;
            if (end[h].low_bytes) lows |= 1u << h;
        }
        for (U mask : {whole[2],whole[1],whole[0]}) {
            for (; mask; mask &= mask - 1) {
                const auto h = static_cast<U>(std::countr_zero(mask));
                mem(0x3dc00000,end[h].reg,cpu,half_at(h),16);
            }
        }
        for (; lows; lows &= lows - 1) {
            const auto h = static_cast<U>(std::countr_zero(lows));
            mem(end[h].low_bytes == 4 ? 0xbd400000 : 0xfd400000,end[h].low,cpu,half_at(h),end[h].low_bytes);
        }
        // emit_neon_fp restores FCMP's NZCV from the exact result. fp_sync
        // and the fault tests do not alter it.
        if (extended) {
            if (g.save_nzcv) load(9,frame,offsetof(Frame,saved) + 24);
        } else if ((g.save_windows & 4) || g.save_nzcv) ldp(13,9,frame,offsetof(Frame,saved) + 16);
        if (g.save_nzcv) write_nzcv(9);
        if (extended) {
            if (g.save_windows & 1) load(11,frame,offsetof(Frame,saved));
        } else if (g.save_windows & 3) ldp(11,12,frame,offsetof(Frame,saved));
        if (g.save_guard) imm(13,guard_window);
        // A load that needed a call came here before the rest of the group, so
        // the windows that later loads open there have no address yet.
        for (U r = window_register; r < window_register + windows.size(); ++r)
            if (g.opened & (1u << r)) no_window(r,!(g.untested & (1u << r)));
        // Linked cpu_call restores x15. finish_replay also restored
        // x14 in the extended layout, including any held flags.
        if (g.save_flat && !extended) {
            if (linked) load(14,frame,offsetof(Frame,flat_table));
            else ldp(15,14,frame,offsetof(Frame,flat_base));
        }
    }

    void floating(const Decoded& d) {
        const auto s = fp_shape(d);
        const U count = d.vector_bits / 128u, in = s.wide ? 8 : 4, out = s.wide_result ? 8 : 4;
        const bool memory = d.src.kind == Kind::Mem;
        const U one = d.vex && !s.compares ? U{d.vvvv} : U{d.dst.reg}, dst = d.dst.reg, src = d.src.reg;
        if (memory) vector_load(d);
        if (!s.never_raises && !group) {
            // The group keeps each register whose value Cpu does not have yet.
            // Store those first if too few would be left.
            open_group();
            if (available() < room_for(d)) {
                group.reset();
                flush();
                open_group();
            }
        }
        if (group) group->last = retired;

        if (s.compares) {
            const U right = memory ? scratch_in[0] : vread_low(src,in);
            emit_fp_direct(*this,d,{0,vread_low(one,in),right});
            close_group();
            // At a standalone exit settle_inline reads the live comparison
            // directly. No intervening instruction can clobber it.
            const bool final = !linked && (retired + 1 == block.size() ||
                (retired + 2 == block.size() && block.back().op == Op::Jcc));
            const U nzcv = need && !final && !only_conditions(Nzcv::Float) ? spare() : zr;
            if (nzcv != zr) read_nzcv(nzcv);
            return set_flags({Op::Simd,64,flag_only,static_cast<std::uint8_t>(nzcv)},Nzcv::Float);
        }
        if (s.to_gpr) {
            emit_fp_direct(*this,d,{0,0,memory ? scratch_in[0] : vread_low(src,in)});
            const U next = target(dst,zr);
            close_group([&] {
                if (next == zr) store(0,cpu,reg(dst));
                else mov(next,0);
            });
            return changed(dst);
        }
        std::array<U,2> results{};
        for (U half = 0; half < count; ++half) {
            FpOperands v{.half = half, .scratch_nzcv = live == Nzcv::None};
            const auto start = mark();
            if (memory) v.second = scratch_in[s.half_source ? 0 : half];
            else if (s.from_gpr) v.second = guest_reg(src,9);
            else if (s.scalar || (s.half_source && count == 1)) v.second = vread_low(src,s.scalar ? in : 8);
            else v.second = vector_input(s.half_source ? src : src + 16 * half);
            if (s.reads_first) v.first = s.scalar ? vread_low(one,in) : vector_input(one + 16 * half);
            if (s.fused) v.third = s.scalar ? vread_low(dst,in) : vector_input(dst + 16 * half);
            if (!s.scalar) pair_inputs(start);
            // A packed FMLA/FMLS may consume the destination or a fresh
            // memory addend. Preserve aliases and inputs needed for replay.
            const U addend = s.addend == 1 ? v.first : s.addend == 2 ? v.second : v.third;
            const bool reuse = s.addend && ((s.addend == 2 && memory) ||
                (addend == v.third && references[addend] == 1 &&
                 !((group->locks | loop_locks) & (1u << addend))));
            v.rd = results[half] = reuse ? addend : valloc();
            emit_fp_direct(*this,d,v);
            if (!s.checks_nan) continue;
            // FCMGE (unlike FCMEQ) raises IOC even for quiet NaNs. Let the
            // group's existing FPSR test request exact x86 payload selection.
            // Scalar FMADD and its variants leave the unused lanes zero.
            emit(0x6e20e410 | (s.wide_result ? 1u << 22 : 0) | (v.rd << 16) | (v.rd << 5));
        }
        if (s.scalar) {
            if (!s.fused && d.vex) copy_half(dst,one);
            set_low(dst,results[0],out);
        } else if (s.half_result) {
            if (count == 2) emit(0x6e180400 | (results[1] << 5) | results[0]); // INS D[1]
            set_half(dst,whole(results[0]));
        } else for (U half = 0; half < count; ++half) set_half(dst + 16 * half,whole(results[half]));
        if (d.vex && (count == 1 || s.half_result)) set_half(dst + 16,zeros());
    }

    // ---- other vector instructions ----

    // Copies and zeros without an operation on the contents.
    bool vector_move(const Decoded& d) {
        const bool to_vector = d.dst.kind == Kind::Xmm, from_vector = d.src.kind == Kind::Xmm;
        const U count = d.vector_bits / 128u, dst = d.dst.reg, src = d.src.reg, bytes = d.src.width / 8u;
        if (d.simd_map == 1 && d.variant == 0x77) {
            for (U h = d.vector_bits == 256 ? 0 : 16; h < 32; ++h) set_half(h,zeros());
            return true;
        }
        if (d.simd_map == 3 && d.vex && (d.variant == 0x6618 || d.variant == 0x6619 ||
                                        d.variant == 0x6638 || d.variant == 0x6639)) {
            // VINSERT/EXTRACT{F,I}128. Resolve both inputs before the first
            // rename, since either can be an alias of the destination.
            const U lane = d.aux.imm & 1;
            if (d.variant & 1) {
                const U v = vread(src + 16 * lane);
                if (!to_vector) vector_store(d,v);
                else {
                    set_half(dst,whole(v));
                    set_half(dst + 16,zeros());
                }
            } else {
                if (!from_vector) vector_load(d);
                const U inserted = from_vector ? vread(src) : scratch_in[0];
                const U retained = vread(d.vvvv + 16 * (lane ^ 1));
                set_half(dst + 16 * lane,whole(inserted));
                set_half(dst + 16 * (lane ^ 1),whole(retained));
            }
            return true;
        }
        if (d.simd_map == 2 && d.vex && (d.variant == 0x661a || d.variant == 0x665a)) {
            vector_load(d); // VBROADCAST{F,I}128
            set_half(dst,whole(scratch_in[0]));
            set_half(dst + 16,whole(scratch_in[0]));
            return true;
        }
        if (d.simd_map == 3 && d.variant < 0x664a) {
            if (const U bytes_per_lane = blend_lane_bytes(d)) {
                // A uniform mask in each half is just a pair of aliases.
                // Even a completely masked-out memory operand may fault.
                const U lanes = 16 / bytes_per_lane, all = (1u << lanes) - 1;
                const U lo = d.aux.imm & all, hi = (d.aux.imm >> (lanes & 7)) & all;
                if ((lo && lo != all) || (count == 2 && hi && hi != all)) return false;
                if (!from_vector) vector_load(d);
                const auto select = [&](U half, U mask) {
                    if (!mask) return vread((d.vex ? d.vvvv : dst) + 16 * half);
                    return from_vector ? vread(src + 16 * half) : scratch_in[half];
                };
                const U low = select(0,lo), high = count == 2 ? select(1,hi) : 0;
                set_half(dst,whole(low));
                if (d.vex) set_half(dst + 16,count == 2 ? whole(high) : zeros());
                return true;
            }
        }
        if (d.simd_map == 3 && (d.variant == 0x6606 || d.variant == 0x6646)) {
            // VPERM2F128 / VPERM2I128 only rename halves. Read both before
            // replacing either one, including when dst aliases a source.
            if (!from_vector) vector_load(d);
            const auto select = [&](U control) {
                if (control & 8) return zeros();
                if ((control & 2) && !from_vector) return whole(scratch_in[control & 1]);
                const U h = (control & 2 ? src : d.vvvv) + 16 * (control & 1);
                if (halves[h].state == Half::Zero && !halves[h].low_bytes) return zeros();
                return whole(vread(h));
            };
            const Half low = select(d.aux.imm), high = select(d.aux.imm >> 4);
            set_half(dst,low);
            set_half(dst + 16,high);
            return true;
        }
        if (d.simd_map != 1 && !is_pure_vector_move(d)) return false;
        const auto finish = [&] {
            if (d.vex && count == 1) set_half(dst + 16,zeros());
            return true;
        };
        // MOVLPS/PD and MOVHPS/PD transfer exactly one qword. A low
        // insert can stay split, like a scalar FP result. ZIP selects both
        // lanes without first copying a live register for a destructive INS.
        if (d.simd_map == 1) switch (d.variant) {
        case 0x0013: case 0x6613:
            vector_store(d,vread_low(src,8));
            return true;
        case 0x0017: case 0x6617: {
            const U source = vread(src), high = valloc();
            emit(0x5e180400 | (source << 5) | high); // MOV Dhigh,Vsource.D[1]
            vector_store(d,high);
            return true;
        }
        case 0x0012: case 0x6612: case 0x0016: case 0x6616: {
            const U one = d.vex ? d.vvvv : dst;
            if (!from_vector) vector_load(d);
            if (!(d.variant & 4) && !from_vector) {
                if (d.vex) copy_half(dst,one);
                set_low(dst,scratch_in[0],8);
            } else {
                const bool low = d.variant & 4; // MOVLHPS or a high load uses both low lanes
                const U a = low ? vread_low(one,8) : vread(src);
                const U b = !from_vector ? scratch_in[0] : low ? vread_low(src,8) : vread(one);
                const U out = valloc();
                emit((low ? 0x4ec03800 : 0x4ec07800) | (b << 16) | (a << 5) | out); // ZIP1/2 .2D
                set_half(dst,whole(out));
            }
            return finish();
        }
        default: break;
        }
        if (is_pure_vector_move(d)) {
            if (!to_vector) {
                const U out = d.dst.width / 8u;
                vector_store(d,out < 16 ? vread_low(src,out) : vector_input(src),out == 32 ? vread(src + 16) : 0);
                return true;
            }
            vector_load(d);
            if (bytes >= 16) for (U half = 0; half < count; ++half) set_half(dst + 16 * half,whole(scratch_in[half]));
            else set_half(dst,{Half::Zero,0,static_cast<std::uint8_t>(scratch_in[0]),static_cast<std::uint8_t>(bytes),true,true});
            return finish();
        }
        const auto low_copy = [&](U n) { // a register with only the low bytes of the source
            if (halves[src].low_bytes == n) return touch(halves[src].low);
            const U from = vread_low(src,n), v = valloc();
            emit((n == 8 ? 0x1e604000u : 0x1e204000u) | (from << 5) | v); // FMOV
            return v;
        };
        switch (d.variant) {
        case 0x0010: case 0x0011: case 0x6610: case 0x6611: case 0x0028: case 0x0029: case 0x6628: case 0x6629:
        case 0x666f: case 0x667f: case 0xf36f: case 0xf37f:
            if (!to_vector || !from_vector) return false;
            for (U half = 0; half < count; ++half) copy_half(dst + 16 * half,src + 16 * half);
            return finish();
        case 0xf210: case 0xf211: case 0xf310: case 0xf311: {
            if (!to_vector || !from_vector) return false;
            const U v = low_copy(bytes);
            if (d.vex) copy_half(dst,d.vvvv);
            set_low(dst,v,bytes);
            return finish();
        }
        case 0x666e: case 0x667e: case 0xf37e: case 0x66d6: {
            if (to_vector) {
                U v;
                if (from_vector) v = low_copy(8);
                else {
                    v = valloc();
                    if (pinned(src)) fmov_to_vector(v,guest_reg(src,9),bytes == 8);
                    else mem(bytes == 8 ? 0xfd400000 : 0xbd400000,v,cpu,reg(src),bytes);
                }
                set_half(dst,{Half::Zero,0,static_cast<std::uint8_t>(v),static_cast<std::uint8_t>(from_vector ? 8 : bytes),true,true});
                return finish();
            }
            if (d.dst.kind != Kind::Reg || !from_vector) return false;
            const U v = vread_low(src,d.dst.width / 8u), next = target(dst,9);
            fmov_from_vector(next,v,d.dst.width == 64);
            wrote(dst,next);
            return true;
        }
        case 0x0057: case 0x6657: case 0x66ef: case 0x66f8: case 0x66f9: case 0x66fa: case 0x66fb:
        case 0x6664: case 0x6665: case 0x6666: // XOR, SUB and CMPGT of equal operands
            if (!to_vector || !from_vector || src != (d.vex ? d.vvvv : dst)) return false;
            for (U half = 0; half < count; ++half) set_half(dst + 16 * half,zeros());
            return finish();
        default: return false;
        }
    }

    void vector(const Decoded& d) {
        const U count = d.vector_bits / 128u;
        const bool direct = fp_direct(d), memory = d.src.kind == Kind::Mem;
        if (group && ((!direct && (d.dst.kind != Kind::Xmm || simd_touches_flags(d))) || available() < room_for(d)))
            close_group();
        if (direct) return floating(d);
        if (group) group->last = retired;
        if (vector_move(d)) return;
        if (memory) vector_load(d);
        if (const U word = vector_word(d); word && d.dst.kind == Kind::Xmm && (memory || d.src.kind == Kind::Xmm)) {
            // ABS and DUP have opcode bits in Rm. TRN1/2 for MOVSLDUP
            // and MOVSHDUP use the same second operand for both inputs.
            const bool unary = (word & 0x3e0c00) == 0x200800 || d.variant == 0xf212;
            const U rn = (word >> 5) & 31, rm = (word >> 16) & 31;
            std::array<U,2> results{};
            for (U half = 0; half < count; ++half) {
                const auto start = mark();
                const U second = memory ? scratch_in[half] : vector_input(d.src.reg + 16 * half);
                const U first = unary || (rn && rm) ? second : vector_input((d.vex ? d.vvvv : d.dst.reg) + 16 * half);
                pair_inputs(start);
                U renamed = (word & ~0x3e0u) | ((rn ? second : first) << 5);
                if (!unary) renamed = (renamed & ~0x1f0000u) | ((rm ? second : first) << 16);
                const auto& old = halves[d.dst.reg + 16 * half];
                // This is a single, non-faulting instruction. An unaliased
                // input can take the result, even at a loop's home register.
                const bool reuse = old.state == Half::Register && references[old.reg] == 1 &&
                    (!group || !(group->locks & (1u << old.reg)));
                // Outside a replay group a non-faulting ALU operation
                // can write its home. Cached aliases always own a copy.
                const bool home = !group && !loop_head && !half && in_xmm(d.dst.reg) &&
                    (count == 1 || (old.state == Half::Memory && !old.low_bytes));
                results[half] = home ? regs::first_xmm + d.dst.reg : reuse ? touch(old.reg) : valloc();
                emit(renamed | results[half]);
            }
            for (U half = 0; half < count; ++half)
                set_half(d.dst.reg + 16 * half,results[half] < regs::first_cached_vector ? Half{} : whole(results[half]));
            if (d.vex && count == 1) set_half(d.dst.reg + 16,zeros());
            return;
        }
        if (d.src.kind == Kind::Reg) guest_reg(d.src.reg,9);
        if (d.dst.kind == Kind::Reg) target(d.dst.reg,9);
        std::uint16_t zero_upper = 0;
        for (U r = 0; r < 16; ++r)
            if (halves[r + 16].state == Half::Zero && !halves[r + 16].low_bytes) zero_upper |= static_cast<std::uint16_t>(1u << r);
        const auto start = mark();
        vectors = &hooks;
        bool compared = false;
        // A forward join drops the cached halves. The preceding comparison
        // in the decoded trace may have been skipped on the other edge.
        if (retired && d.simd_map == 1 && d.variant == 0x66d7 && d.vector_bits == 256 &&
            halves[d.src.reg].dirty && halves[d.src.reg + 16].dirty) {
            const auto& prev = block[retired - 1];
            compared = prev.op == Op::Simd && prev.vector_bits == 256 && prev.dst.reg == d.src.reg &&
                ((prev.simd_map == 1 && ((prev.variant >= 0x6674 && prev.variant <= 0x6676) ||
                                         (prev.variant >= 0x6664 && prev.variant <= 0x6666))) ||
                 (prev.simd_map == 2 && (prev.variant == 0x6629 || prev.variant == 0x6637)));
        }
        emit_neon(*this,d,cpu,frame,zero_upper,compared,linked || standalone_fp);
        vectors = nullptr;
        merge_copies(start);
        if (changes_nzcv(d)) live = Nzcv::None;
        if (vector_test(d)) {
            flags_written();
            live = Nzcv::Zero;
        }
        if (d.dst.kind == Kind::Reg) changed(d.dst.reg);
        if (d.dst.kind == Kind::Mem) vector_store(d,scratch_out[0],scratch_out[1]);
    }

    // ---- integer instructions ----

    // The value of a register or immediate. The bits above its width can be
    // anything.
    Source value(const Operand& o, U scratch) {
        if (o.kind == Kind::Imm) return {zr,true,static_cast<std::int64_t>(o.imm)};
        const U r = guest_reg(o.reg,scratch);
        if (!o.high) return {r};
        extract(scratch,r,8,8);
        return {scratch};
    }
    // The same for any operand. Memory changes x0, x1, x9, x10, x16 and x17.
    Source operand(const Decoded& d, const Operand& o, U scratch) {
        if (o.kind != Kind::Mem) return value(o,scratch);
        scalar_load(place(d,o,reads),scratch);
        return {scratch};
    }
    bool in_pin(const Operand& o) const { return o.kind == Kind::Reg && !o.high && pinned(o.reg); }
    // In a register that Held can refer to if the flags are needed.
    Source held_operand(const Decoded& d, const Operand& o, U scratch) {
        return operand(d,o,need && o.kind != Kind::Imm && !in_pin(o) ? spare() : scratch);
    }
    // The same, if the register is about to be overwritten as `dst`.
    Source kept(Source s, const Operand& dst) {
        if (need && !s.immediate && dst.kind == Kind::Reg && pinned(dst.reg) && s.reg == pins[dst.reg])
            s.reg = copy_of(s.reg);
        return s;
    }
    static Held held(Op op, U bits, unsigned form, U left, const Source& right = {}, U carry = zr) {
        return {op,static_cast<std::uint8_t>(bits),static_cast<std::uint8_t>(form),static_cast<std::uint8_t>(left),
                static_cast<std::uint8_t>(right.reg),static_cast<std::uint8_t>(carry),right.immediate,right.value};
    }

    // out = left op right. Sets NZCV as nzcv_for() says if `set` and the width
    // allows it. ADC and SBB take the carry from C, or from a register if narrow.
    void compute(Op op, U bits, U out, U left, const Source& right, U carry, bool set) {
        const bool wide = bits == 64;
        set = set && bits >= 32;
        switch (op) {
        case Op::Add: case Op::Inc: return arithmetic(true,out,left,right,wide,set);
        case Op::Sub: case Op::Dec: return arithmetic(false,out,left,right,wide,set);
        case Op::And: case Op::Or: case Op::Xor: return bitwise(op,out,left,right,wide,set && op == Op::And);
        case Op::Not: return rr(0x2a200000,out,zr,left,wide);
        case Op::Neg: return rr(set ? 0x6b000000 : 0x4b000000,out,zr,left,wide);
        case Op::Adc: case Op::Sbb:
            if (bits < 32) {
                arithmetic(op == Op::Adc,out,left,right,false,false);
                return rr(op == Op::Adc ? 0x0b000000 : 0x4b000000,out,out,carry,false);
            }
            return rr((op == Op::Adc ? 0x1a000000 : 0x5a000000) | (set ? 0x20000000 : 0),out,left,
                      in_register(right,17),wide);
        default: throw std::logic_error("unsupported JIT opcode");
        }
    }
    static Nzcv computed_nzcv(Op op, U bits) {
        if (bits < 32 || op == Op::Or || op == Op::Xor) return Nzcv::None;
        return op == Op::Adc ? Nzcv::Add : op == Op::Sbb ? Nzcv::Sub : nzcv_for(op);
    }
    // The flags of compute(), where `old` is the left operand of NEG.
    void computed_flags(Op op, U bits, U out, const Source& right, U carry, U old) {
        if (op == Op::Not) return;
        if (logical(op) || steps(op)) return set_flags(held(op,bits,flag_only,out),computed_nzcv(op,bits));
        set_flags(held(op,bits,flag_result,out,op == Op::Neg ? Source{old} : right,carry),computed_nzcv(op,bits));
    }

    void compare(const Decoded& d) {
        const U bits = d.dst.width;
        const bool memory = d.src.kind == Kind::Mem;
        if (!need) {
            if (memory || d.dst.kind == Kind::Mem) operand(d,memory ? d.src : d.dst,0);
            return forget_flags();
        }
        const bool same = d.src.kind == Kind::Reg && d.dst.kind == Kind::Reg && d.src.reg == d.dst.reg &&
            d.src.high == d.dst.high;
        Source left, right; // memory first, which changes x0
        if (memory) right = held_operand(d,d.src,0);
        left = held_operand(d,d.dst,0);
        if (!memory) right = same ? left : held_operand(d,d.src,0);
        if (d.op == Op::Cmp) {
            if (same) return set_flags(held(Op::Xor,bits,flag_only,zr));
            if (bits >= 32) {
                const bool final = !linked && (retired + 1 == block.size() ||
                    (retired + 2 == block.size() && block.back().op == Op::Jcc));
                arithmetic(false,final ? 1 : zr,left.reg,right,bits == 64,true);
                if (final) final_compare = mark();
            }
            return set_flags(held(Op::Cmp,bits,flag_operands,left.reg,right),bits >= 32 ? Nzcv::Sub : Nzcv::None);
        }
        if (same) return set_flags(held(Op::Test,bits,flag_only,left.reg));
        const U out = spare();
        bitwise(Op::And,out,left.reg,right,bits == 64,bits >= 32);
        set_flags(held(Op::Test,bits,flag_only,out),bits >= 32 ? Nzcv::Logic : Nzcv::None);
    }

    void alu(const Decoded& d) {
        const U bits = d.dst.width, g = d.dst.reg;
        const bool with_carry = d.op == Op::Adc || d.op == Op::Sbb, memory = d.dst.kind == Kind::Mem;
        U carry = zr;
        if (with_carry) {
            carry = need || bits < 32 ? spare() : 9;
            if (bits < 32) read_carry(carry);
            else carry_in(d.op == Op::Sbb,carry);
        }
        const auto right_operand = [&](U scratch) {
            return d.src.kind == Kind::None ? Source{zr,true,1} : held_operand(d,d.src,scratch);
        };
        if (memory) {
            const Access a = place(d,d.dst,reads | writes);
            const Source right = right_operand(9);
            const U out = need && d.op != Op::Not ? spare() : 0, old = need && d.op == Op::Neg ? spare() : 0;
            scalar_update(a,out,[=,this,op = d.op,set = need] {
                mov(old,0);
                compute(op,bits,out,old,right,carry,set);
            });
            return computed_flags(d.op,bits,out,right,carry,old);
        }
        if (d.src.kind == Kind::Reg && d.src.reg == g && d.src.high == d.dst.high && (d.op == Op::Xor || d.op == Op::Sub)) {
            if (bits < 32) write_register(d.dst,zr);
            else {
                const U next = target(g,zr);
                mov(next,zr);
                wrote(g,next);
            }
            return set_flags(held(Op::Xor,bits,flag_only,zr));
        }
        if (steps(d.op)) supersede(held(d.op,bits,flag_only,zr));
        const Source right = d.op == Op::Not || d.op == Op::Neg ? Source{} :
            logical(d.op) ? right_operand(0) : kept(right_operand(0),d.dst);
        Source old = value(d.dst,9);
        if (d.op == Op::Neg) old = kept(need && !in_pin(d.dst) ? Source{copy_of(old.reg)} : old,d.dst);
        const bool in_place = bits >= 32 && pinned(g);
        const bool persistent = need && d.op != Op::Not && !(pinned(g) && !d.dst.high);
        U out = persistent ? spare() : 10;
        if (in_place) out = target(g,zr);
        compute(d.op,bits,out,old.reg,right,carry,need);
        if (bits >= 32) {
            std::optional<std::int64_t> added;
            if (bits == 64 && right.immediate && (d.op == Op::Add || d.op == Op::Inc)) added = right.value;
            if (bits == 64 && right.immediate && (d.op == Op::Sub || d.op == Op::Dec)) added = -right.value;
            wrote(g,out,added);
        } else write_register(d.dst,out);
        computed_flags(d.op,bits,persistent || in_place ? out : pinned(g) ? pins[g] : zr,right,carry,old.reg);
    }

    // Shifts and rotates. out may be in, but not the count.
    void compute_shift(Op op, U bits, U out, U in, const Source& count) {
        const bool wide = bits == 64;
        const U n = static_cast<U>(count.value);
        if (rotates(op)) {
            if (bits < 32) { // fill a word, so that its rotation does it
                extract(out,in,bits);
                rr(0x2a000000 | (bits << 10),out,out,out,false);
                if (bits == 8) rr(0x2a000000 | (16 << 10),out,out,out,false);
                in = out;
            }
            const U width = wide ? 64 : 32;
            if (count.immediate) {
                const U right = (op == Op::Ror ? n : width - n) & (width - 1);
                return emit((wide ? 0x93c00000 : 0x13800000) | (in << 16) | (right << 10) | (in << 5) | out); // EXTR
            }
            if (op == Op::Rol) rr(0x4b000000,17,zr,count.reg);
            return rr(0x1ac02c00,out,in,op == Op::Rol ? 17 : count.reg,wide);
        }
        if (count.immediate) {
            if (n < bits) return shift_constant(op,out,in,bits,n);
            return op == Op::Sar ? shift_constant(op,out,in,bits,bits - 1) : mov(out,zr);
        }
        if (bits < 32 && op != Op::Shl) {
            extract(out,in,bits,0,op == Op::Sar);
            in = out;
        }
        rr(op == Op::Shl ? 0x1ac02000 : op == Op::Shr ? 0x1ac02400 : 0x1ac02800,out,in,count.reg,wide);
    }
    void shift(const Decoded& d) {
        const U bits = d.dst.width, g = d.dst.reg;
        const bool rotate = rotates(d.op);
        Source count = value(d.src,9);
        if (count.immediate) {
            count.value &= bits == 64 ? 63 : 31;
            if (!count.value && d.dst.kind == Kind::Reg) {
                if (bits != 32) return;
                const U old = guest_reg(g,9), next = target(g,9);
                mov(next,old,false);
                return wrote(g,next);
            }
        }
        const unsigned form = rotate ? flag_result : flag_operands;
        if (d.dst.kind == Kind::Mem) {
            const Access a = place(d,d.dst,reads | writes);
            const U kept_value = need ? spare() : 0;
            scalar_update(a,rotate ? kept_value : 0,[=,this,op = d.op] {
                if (!rotate) mov(kept_value,0);
                compute_shift(op,bits,rotate ? kept_value : 0,0,count);
            });
            if (count.immediate && !count.value) return;
            return set_flags(held(d.op,bits,form,kept_value,count));
        }
        supersede(held(d.op,bits,form,zr,count));
        count = kept(count,d.dst);
        Source old = value(d.dst,need && !rotate && !in_pin(d.dst) ? spare() : 10);
        if (!rotate) old = kept(old,d.dst);
        const bool persistent = need && rotate && !(pinned(g) && !d.dst.high);
        U out = persistent ? spare() : 0;
        if (bits >= 32 && pinned(g)) out = target(g,zr);
        compute_shift(d.op,bits,out,old.reg,count);
        if (bits >= 32) wrote(g,out);
        else write_register(d.dst,out);
        const U shown = rotate ? persistent ? out : pinned(g) ? pins[g] : zr : old.reg;
        set_flags(held(d.op,bits,form,shown,count));
    }

    void multiply(const Decoded& d) {
        const U bits = d.dst.width, g = d.dst.reg;
        const bool three = d.aux.kind != Kind::None;
        const Operand &first = d.src, &second = three ? d.aux : d.dst;
        Source a = held_operand(d,first,0), b = held_operand(d,second,9);
        if (a.immediate) std::swap(a,b);
        supersede(held(Op::Imul,bits,flag_operands,zr));
        a = kept(a,d.dst);
        b = kept(b,d.dst);
        const U right = in_register(b,17);
        const U out = bits >= 32 ? target(g,10) : 10;
        rr(0x1b007c00,out,a.reg,right,bits == 64);
        if (bits >= 32) wrote(g,out);
        else write_register(d.dst,out);
        set_flags(held(Op::Imul,bits,flag_operands,a.reg,b));
    }
    // RDX:RAX = RAX * operand for 32 and 64 bits. IMUL only if its flags are dead.
    void wide_multiply(const Decoded& d) {
        const U bits = d.src.width;
        const bool sign = d.op == Op::Imul;
        const U source = operand(d,d.src,0).reg;
        const U old = guest_reg(Rax,9);
        if (bits == 64) {
            rr(sign ? 0x1b407c00 : 0x1bc07c00,10,old,source); // SMULH or UMULH
            const U low = target(Rax,9);
            rr(0x1b007c00,low,old,source);
            wrote(Rax,low);
        } else {
            emit((sign ? 0x9b207c00 : 0x9ba07c00) | (source << 16) | (old << 5) | 10); // SMULL or UMULL
            const U low = target(Rax,9);
            mov(low,10,false);
            wrote(Rax,low);
            lsr(10,10,32);
        }
        const U high = target(Rdx,9);
        mov(high,10);
        wrote(Rdx,high);
        set_flags(held(Op::Mul,bits,flag_only,high));
    }

    // BT, BTS, BTR and BTC of a 32 or 64 bit register.
    void test_bit(const Decoded& d) {
        const U bits = d.dst.width, g = d.dst.reg;
        const bool wide = bits == 64;
        Source n = value(d.src,9);
        if (n.immediate) n.value &= bits - 1;
        supersede(held(Op::Bt,bits,flag_only,zr));
        const U old = guest_reg(g,10), bit = need ? spare() : 0;
        if (n.immediate) lsr(bit,old,static_cast<U>(n.value),wide);
        else rr(0x1ac02400,bit,old,n.reg,wide);
        if (d.op != Op::Bt) {
            Source mask{17};
            if (n.immediate) {
                const Va one = Va{1} << n.value;
                mask = {zr,true,static_cast<std::int64_t>(d.op == Op::Btr ? ~one : one)};
            } else {
                imm(17,1);
                rr(0x1ac02000,17,17,n.reg,wide);
                if (d.op == Op::Btr) rr(0x2a200000,17,zr,17);
            }
            const U next = target(g,10);
            bitwise(d.op == Op::Bts ? Op::Or : d.op == Op::Btr ? Op::And : Op::Xor,next,old,mask,wide,false);
            wrote(g,next);
        }
        set_flags(held(Op::Bt,bits,flag_only,bit));
    }

    void move(const Decoded& d) {
        if (d.dst.kind == Kind::Reg && d.dst.width == 64 && d.src.kind == Kind::Reg && d.dst.reg == d.src.reg)
            return;
        if (d.dst.kind == Kind::Mem) {
            const Access a = place(d,d.dst,writes);
            return scalar_store(a,in_register(value(d.src,0),0));
        }
        const U g = d.dst.reg, bits = d.dst.width;
        if (bits < 32) return write_register(d.dst,in_register(operand(d,d.src,10),10));
        if (d.src.kind == Kind::Mem) {
            const Access a = place(d,d.src,reads);
            const U next = target(g,0);
            scalar_load(a,next);
            return wrote(g,next);
        }
        const Source s = value(d.src,9);
        const U next = target(g,s.immediate || bits == 32 ? 10 : s.reg);
        if (s.immediate) imm(next,static_cast<Va>(s.value));
        else mov(next,s.reg,bits == 64);
        wrote(g,next);
    }
    // MOVZX, MOVSX, CBW and XLAT.
    void widen(const Decoded& d) {
        const bool sign = d.op == Op::Movsx || d.op == Op::Cbw;
        const U g = d.dst.reg, bits = d.dst.width;
        std::optional<Access> a;
        if (d.src.kind == Kind::Mem) a = place(d,d.src,reads);
        const U source = a ? 0 : guest_reg(d.src.reg,9);
        const U next = bits < 32 ? 0 : target(g,0);
        if (a) scalar_load(*a,next,sign,bits == 64);
        else extend(next,source,d.src.width,d.src.high ? 8 : 0,sign,bits == 64);
        if (bits < 32) write_register(d.dst,next);
        else wrote(g,next);
    }

    void push(U value, U bytes) {
        const auto disp = -std::int64_t{bytes};
        const auto a = window_access(Rsp,disp,bytes,writes,ordered ? bytes : 1);
        const U stack = guest_reg(Rsp,9);
        // Use the new stack pointer itself as the address. Rewind it in
        // the checked path until the store succeeds, including on faults.
        if (!a.window && value != stack && !held_in(stack)) {
            sub_imm(target(Rsp,9),stack,bytes);
            scalar_store({bytes,false,0,0,stack,false,Rsp,disp,guards(writes)},value,true);
            return wrote(Rsp,stack,disp);
        }
        if (a.window) scalar_store(a,value);
        else {
            sub_imm(1,stack,bytes);
            scalar_store({bytes,false,0,0,1,false,Rsp,disp,guards(writes)},value);
        }
        add_to(Rsp,disp);
    }
    void pop(const Decoded& d) {
        const U bytes = d.dst.width / 8u;
        const Access a = at_register(Rsp,0,bytes,reads,ordered ? bytes : 1);
        if (d.dst.kind == Kind::Mem) {
            scalar_load(a,0);
            const U value = spare();
            mov(value,0);
            auto o = d.dst; // its address uses the new stack pointer
            if (o.mem.base == Rsp) o.mem.disp += bytes;
            scalar_store(place(d,o,writes),value);
            return add_to(Rsp,bytes);
        }
        if (bytes == 2 || d.dst.reg == Rsp) {
            scalar_load(a,0);
            add_to(Rsp,bytes);
            return write_register(d.dst,0);
        }
        const U next = target(d.dst.reg,0);
        scalar_load(a,next);
        wrote(d.dst.reg,next);
        add_to(Rsp,bytes);
    }
    void leave(const Decoded& d) {
        const U bytes = d.dst.width / 8u;
        scalar_load(at_register(Rbp,0,bytes,reads,ordered ? bytes : 1),0);
        const U base = guest_reg(Rbp,9), stack = target(Rsp,9);
        add_imm(stack,base,bytes);
        wrote(Rsp,stack);
        write_register(d.dst,0);
    }

    // ---- instructions that use fixed registers or call C++ ----

    static bool reads_flags(const Decoded& d) {
        switch (d.op) {
        case Op::Adc: case Op::Sbb: case Op::Rcl: case Op::Rcr: case Op::Cmc: case Op::Lahf: case Op::Pushf:
        case Op::Setcc: case Op::Cmov: case Op::Jcc: case Op::Adcx: case Op::Adox: return true;
        case Op::Loop: return d.cc != 2;
        case Op::X87: return static_cast<x87::Action>(d.variant) == x87::Action::ConditionalMove;
        default: return false;
        }
    }
    static bool writes_flags(const Decoded& d) { // of the x87 instructions, FCOMI and its variants
        const auto action = static_cast<x87::Action>(d.variant);
        return action >= x87::Action::CompareFlags && action <= x87::Action::CompareQuietFlagsPop;
    }
    static bool replaces_flags(const Decoded& d) {
        switch (d.op) {
        case Op::Adc: case Op::Sbb: case Op::Xadd: case Op::Cmpxchg: case Op::Popf: return true;
        case Op::Simd: return simd_touches_flags(d);
        default: return defines_status(d.op);
        }
    }
    // Empty x9..x14 and x21..x24, and all vector registers before a call. With
    // `rflags` the instruction also changes some of the flags in Cpu.
    void detach(const Decoded& d, bool rflags, bool calls) {
        spares_used |= 0xfu << lhs; // fixed assignments in IntegerCode
        if (rflags && (need || reads_flags(d))) settle();
        else spill_flags();
        if (calls) drop_vectors();
        clobber();
        plain_accesses = true;
    }
    void attach() {
        clobber();
        plain_accesses = false;
    }
    void get(const Decoded& d, const Operand& o, U rd, bool update = false) {
        if (o.kind == Kind::Mem) scalar_load(place(d,o,update ? reads | writes : reads),rd,false,true,update);
        else if (o.kind == Kind::Imm) imm(rd,o.imm);
        else extend(rd,guest_reg(o.reg,rd),o.width,o.high ? 8 : 0,false,true);
    }
    void put(const Decoded& d, const Operand& o, U value) {
        if (o.kind == Kind::Mem) scalar_store(place(d,o,writes),value);
        else write_register(o,value);
    }

    // guest_trap only reads Cpu::rip. The pure trampoline preserves the
    // pins, including any that have not yet been written back to Cpu.
    void raise(U code, std::size_t s, Va rip) {
        store_rip(rip);
        mov(0,frame);
        mov(1,cpu);
        imm(9,code);
        with_frame([&] { pure_call(offsetof(Frame,trap)); });
        fault_if_failed(s);
    }
    // User-space addresses have bits 47..63 clear. Check the high
    // canonical half out of line, before committing any stack change.
    void check_target(U r) {
        const auto s = snapshot();
        asr(9,r,47);
        const auto high = cbnz(9);
        const auto back = mark();
        cold([=,this,rip = current_rip] {
            bind(high,mark());
            add_imm(9,9,1);
            bind(cbz(9),back);
            save_arguments();
            raise(0xc0000005,s,rip);
        });
    }

    // lhs = the old value of the memory at x1, after an atomic update with rhs.
    void atomic_access(const Decoded& d) {
        if (d.op == Op::Cmpxchg) extract(11,guest_reg(Rax,11),d.dst.width);
        else mov(11,zr);
        if (d.op == Op::Adc || d.op == Op::Sbb) {
            load(12,cpu,flags_at);
            extract(12,12,1);
        } else mov(12,zr);
        imm(9,(static_cast<U>(d.op) << 8) | d.dst.width);
        mov(10,rhs);
        mov(0,frame);
        pure_call(offsetof(Frame,atomic));
        fault_if_failed(snapshot());
        mov(lhs,0);
    }
    void locked(const Decoded& d) {
        detach(d,d.op == Op::Adc || d.op == Op::Sbb,true);
        const U bits = d.dst.width;
        if (d.src.kind == Kind::None) imm(rhs,1);
        else get(d,d.src,rhs);
        address(d,d.dst,1);
        atomic_access(d);
        if (need && d.op != Op::Not) {
            if (d.op == Op::Adc || d.op == Op::Sbb) {
                load(aux,cpu,flags_at);
                extract(aux,aux,1);
                if (bits >= 32) {
                    if (d.op == Op::Sbb) rr(0x6b000000,zr,zr,aux);
                    else sub_imm(zr,aux,1,true,true);
                }
            }
            compute(d.op,bits,result,lhs,{rhs},aux,false);
            const Source right = d.op == Op::Neg ? Source{lhs} : Source{rhs};
            const auto h = logical(d.op) || steps(d.op) ? held(d.op,bits,flag_only,result) :
                held(d.op,bits,flag_result,result,right,d.op == Op::Adc || d.op == Op::Sbb ? aux : zr);
            attach();
            return set_flags(h);
        }
        attach();
    }
    void exchange(const Decoded& d) {
        const U bits = d.dst.width;
        const bool memory = d.dst.kind == Kind::Mem, atomic = d.lock || (memory && d.op == Op::Xchg);
        detach(d,false,atomic);
        get(d,d.src,rhs);
        if (memory && !atomic) {
            // Both unlocked exchanges write even on a failed comparison.
            // Check update rights once, and commit no pin before the store.
            const bool compare = d.op == Op::Cmpxchg;
            if (compare) extract(aux,guest_reg(Rax,aux),bits);
            scalar_update(place(d,d.dst,reads | writes),result,[=,this] {
                mov(lhs,0);
                if (compare) {
                    rr(0x6b000000,zr,aux,lhs);
                    csel(result,rhs,lhs,0);
                } else add(result,lhs,rhs);
            });
            if (compare) {
                // The scalar stubs preserve NZCV on a successful return.
                const auto success = b_cond(0);
                write_part(Rax,bits,lhs);
                bind(success,mark());
                attach();
                return set_flags(held(Op::Cmp,bits,flag_operands,aux,{lhs}));
            }
            put(d,d.src,lhs);
            attach();
            return set_flags(held(Op::Add,bits,flag_result,result,{rhs}));
        }
        if (atomic) {
            address(d,d.dst,1);
            atomic_access(d);
        } else get(d,d.dst,lhs,true);
        if (d.op == Op::Cmpxchg) {
            extract(aux,guest_reg(Rax,aux),bits);
            rr(0x4b000000,result,aux,lhs);
            const auto success = cbz(result);
            write_part(Rax,bits,lhs);
            if (memory) bind(success,mark());
            else {
                const auto done = b();
                bind(success,mark());
                put(d,d.dst,rhs);
                bind(done,mark());
            }
            attach();
            return set_flags(held(Op::Cmp,bits,flag_operands,aux,{lhs}));
        }
        if (d.op == Op::Xadd) add(result,lhs,rhs);
        else mov(result,rhs);
        put(d,d.src,lhs);
        if (!memory) put(d,d.dst,result);
        attach();
        if (d.op == Op::Xadd) set_flags(held(Op::Add,bits,flag_result,result,{rhs}));
    }
    void exchange_pair(const Decoded& d) {
        detach(d,true,true);
        const bool wide = d.dst.width == 128;
        address(d,d.dst,1);
        guest_load(lhs,Rax);
        guest_load(rhs,Rdx);
        guest_load(12,Rbx);
        guest_load(13,Rcx);
        if (!wide) {
            insert(lhs,rhs,32,32);
            insert(12,13,32,32);
            mov(rhs,zr);
            mov(13,zr);
        }
        imm(9,d.dst.width / 8);
        mov(10,lhs);
        mov(11,rhs);
        imm(14,d.rip);
        static_assert(sizeof(Memory::Pair) == 16);
        mov(0,frame);
        pure_call(offsetof(Frame,compare_exchange));
        fault_if_failed(snapshot());
        rr(0x4a000000,9,0,lhs);
        if (wide) {
            rr(0x4a000000,10,1,rhs);
            rr(0x2a000000,9,9,10);
        }
        sub_imm(zr,9,0,true,true);
        cset(9,0);
        load(aux,cpu,flags_at);
        insert(aux,9,1,6);
        store(aux,cpu,flags_at);
        const auto success = b_cond(0);
        if (!wide) {
            extract(1,0,32,32);
            mov(0,0,false);
        }
        guest_store(0,Rax);
        guest_store(1,Rdx);
        bind(success,mark());
        attach();
    }
    // The immediate selects a bit within the addressed word. Unlike a
    // register index it cannot move the access out of a checked window.
    void memory_bit(const Decoded& d) {
        const U bits = d.dst.width, shift = static_cast<U>(d.src.imm) & (bits - 1);
        const U bit = need ? spare() : zr;
        if (d.op == Op::Bt) {
            scalar_load(place(d,d.dst,reads),0);
            if (need) lsr(bit,0,shift);
        } else {
            const auto one = Va{1} << shift;
            const auto mask = static_cast<std::int64_t>(d.op == Op::Btr ? ~one : one);
            const Op op = d.op == Op::Bts ? Op::Or : d.op == Op::Btr ? Op::And : Op::Xor;
            scalar_update(place(d,d.dst,reads | writes),0,[=,this] {
                if (bit != zr) lsr(bit,0,shift);
                bitwise(op,0,0,{zr,true,mask},true,false);
            });
        }
        set_flags(held(Op::Bt,bits,flag_only,bit));
    }
    void bit_operation(const Decoded& d) {
        detach(d,true,d.lock);
        const U bits = d.dst.width, shift = static_cast<U>(std::countr_zero(bits));
        const bool memory = d.dst.kind == Kind::Mem;
        const Access at{bits / 8,false,0,0,aux,false,0,0};
        get(d,d.src,rhs);
        if (memory) {
            auto m = d.dst;
            m.mem.segment = SegmentRegister::Ds;
            address(d,m,aux);
            if (d.src.kind == Kind::Reg) {
                extract(9,rhs,bits - shift,shift,true);
                add(aux,aux,9,shift - 3,!m.mem.addr32);
            }
            if (d.dst.mem.segmented()) {
                load(9,cpu,d.dst.mem.segment == SegmentRegister::Fs ? offsetof(Cpu,fs_base) : offsetof(Cpu,gs_base));
                add(aux,aux,9);
            }
        }
        extract(rhs,rhs,shift);
        imm(9,1);
        rr(0x1ac02000,rhs,9,rhs); // LSLV mask
        if (!memory) get(d,d.dst,lhs);
        else if (d.lock) {
            mov(1,aux);
            atomic_access(d);
        } else if (d.op == Op::Bt) scalar_load(at,lhs);
        if (!d.lock && d.op != Op::Bt) {
            const U word = d.op == Op::Bts ? 0x2a000000 : d.op == Op::Btr ? 0x0a200000 : 0x4a000000;
            if (memory) scalar_update(at,result,[=,this] {
                mov(lhs,0);
                rr(word,result,lhs,rhs);
            });
            else {
                rr(word,result,lhs,rhs);
                put(d,d.dst,result);
            }
        }
        rr(0x6a000000,zr,lhs,rhs); // TST old,mask
        cset(9,1);
        load(10,cpu,flags_at);
        insert(10,9,1,0);
        store(10,cpu,flags_at);
        attach();
    }
    void shift_double(const Decoded& d) {
        detach(d,true,true);
        const U bits = d.dst.width;
        const bool left = d.op == Op::Shld;
        get(d,d.dst,lhs,true);
        get(d,d.aux,rhs);
        get(d,d.src,aux);
        double_shift(d);
        put(d,d.dst,result);
        if (need) {
            load(0,cpu,flags_at);
            imm(1,(static_cast<U>(left ? Op::Shl : Op::Shr) << 8) | bits);
            mov(9,lhs);
            mov(10,rhs);
            mov(11,result);
            pure_call(offsetof(Frame,flags));
            store(0,cpu,flags_at);
            if (bits == 16) { // CF of a count above 16 comes from the pair
                sub_imm(zr,rhs,17,true,true);
                const auto done = b_cond(3);
                if (left) {
                    imm(9,32);
                    rr(0x4b000000,9,9,rhs);
                } else offset(9,rhs,-1);
                rr(0x1ac02400,9,aux,9);
                load(10,cpu,flags_at);
                insert(10,9,1,0);
                store(10,cpu,flags_at);
                bind(done,mark());
            }
        }
        attach();
    }

    // One call for all iterations of REP MOVS or STOS that fit in the budget and
    // touch only plain memory. aux = the iterations left. Returns the branch
    // taken after it. Falls through, with nothing changed, if there are none.
    std::size_t repeat_plain(bool source, U bytes) {
        load(9,cpu,flags_at);
        const auto descending = tbnz(9,10);
        lsr(10,regs::budget,regs::budget_shift);
        add_imm(10,10,1); // the block has already paid for one
        rr(0x6b000000,zr,10,aux);
        csel(10,10,aux,3);
        mov(1,guest_reg(Rdi,1));
        mov(9,guest_reg(source ? Rsi : Rax,9));
        imm(11,bytes);
        imm(12,!source);
        mov(0,frame);
        pure_call(offsetof(Frame,repeat));
        const auto checked = cbz(0);
        rr(0x4b000000,aux,aux,0);
        guest_store(aux,Rcx);
        const U shift = static_cast<U>(std::countr_zero(bytes));
        for (const U g : {Rdi,Rsi}) {
            if (g == Rsi && !source) continue;
            const U old = guest_reg(g,9), next = target(g,9);
            add(next,old,0,shift);
            wrote(g,next);
        }
        rr(0x4b000000 | (regs::budget_shift << 10),regs::budget,regs::budget,0);
        adjust_budget(1);
        const auto done = b();
        bind(descending,mark());
        bind(checked,mark());
        return done;
    }

    // One restartable REP iteration is one engine step. Stores the next PC.
    void string_operation(const Decoded& d) {
        const bool compare = d.op == Op::Cmps || d.op == Op::Scas;
        const bool source = d.op == Op::Movs || d.op == Op::Lods || d.op == Op::Cmps;
        const U width = d.dst.width, bytes = width / 8;
        detach(d,compare || !linked,false);
        flush();
        std::size_t none{}, repeated{};
        if (d.rep) {
            store_rip(d.rip);
            guest_load(aux,Rcx);
            if (d.addr32) mov(aux,aux,false);
            none = cbz(aux);
        }
        const bool plain = linked && d.rep && (d.op == Op::Movs || d.op == Op::Stos) && !d.addr32 &&
            !d.src.mem.segmented();
        if (plain) repeated = repeat_plain(source,bytes);
        prepare_accesses();
        Operand accumulator;
        accumulator.kind = Kind::Reg;
        accumulator.reg = Rax;
        accumulator.width = static_cast<std::uint16_t>(width);
        if (compare) {
            get(d,source ? d.src : accumulator,lhs);
            get(d,d.dst,rhs);
            rr(0x4b000000,result,lhs,rhs,width == 64);
            if (width < 32) extract(result,result,width);
        } else {
            get(d,source ? d.src : accumulator,result);
            put(d,d.op == Op::Lods ? accumulator : d.dst,result);
        }
        load(9,cpu,flags_at);
        extract(9,9,1,10);
        imm(10,bytes);
        rr(0x4b000000 | (static_cast<U>(std::countr_zero(bytes) + 1) << 10),10,10,9); // negative if DF is set
        const auto advance = [&](U g) {
            const U old = guest_reg(g,11), next = target(g,11);
            add(next,old,10,0,!d.addr32);
            wrote(g,next);
        };
        if (source) advance(Rsi);
        if (d.op != Op::Lods) advance(Rdi);
        std::size_t repeat{};
        if (d.rep) {
            offset(aux,aux,-1);
            guest_store(aux,Rcx);
            if (compare) {
                const auto exhausted = cbz(aux);
                repeat = d.rep == 0xf3 ? cbz(result) : cbnz(result);
                bind(exhausted,mark());
            } else {
                if (plain) bind(repeated,mark());
                repeat = cbnz(aux);
            }
        }
        if (compare) inline_status(Op::Cmp,width,lhs,rhs,result);
        if (d.rep) bind(none,mark());
        store_rip(d.next);
        if (d.rep) bind(repeat,mark());
        attach();
    }

    void gather(const Decoded& d) {
        drop_vectors();
        flat();
        plain_accesses = true;
        const U width = d.src.width / 8u, index = d.aux.width / 8u;
        const U lanes = d.vector_bits / (8 * std::max(width,index)), used = lanes * width;
        const auto lane = [](U r, U offset) { return half_at(offset < 16 ? r : r + 16) + (offset & 15); };
        for (U at = 0; at < used; at += 16) {
            const U mask = lane(d.vvvv,at);
            if (used == 8) mem(0xfd400000,0,cpu,mask,8);
            else mem(0x3dc00000,0,cpu,mask,16);
            emit(width == 8 ? 0x4ee0a800 : 0x4ea0a800); // CMLT v0.2D/4S,v0,#0
            mem(0x3d800000,0,cpu,mask,16);
        }
        if (used <= 16) {
            store(zr,cpu,lane(d.vvvv,16));
            store(zr,cpu,lane(d.vvvv,24));
        }
        const U write = width == 8 ? 0xf9000000 : 0xb9000000;
        for (U i = 0; i < lanes; ++i) {
            const U mask = lane(d.vvvv,i * width);
            mem(0xb9400000,9,cpu,mask,4);
            const auto skip = cbz(9);
            mem(index == 8 ? 0xf9400000 : 0xb9800000,10,cpu,lane(d.aux.reg,i * index),index);
            address(d,d.src,1,true,10);
            scalar_load({width,false,0,0,1,false,0,0},0);
            mem(write,0,cpu,lane(d.dst.reg,i * width),width);
            mem(write,zr,cpu,mask,width);
            bind(skip,mark());
        }
        for (U at = used; at < 32; at += 8) store(zr,cpu,lane(d.dst.reg,at));
        plain_accesses = false;
    }

    void floating_stack(const Decoded& d) {
        store_rip(current_rip);
        constexpr U base = offsetof(Cpu,x87), status = base + offsetof(X87State,status);
        using enum x87::Action;
        const auto action = static_cast<x87::Action>(d.variant);
        std::size_t valid_xcr{};
        switch (action) {
        case ReadXcr:
            mov(9,guest_reg(Rcx,9),false);
            valid_xcr = cbz(9);
            break;
        case Init:
            static_assert(offsetof(X87State,control) == 0 && offsetof(X87State,status) == 2 &&
                          offsetof(X87State,tags) == 4 && offsetof(X87State,opcode) == 6);
            imm(9,0x0000ffff0000037f);
            store(9,cpu,base);
            store(zr,cpu,base + offsetof(X87State,ip));
            store(zr,cpu,base + offsetof(X87State,dp));
            static_assert(offsetof(X87State,ip_selector) == 24 && offsetof(X87State,dp_selector) == 26);
            mem(0xb9000000,zr,cpu,base + offsetof(X87State,ip_selector),4);
            return;
        case Clear:
            mem(0x79400000,9,cpu,status,2);
            imm(10,0x7f00);
            rr(0x0a000000,9,9,10);
            mem(0x79000000,9,cpu,status,2);
            return;
        case StatusAx:
            mem(0x79400000,0,cpu,status,2);
            write_part(Rax,16,0);
            return;
        case StoreStatus: case StoreControl: {
            const Access a = place(d,d.dst,2,writes,ordered ? 2 : 1);
            mem(0x79400000,0,cpu,action == StoreStatus ? status : base,2);
            scalar_store(a,0);
            return;
        }
        default: break;
        }
        default_environment([&] {
            const auto& operand = d.dst.kind == Kind::Mem ? d.dst : d.src;
            if (operand.kind == Kind::Mem) {
                address(d,operand,1);
                mov(9,1);
            } else mov(9,zr);
            imm(10,d.aux.imm);
            load(16,frame,offsetof(Frame,x87));
            load(16,16,8 * d.variant);
            call_cpu();
            fault_if_failed(snapshot());
        });
        if (action == ReadXcr) {
            const auto done = b();
            bind(valid_xcr,mark());
            imm(9,x87::xcr0);
            guest_store(9,Rax);
            guest_store(zr,Rdx);
            bind(done,mark());
        }
    }
    void mmx_wait() {
        constexpr U base = offsetof(Cpu,x87);
        mem(0x79400000,9,cpu,base + offsetof(X87State,status),2);
        mem(0x79400000,10,cpu,base + offsetof(X87State,control),2);
        rr(0x0a200000,9,9,10);
        extract(9,9,6);
        const auto clear = cbz(9);
        Decoded wait{};
        wait.variant = static_cast<std::uint16_t>(x87::Action::Wait);
        floating_stack(wait);
        bind(clear,mark());
    }
    void mmx_commit(const Decoded& d) {
        constexpr U base = offsetof(Cpu,x87);
        if (d.variant == 0x77) {
            imm(9,0xffff);
            mem(0x79000000,9,cpu,base + offsetof(X87State,tags),2);
        } else {
            mem(0x79400000,9,cpu,base + offsetof(X87State,status),2);
            insert(9,zr,3,11);
            mem(0x79000000,9,cpu,base + offsetof(X87State,status),2);
            mem(0x79000000,zr,cpu,base + offsetof(X87State,tags),2);
        }
    }
    // The mask must be read before the destination is renamed. The memory
    // stub preserves the vector cache, including on an actual C++ fallback.
    void masked_move(const Decoded& d) {
        const bool store = d.dst.kind == Kind::Mem, wide = d.vector_bits == 256;
        const auto& operand = store ? d.dst : d.src;
        if (store) {
            const auto lo = vread(d.src.reg);
            if (wide) stp_q(lo,vread(d.src.reg + 16),frame,scratch_at);
            else mem(0x3d800000,lo,frame,scratch_at,16);
        }
        address(d,operand,1);
        imm(0,vector_descriptor(vector_access(d,operand)));
        close_windows(1u << 12); // emit_vector_mask uses x12 for the lane bits
        const auto start = mark();
        vectors = &hooks;
        emit_vector_mask(*this,d,cpu);
        vectors = nullptr;
        merge_copies(start);
        literal(17,d.rip);
        access_stub(offsetof(AccessStubs,vector));
        fault(snapshot());
        if (store) return;
        const U lo = valloc(), hi = wide ? valloc() : 0;
        if (wide) ldp_q(lo,hi,frame,scratch_at);
        else mem(0x3dc00000,lo,frame,scratch_at,16);
        set_half(d.dst.reg,whole(lo));
        set_half(d.dst.reg + 16,wide ? whole(hi) : zeros());
    }

    // Vector instructions that find their operands in Cpu.
    void detached_vector(const Decoded& d) {
        if (!d.mmx() && masked_lane_bytes(d)) return masked_move(d);
        const bool fp = neon_fp(d), strings = simd_touches_flags(d) && !fp;
        // (V)STMXCSR and (V)LDMXCSR are ordinary dword accesses. Check
        // reserved bits on the value we actually loaded, before changing
        // either environment. A fault must still see the old MXCSR.
        if (d.simd_map == 1 && d.variant == 0xae) {
            if (d.cc == 3) {
                const auto a = place(d,d.dst,writes);
                mem(0xb9400000,0,cpu,offsetof(Cpu,mxcsr),4);
                return scalar_store(a,0);
            }
            scalar_load(place(d,d.src,reads),0);
            lsr(9,0,16,false);
            const auto bad = cbnz(9);
            cold([=,this,s = Snapshot{flags,save_halves(),d.rip,retired}] {
                bind(bad,mark());
                write_back(s.halves);
                snapshots.push_back({s.flags,{},s.rip,s.retired});
                raise(0xc0000005,snapshots.size() - 1,s.rip);
            });
            mem(0xb9000000,0,cpu,offsetof(Cpu,mxcsr),4);
            if (linked || standalone_fp) start_fp();
            return;
        }
        detach(d,false,true);
        const auto transfer = [&](const Operand& o) {
            address(d,o,1);
            imm(0,vector_descriptor(vector_access(d,o)));
            emit_vector_mask(*this,d,cpu);
            imm(17,d.rip);
            access_stub(offsetof(AccessStubs,vector));
            fault(snapshot());
        };
        if (d.enters_mmx()) mmx_wait();
        if (d.src.kind == Kind::Mem) transfer(d.src);
        if (d.src.kind == Kind::Reg && pinned(d.src.reg)) pins_read |= 1u << d.src.reg;
        if (d.dst.kind == Kind::Reg && pinned(d.dst.reg)) pins_written |= 1u << d.dst.reg;
        if (fp) {
            uses_all_pins();
            store_rip(d.rip);
            if (d.dst.kind == Kind::Mem) {
                address(d,d.dst,1);
                store(1,frame,scratch_at);
            }
            default_environment([&] {
                emit_neon_fp(*this,d,cpu,frame);
                fault_if_failed(snapshot());
            });
        } else {
            if (strings) {
                pins_read |= 1u << Rax | 1u << Rdx;
                pins_written |= 1u << Rcx;
                pins_read |= 1u << Rcx;
            }
            emit_neon(*this,d,cpu,frame);
            if (d.dst.kind == Kind::Mem) transfer(d.dst);
        }
        if (d.enters_mmx()) mmx_commit(d);
        attach();
        if (simd_touches_flags(d)) flags_written();
    }

    void enter(const Decoded& d) {
        detach(d,false,true);
        flat();
        const std::int64_t bytes = d.dst.width / 8;
        const auto nesting = static_cast<int>(d.aux.imm);
        const auto at = [&](U r) { return Access{static_cast<U>(bytes),false,0,0,r,false,0,0}; };
        guest_load(lhs,Rbp);
        guest_load(aux,Rsp);
        offset(aux,aux,-bytes);
        mov(rhs,aux);
        scalar_store(at(aux),lhs);
        if (nesting > 1) {
            const auto copy = mark();
            offset(lhs,lhs,-bytes);
            scalar_load(at(lhs),result);
            offset(aux,aux,-bytes);
            scalar_store(at(aux),result);
            offset(9,rhs,-(nesting - 1) * bytes);
            rr(0x4b000000,9,aux,9);
            bind(cbnz(9),copy);
        }
        if (nesting) {
            offset(aux,aux,-bytes);
            scalar_store(at(aux),rhs);
        }
        offset(aux,aux,-static_cast<std::int64_t>(d.src.imm),17);
        mov(0,frame);
        mov(1,aux);
        pure_call(offsetof(Frame,check_stack));
        fault_if_failed(snapshot());
        put(d,d.dst,rhs);
        guest_store(aux,Rsp);
        attach();
    }

    // ---- leaving a block ----

    std::size_t prefix_gap() const { return save_at ? 3 - saved_words : 0; }
    std::uint32_t offset_of(std::size_t word) const { // the chain marker is not published
        return static_cast<std::uint32_t>((word - 1 - prefix_gap()) * sizeof(U));
    }
    void to_dispatcher() { leave_chain(offsetof(ChainContext,hub)); }

    // Unpatched exits often end a chain while the next block still has
    // to be compiled. With no entry in way zero, way one must be empty
    // too (update_fast_link inserts at the front, clear_fast_link promotes
    // the survivor). Only a service can then extend the chain. Share this
    // cold tail across all exits. x9 is the PC, x16 the way-zero entry,
    // x17 the leave stub (loaded along with the table).
    void dispatch_miss() {
        if (miss_tail) return jump_back(miss_tail);
        miss_tail = mark();
        fixed_sequence<10>([](a64::Code& c) {
            c.store(9,regs::cpu,rip_at);
            const auto occupied = c.cbnz(16);
            c.load(10,regs::frame,chain_at(offsetof(ChainContext,service_dispatch)));
            const auto disabled = c.cbz(10);
            c.load(11,regs::frame,chain_at(offsetof(ChainContext,direct_limit)));
            c.rr(0x6b000000,zr,9,11);
            const auto service = c.b_cond(2); // HS
            c.fix19(disabled,c.mark());
            c.br(17);
            c.fix19(occupied,c.mark());
            c.fix19(service,c.mark());
            c.load(16,regs::frame,chain_at(offsetof(ChainContext,hub)));
            c.br(16);
        });
    }
    void load_table() {
        static_assert(offsetof(ChainContext,table) == offsetof(ChainContext,leave) + 8);
        ldp(17,16,frame,chain_at(offsetof(ChainContext,leave)));
    }
    void unpatched(Va pc) {
        literal(9,pc);
        load_table();
        const auto offset = static_cast<U>(link_index(pc) * sizeof(FastLink) + offsetof(FastLink,entry));
        if (offset >= 32768) emit(0x91400210 | ((offset >> 12) << 10)); // ADD x16,x16,#pages,LSL #12
        load(16,16,offset >= 32768 ? offset & 4095 : offset);
        dispatch_miss();
    }

    // Only the pins, the flags and Cpu keep state from here on.
    void leave_state(bool restore = true) {
        close_group();
        flush();
        if (linked) {
            spill_flags();
            if (restore) shared_pins();
        } else settle();
    }
    // Patch the first instruction of the fallback itself. Only a CALL
    // needs a separate branch, so BL's return address is the next exit.
    void constant_exit(Va pc, bool call = false) {
        const auto at = mark();
        if (link_options().direct && canonical_address(pc)) exits.push_back({pc,offset_of(at),offset_of(at),false,call});
        if (!call) return unpatched(pc);
        b();
        cold([=,this] {
            bind(at,mark());
            unpatched(pc);
        });
    }
    void conditional_exit(U cond, Va pc) {
        const auto at = b_cond(cond);
        cold([=,this] {
            bind(at,mark());
            if (link_options().direct) exits.push_back({pc,offset_of(at),offset_of(mark()),true,false});
            unpatched(pc);
        });
    }
    // Go to a canonical PC. Each site has its own indirect branch and
    // so its own prediction.
    void lookup_exit(bool call, U pc = 10) {
        if (!link_options().site_lookup) {
            store(pc,cpu,rip_at);
            return to_dispatcher();
        }
        rr(0x4a400000 | (11u << 10),9,pc,pc);
        load_table();
        insert_zero(9,9,static_cast<U>(fast_table_bits),4);
        add(16,16,9);
        ldp(11,16,16,0);
        if (guest) bitwise(Op::Xor,11,11,{zr,true,static_cast<std::int64_t>(link_guest)},true,false);
        rr(0x4b000000,11,11,pc);
        const auto miss = cbnz(11);
        emit((call ? 0xd63f0000 : 0xd61f0000) | (16u << 5)); // BLR or BR
        cold([=,this] {
            bind(miss,mark());
            mov(9,pc);
            dispatch_miss();
        });
    }
    // Remember the return PC in x9 and the host address after the call. Returns
    // the ADR of the latter.
    std::size_t push_return() {
        mem(0x39400000,0,frame,chain_at(offsetof(ChainContext,return_top)),1);
        add_imm(0,0,sizeof(ReturnEntry),false);
        mem(0x39000000,0,frame,chain_at(offsetof(ChainContext,return_top)),1);
        emit(0x8b200000 | (0u << 16) | (frame << 5) | 16);   // ADD x16,x20,w0,UXTB
        const auto at = mark();
        adr(17,0);
        if (guest) bitwise(Op::Or,9,9,{zr,true,static_cast<std::int64_t>(link_guest)},true,false);
        stp(9,17,16,static_cast<int>(chain_at(offsetof(ChainContext,returns))));
        return at;
    }

    void end_call(const Decoded& d) {
        leave_state(false);
        const bool constant = d.dst.kind == Kind::Imm;
        if (constant && !canonical_address(d.dst.imm)) return end_trap(0xc0000005);
        U pc = 10;
        if (!constant) {
            if (in_pin(d.dst) && d.dst.width == 64 && !(d.op == Op::Call && d.dst.reg == Rsp))
                pc = guest_reg(d.dst.reg,10);
            else get(d,d.dst,10);
            check_target(pc);
        }
        if (d.op == Op::Call) {
            literal(9,d.next);
            push(9,8);
        }
        if (!linked) {
            if (constant) {
                const auto distance = static_cast<std::int64_t>(d.dst.imm - d.next);
                if (d.op == Op::Call && distance >= -4095 && distance <= 4095) offset(pc,9,distance);
                else literal(pc,d.dst.imm);
            }
            return store(pc,cpu,rip_at);
        }
        shared_pins();
        const bool returns = d.op == Op::Call && link_options().returns;
        const auto host = returns ? push_return() : 0;
        if (constant) constant_exit(d.dst.imm,returns);
        else lookup_exit(returns,pc);
        if (!returns) return;
        fix19(host,mark()); // counts words like a conditional branch
        constant_exit(d.next);
    }
    void end_return(const Decoded& d) {
        leave_state(false);
        scalar_load(at_register(Rsp,0,8,reads,ordered ? 8 : 1),10);
        return_to(d);
    }
    void return_to(const Decoded& d) {
        const std::int64_t bytes = 8 + static_cast<std::int64_t>(d.src.imm);
        if (!linked || !link_options().returns) {
            check_target(10);
            add_to(Rsp,bytes);
            if (linked) { shared_pins(); lookup_exit(false); }
            else store(10,cpu,rip_at);
            return;
        }
        const auto s = snapshot();
        shared_pins();
        mem(0x39400000,9,frame,chain_at(offsetof(ChainContext,return_top)),1);
        emit(0x8b200000 | (9u << 16) | (frame << 5) | 16);   // ADD x16,x20,w9,UXTB
        ldp(11,30,16,static_cast<int>(chain_at(offsetof(ChainContext,returns))));
        if (guest) bitwise(Op::Xor,11,11,{zr,true,static_cast<std::int64_t>(link_guest)},true,false);
        rr(0x4b000000,11,11,10);
        // Keys of empty entries and of the other kind of code have a bit set
        // that no canonical address has.
        rr(0x2a400000 | (62 << 10),11,11,10); // ORR x11,x11,x10,LSR #62
        const auto miss = cbnz(11);
        sub_imm(9,9,sizeof(ReturnEntry),false);
        mem(0x39000000,9,frame,chain_at(offsetof(ChainContext,return_top)),1);
        const U stack = guest_reg(Rsp,0);
        offset(stack,stack,bytes,17);
        ret();
        cold([=,this,rip = d.rip] {
            bind(miss,mark());
            extract(9,10,48,0,true);
            rr(0x4b000000,9,9,10);
            const auto bad = cbnz(9);
            offset(stack,stack,bytes,17);
            lookup_exit(false);
            bind(bad,mark());
            raise(0xc0000005,s,rip);
        });
    }
    void end_trap(U code) {
        drop_vectors();
        raise(code,snapshot(),current_rip);
    }
    // Let a taken Jcc skip a straight-line arm without dispatching. Only the
    // fallthrough may do the loads or stores. Its fault snapshots still use
    // the original block length. Do not combine transfers across the join.
    bool branch_forward(const Decoded& jump, std::size_t end, bool vector_arm) {
        const auto count = end - retired - 1;
        const auto skip = b_cond(condition(jump.cc));
        const auto before = flags;
        const auto incoming = live;
        const auto* skipped = vector_arm ? save_halves() : nullptr;
        const auto saved_windows = windows;
        const bool flat_before = flat_ready, guard_before = guard_ready;
        const auto limit = std::exchange(straight_end,end);
        while (++retired < end) instruction(block[retired]);
        if (vector_arm) {
            close_group();
            drop_vectors();
        }
        straight_end = limit;
        --retired;

        // Pins have fixed homes. A window is reusable only if both edges
        // have the very same checked range and base in that register.
        for (unsigned i = 0; i < windows.size(); ++i) {
            auto& w = windows[i];
            const auto& old = saved_windows[i];
            if (!old.open || w.base != old.base || w.lo != old.lo || w.hi != old.hi ||
                w.align != old.align || w.rights != old.rights || w.guarded != old.guarded ||
                w.tested != old.tested) w.open = false;
        }
        flat_ready &= flat_before;
        guard_ready &= guard_before;
        std::size_t next = end;
        const bool changed_flags = flags != before;
        // A load-only arm can touch a window without changing either
        // the cached translation or the comparison consumed at the join.
        if (changed_flags || !flags.count || live != incoming) live = Nzcv::None;
        const bool merge = changed_flags && need_flags(block,next);
        if (merge) spill_flags();
        if (changed_flags) flags = {};
        cold([=,this,join = mark()] {
            bind(skip,mark());
            if (merge) store_flags(before);
            write_back(skipped);
            adjust_budget(count);
            jump_back(join);
        });
        return true;
    }

    // A short forward Jcc can rejoin this trace without a dispatcher edge.
    // Predicate the assignments and refund exactly the skipped instructions.
    // Both arms have identical flag and vector state. Invalidate affected
    // windows even for a constant LEA, since only one arm advances its base.
    bool fold_forward(const Decoded& jump) {
        if (careful || loop_head || (guard_mode == Guard::On && guard_seen) || jump.dst.imm < jump.next)
            return false;
        std::size_t end = retired + 1;
        bool predicate = true, vector_arm = false;
        for (; end < straight_end && block[end].rip != jump.dst.imm; ++end) {
            const auto& d = block[end];
            if (end > retired + 32 || d.rip > jump.dst.imm || !keeps_windows(d) ||
                (branch(d.op) && !continues(d))) return false;
            vector_arm |= d.op == Op::Simd;
            if (d.op == Op::Nop) continue;
            if (end > retired + 3 || !in_pin(d.dst) || d.dst.width < 32 ||
                (d.op != Op::Lea && (d.src.kind == Kind::Mem ||
                    (d.op != Op::Mov && d.op != Op::Movzx && d.op != Op::Movsx)))) predicate = false;
        }
        // The join may be the fallthrough immediately outside the decoded
        // trace. Both paths can use the same patchable exit in that case.
        if (end == block.size()) {
            if (branch(block.back().op) || block.back().next != jump.dst.imm) return false;
        } else if (block[end].rip != jump.dst.imm) return false;
        if (!predicate) return branch_forward(jump,end,vector_arm);
        const auto count = static_cast<U>(end - retired - 1);
        if (!count) return true;
        const auto taken = condition(jump.cc);
        adjust_budget(count,false,9);
        csel(regs::budget,9,regs::budget,taken);
        while (++retired < end) {
            const auto& d = block[retired];
            if (d.op == Op::Nop) continue;
            const auto g = d.dst.reg;
            const U old = guest_reg(g,9), next = target(g,0);
            U source = 0;
            if (d.op == Op::Lea) address(d,d.src,0,d.dst.width == 64);
            else if (d.src.kind == Kind::Imm) literal(0,d.dst.width == 64 ? d.src.imm : static_cast<U>(d.src.imm));
            else {
                source = guest_reg(d.src.reg,0);
                if (d.op != Op::Mov) {
                    extend(0,source,d.src.width,d.src.high ? 8 : 0,d.op == Op::Movsx,d.dst.width == 64);
                    source = 0;
                } else if (d.dst.width == 32) {
                    mov(0,source,false);
                    source = 0;
                }
            }
            // A skipped 32-bit write preserves *all* of the old register.
            csel(next,old,source,taken);
            wrote(g,next);
        }
        --retired;
        return true;
    }

    // A Jcc in the middle of a trace. The code after it keeps all state,
    // including NZCV, and only the way out stores it.
    void side_exit(const Decoded& d) {
        // TEST r,r and a deferred logical result already have the exact
        // value for JZ/JNZ. CBZ leaves any other live condition untouched.
        const bool zero = d.cc / 2 == 2 && live == Nzcv::None && flags.count &&
                          logical(top().op) && top().bits >= 32;
        const auto at = zero ? jump((top().bits == 64 ? 0xb4000000u : 0x34000000u) |
                                    ((d.cc & 1) << 24) | top().lhs)
                             : b_cond(condition(d.cc));
        cold([=,this,s = Snapshot{flags,save_halves(),d.rip,retired + 1}] {
            bind(at,mark());
            store_flags(s.flags);
            write_back(s.halves);
            refund(s.retired);
            shared_pins();
            constant_exit(d.dst.imm);
        });
    }

    // Engine::needs_guard is a publication decision. Even a non-guest
    // block can be writable, and first_entry skips the guard in either
    // case. Only a self B patched to the *unguarded* entry authorizes a
    // local loop. Read that word once, using the same PC-relative addressing
    // as literal pools. A guard, an unlinked exit or a budget prefix takes
    // the ordinary exit on the very first taken edge.
    static constexpr U stride = result, loop_floor = aux;
    static constexpr unsigned external_bit = 62;
    void restore_loop_budget() {
        if (loop_head && guard_mode != Guard::On) add(regs::budget,regs::budget,loop_floor);
    }
    void begin_loop() {
        const auto& last = block.back();
        if (careful || guest || !link_options().direct || (last.op != Op::Jcc && last.op != Op::Jmp) ||
            last.dst.kind != Kind::Imm || last.dst.imm != block.front().rip ||
            !canonical_address(last.dst.imm) || (!simple_trace && !std::ranges::all_of(block,keeps_windows))) return;

        // One subtraction charges all instructions and increments the
        // low block counter. Stop at the higher of zero and the budget
        // after the last permitted hop. Bias x28 by that floor, adding
        // it back at every exit (including faults and trace side exits).
        // The guard miss stub needs the real remaining budget to withhold.
        imm(stride,(Va{block.size()} << regs::budget_shift) - 1);
        load(9,frame,chain_at(offsetof(ChainContext,hop_limit)));
        and_mask(10,regs::budget,regs::budget_shift);
        rr(0x6b000000,9,9,10);
        csel(9,9,zr,8); // HI
        rr(0x1b008000 | (regs::budget << 10),loop_floor,9,stride); // MSUB
        sub_imm(zr,loop_floor,0,true,true);
        csel(loop_floor,loop_floor,zr,5); // PL
        if (guard_mode != Guard::On) rr(0x4b000000,regs::budget,regs::budget,loop_floor);
        loop_probe = jump(0x18000009); // LDR w9, self exit
        emit(0x5280000a);              // MOVZ w10, low 16 bits of expected B
        emit(0x72a0000a);              // MOVK w10, high 16 bits
        rr(0x6b000000,zr,9,10,false);
        imm(10,Va{1} << external_bit);
        csel(stride,stride,10,0);

        // The memory stubs preserve the base registers. Hoist only the
        // bases, not the page permissions, which another thread can change.
        // Find values consumed before their first definition, including
        // two-address SSE operations and the original addend of an FMA.
        U inputs = 0, outputs = 0, room = 0;
        for (const auto& d : block) {
            if (d.op != Op::Lea && (d.dst.kind == Kind::Mem || d.src.kind == Kind::Mem ||
                d.op == Op::Push || d.op == Op::Pop || d.op == Op::Leave)) {
                if (!extended) prepare_accesses();
            }
            if (d.op != Op::Simd) continue;
            const bool inplace = d.dst.kind == Kind::Xmm && d.src.kind == Kind::Xmm &&
                (!d.vex || d.vvvv == d.dst.reg) && vector_word(d);
            room = std::max(room,inplace ? d.vector_bits / 64u : room_for(d));
            const U lanes = d.vector_bits == 256 ? 0x10001u : 1u;
            const auto read = [&](U r) { inputs |= (lanes << r) & ~outputs; };
            if (d.src.kind == Kind::Xmm) read(d.src.reg);
            if (d.dst.kind != Kind::Xmm) continue;
            if (fp_direct(d)) {
                const auto shape = fp_shape(d);
                if (shape.reads_first) read(d.vex && !shape.compares ? d.vvvv : d.dst.reg);
                if (shape.fused) read(d.dst.reg);
                if (shape.compares) continue;
            } else if (vector_word(d)) read(d.vex ? d.vvvv : d.dst.reg);
            outputs |= (d.vex ? 0x10001u : lanes) << d.dst.reg;
        }
        const auto capacity = regs::cached_vectors - std::min(room,regs::cached_vectors);
        for (U input = inputs & outputs; input && carried < std::min<std::size_t>(capacity,accumulators.size());
             input &= input - 1) {
            const U h = static_cast<U>(std::countr_zero(input)), v = vread(h);
            accumulators[carried++] = {h,v};
            loop_locks |= 1u << v;
            // From iteration two onward Cpu may be stale even before the
            // first instruction. Fault and side-exit snapshots must see it.
            halves[h].dirty = true;
            dirty_halves |= 1u << h;
        }
        for (U input = inputs & ~outputs; input && static_cast<U>(std::popcount(loop_locks)) < capacity; input &= input - 1)
            loop_locks |= 1u << vread(static_cast<U>(std::countr_zero(input)));
        loop_head = mark();
    }

    void latch_vectors() {
        if (!carried) return flush();
        U other = dirty_halves;
        for (unsigned i = 0; i < carried; ++i) other &= ~(1u << accumulators[i].half);
        write_back(halves,other);
        // A rename may permute several accumulators. If a later copy needs
        // this home, preserve it in a different dead scratch register for
        // each source. Nothing can call out between here and the back edge.
        for (unsigned i = 0; i < carried; ++i) {
            const auto [h,v] = accumulators[i];
            const auto& x = halves[h];
            if (x.state == Half::Register && x.reg == v && !x.low_bytes) continue;
            bool saved = false;
            for (unsigned j = i + 1; j < carried; ++j) {
                auto& later = halves[accumulators[j].half];
                if (!later.uses(v)) continue;
                if (!saved) mov_v(i,v);
                saved = true;
                if (later.reg == v) later.reg = static_cast<std::uint8_t>(i);
                if (later.low == v) later.low = static_cast<std::uint8_t>(i);
            }
            const bool save_low = x.low_bytes && x.low == v && x.state != Half::Zero && x.reg != v;
            if (save_low) mov_v(7,v); // v0..5 can still hold parallel-copy sources
            if (x.state == Half::Register) mov_v(v,x.reg);
            else if (x.state == Half::Memory) load_half_value(v,h);
            else if (x.low_bytes) { mov_v(v,x.low); continue; }
            else zero_v(v);
            if (x.low_bytes) insert_low(v,save_low ? 7 : x.low,x.low_bytes);
        }
    }
    void store_accumulators() {
        for (unsigned i = 0; i < carried; ++i) {
            const auto [h,v] = accumulators[i];
            if (in_xmm(h)) mov_v(regs::first_xmm + h,v);
            else if (i + 1 < carried && !in_xmm(accumulators[i + 1].half) &&
                     half_at(accumulators[i + 1].half) == half_at(h) + 16)
                stp_q(v,accumulators[++i].home,cpu,static_cast<int>(half_at(h)));
            else mem(0x3d800000,v,cpu,half_at(h),16);
        }
    }

    // A trace can also test for exit at its head (or in the middle)
    // and end in an unconditional back edge. Its side exits already
    // refund the unexecuted suffix, including the final JMP.
    void end_loop(std::optional<U> taken = {}) {
        if (spares_used & ((1u << stride) | (1u << loop_floor))) throw Retry{};
        // A non-faulting, unconditional flag definition at the top
        // kills the last iteration's flags. Otherwise even a fault on
        // the first load needs the preceding iteration's status.
        std::size_t first = 0;
        const bool spill = need_flags(block,first);
        if (spill) spill_flags();
        latch_vectors();
        const auto done = taken ? b_cond(*taken ^ 1) : 0;
        if (guard_mode == Guard::On) {
            rr(0x4b000000,regs::budget,regs::budget,stride);
            rr(0x6b000000,zr,regs::budget,loop_floor);
            bind(b_cond(10),loop_head); // GE
        } else {
            rr(0x6b000000,regs::budget,regs::budget,stride);
            bind(b_cond(5),loop_head); // PL
        }
        add(regs::budget,regs::budget,stride);
        restore_loop_budget();
        store_accumulators();
        if (!spill) store_flags(flags);
        const auto external = tbnz(stride,external_bit);
        shared_pins();
        store_rip(block.front().rip);
        leave_chain(offsetof(ChainContext,leave));
        fix14(external,mark());
        shared_pins();
        const auto entry = 1 + guard_words + prefix_gap();
        const auto word = *a64::branch_to(static_cast<std::int64_t>(entry) - static_cast<std::int64_t>(mark()));
        fix19(loop_probe,mark());
        words[loop_probe + 1] |= (word & 0xffff) << 5;
        words[loop_probe + 2] |= (word >> 16) << 5;
        constant_exit(block.front().rip);
        if (!taken) return;
        bind(done,mark());
        restore_loop_budget();
        store_accumulators();
        if (!spill) store_flags(flags);
        shared_pins();
        constant_exit(block.back().next);
    }

    void end_conditional(const Decoded& d) {
        U taken;
        if (d.op == Op::Jcc) {
            if (linked && !loop_head && float_equality(live,d.cc) && canonical_address(d.dst.imm)) {
                leave_state();
                const auto unordered = b_cond(6); // VS
                const auto different = b_cond(1); // NE
                bind(unordered,mark());
                constant_exit(d.cc & 1 ? d.next : d.dst.imm);
                bind(different,mark());
                return constant_exit(d.cc & 1 ? d.dst.imm : d.next);
            }
            if (counted) {
                const auto repeat = condition(d.cc);
                sub_imm(15,15,1);
                const auto spent = cbz(15);
                bind(b_cond(repeat),loop_head);
                bind(spent,mark());
            }
            if (!linked) leave_state();
            taken = condition(d.cc);
            if (linked && loop_head) return end_loop(taken);
            if (linked) leave_state();
        } else {
            if (reads_flags(d)) settle();
            leave_state();
            count_test(d);
            taken = d.op == Op::Jcxz ? 0 : 1;
        }
        if (!canonical_address(d.dst.imm)) {
            const auto s = snapshot();
            const auto bad = b_cond(taken);
            if (d.op == Op::Loop) guest_store(9,Rcx);
            cold([=,this,rip = current_rip] {
                bind(bad,mark());
                save_arguments();
                raise(0xc0000005,s,rip);
            });
            if (linked) constant_exit(d.next);
            else store_rip(d.next);
            return;
        }
        if (d.op == Op::Loop) guest_store(9,Rcx);
        if (linked) {
            conditional_exit(taken,d.dst.imm);
            return constant_exit(d.next);
        }
        const bool pair = pair_status();
        literal(10,d.next);
        const auto distance = static_cast<std::int64_t>(d.dst.imm - d.next);
        if (distance >= -4095 && distance <= 4095) offset(17,10,distance);
        else literal(17,d.dst.imm);
        csel(10,17,10,taken);
        if (pair) stp(10,9,cpu,rip_at);
        else store(10,cpu,rip_at);
    }

    // ---- the block ----

    void instruction(const Decoded& d) {
        current_rip = d.rip;
        spare_locks = vector_locks = 0;
        if (retired >= next_flags) {
            next_flags = retired + 1;
            need = need_flags(block,next_flags);
        }
        keep = need && !replaces_flags(d);
        if (group && d.op != Op::Nop) {
            if (d.op != Op::Simd) {
                if (delay_assignment(d)) return;
                close_group();
            } else if (group->delayed && (d.src.kind != Kind::Xmm || d.dst.kind != Kind::Xmm))
                close_group(); // subsequent address or GPR operands may depend on the assignment
        }
        if ((flags.count || live != Nzcv::None) && !keep && !reads_flags(d) && !may_fault(d)) forget_flags();
        // A full-width ALU update of a pin from memory needs one spare
        // for its source. Its old flags survive only on the fault path.
        if (need && flags.count && d.op != Op::Jcc) {
            const bool pin_load = !keep && in_pin(d.dst) && d.dst.width >= 32 &&
                d.src.kind == Kind::Mem && defines_status(d.op) && d.op != Op::Test;
            make_room(d.op == Op::Setcc || d.op == Op::Cmov || pin_load ? 1 : 3);
        }
        const bool memory = d.dst.kind == Kind::Mem;
        if ((memory || d.src.kind == Kind::Mem || d.op == Op::Push || d.op == Op::Pop) && transfer_run(d)) return;
        if (retired + 1 < block.size() && branch(d.op)) {
            if (!linked || !continues(d)) throw std::logic_error("branch inside an A64 block");
            if (d.op == Op::Jcc && !fold_forward(d)) side_exit(d);
            return;
        }
        switch (d.op) {
        case Op::Nop: break;
        case Op::Mov: move(d); break;
        case Op::Movzx: case Op::Movsx: case Op::Cbw: case Op::Xlat: widen(d); break;
        case Op::Cwd: {
            const U old = guest_reg(d.src.reg,9), next = d.dst.width < 32 ? 0 : target(d.dst.reg,0);
            extend(next,old,1,d.src.width - 1u,true,d.dst.width == 64);
            if (d.dst.width < 32) write_register(d.dst,next);
            else wrote(d.dst.reg,next);
            break;
        }
        case Op::Lea: {
            if (d.dst.width < 32) {
                address(d,d.src,0);
                write_register(d.dst,0);
                break;
            }
            const U next = target(d.dst.reg,0);
            address(d,d.src,next,d.dst.width == 64);
            wrote(d.dst.reg,next,change(d,d.dst.reg),&d);
            break;
        }
        case Op::Cmp: case Op::Test: compare(d); break;
        case Op::Add: case Op::Sub: case Op::And: case Op::Or: case Op::Xor: case Op::Not: case Op::Neg:
        case Op::Inc: case Op::Dec: case Op::Adc: case Op::Sbb:
            if (d.lock) locked(d);
            else alu(d);
            break;
        case Op::Shl: case Op::Shr: case Op::Sar: case Op::Rol: case Op::Ror: shift(d); break;
        case Op::Imul: case Op::Mul:
            if (d.dst.kind != Kind::None) multiply(d);
            else if (d.src.width >= 32 && (d.op == Op::Mul || !need)) wide_multiply(d);
            else {
                detach(d,true,false);
                get(d,d.src,rhs);
                wide_product(d);
                attach();
            }
            break;
        case Op::Push: {
            const Source s = operand(d,d.dst,0);
            push(in_register(s,0),d.dst.width / 8u);
            break;
        }
        case Op::Pop: pop(d); break;
        case Op::Leave: leave(d); break;
        case Op::Setcc: {
            const U out = memory ? 0 : 10;
            if (float_equality(live,d.cc)) {
                cset(out,d.cc & 1);
                // VC keeps EQ/NE. On unordered select one or zero.
                rr((d.cc & 1) ? 0x1a807000 : 0x1a807400,out,out,zr);
            } else cset(out,condition(d.cc));
            put(d,d.dst,out);
            break;
        }
        case Op::Cmov: {
            const bool fp_eq = float_equality(live,d.cc);
            const U cond = fp_eq ? d.cc & 1 : condition(d.cc);
            const U source = operand(d,d.src,0).reg, old = guest_reg(d.dst.reg,9);
            const U next = d.dst.width < 32 ? 10 : target(d.dst.reg,10);
            if (fp_eq) {
                csel(17,source,old,cond,d.dst.width == 64);
                csel(next,17,cond ? old : source,7,d.dst.width == 64);
            } else csel(next,source,old,cond,d.dst.width == 64);
            if (d.dst.width < 32) write_register(d.dst,next);
            else wrote(d.dst.reg,next);
            break;
        }
        case Op::Movbe: case Op::Bswap: {
            const U bits = d.dst.width;
            const U word = bits == 64 ? 0xdac00c00 : bits == 32 ? 0x5ac00800 : 0x5ac00400; // REV or REV16
            const U source = operand(d,d.op == Op::Movbe ? d.src : d.dst,0).reg;
            const U next = memory || bits < 32 ? 0 : target(d.dst.reg,0);
            emit(word | (source << 5) | next);
            if (memory || bits < 32) put(d,d.dst,0);
            else wrote(d.dst.reg,next);
            break;
        }
        case Op::Simd:
            if (vector_gather(d)) {
                close_group();
                gather(d);
            } else if (simple_trace || keeps_vectors(d) || fp_direct(d) || (d.simd_map == 1 && d.variant == 0x77 && !d.mmx())) {
                if (d.simd_map == 1 && d.variant == 0x77) close_group();
                vector(d);
            } else {
                close_group();
                detached_vector(d);
            }
            break;
        case Op::X87:
            detach(d,writes_flags(d) || reads_flags(d),true);
            floating_stack(d);
            attach();
            break;
        case Op::Bt: case Op::Bts: case Op::Btr: case Op::Btc:
            if (!memory && d.dst.width >= 32) test_bit(d);
            else if (memory && !d.lock && d.src.kind == Kind::Imm) memory_bit(d);
            else bit_operation(d);
            break;
        case Op::Xchg: case Op::Xadd: case Op::Cmpxchg: exchange(d); break;
        case Op::CmpxchgPair: exchange_pair(d); break;
        case Op::Rcl: case Op::Rcr:
            detach(d,true,false);
            get(d,d.dst,lhs,true);
            get(d,d.src,rhs);
            rotate_carry(d);
            put(d,d.dst,result);
            store(aux,cpu,flags_at);
            attach();
            break;
        case Op::Shld: case Op::Shrd: shift_double(d); break;
        case Op::Lar: case Op::Lsl: case Op::Verr: case Op::Verw:
            detach(d,true,false);
            get(d,d.src,rhs);
            descriptor_query(d);
            attach();
            break;
        case Op::Cpuid:
            detach(d,false,false);
            cpuid();
            attach();
            break;
        case Op::Rdpid:
            mem(0xb9400000,0,cpu,offsetof(Cpu,tsc_aux),4);
            put(d,d.dst,0);
            break;
        case Op::Rdtsc: case Op::Rdtscp:
            detach(d,false,true);
            if (d.op == Op::Rdtscp) {
                emit(0xd503399f); // DSB ISHLD
                mem(0xb9400000,9,cpu,offsetof(Cpu,tsc_aux),4);
                guest_store(9,Rcx);
            }
            pure_call(offsetof(Frame,timestamp));
            extract(1,0,32,32);
            mov(0,0,false);
            guest_store(0,Rax);
            guest_store(1,Rdx);
            attach();
            break;
        case Op::Clflush:
            detach(d,false,true);
            address(d,d.src,1);
            mov(0,frame);
            pure_call(offsetof(Frame,flush));
            fault_if_failed(snapshot());
            attach();
            break;
        case Op::Adcx: case Op::Adox: case Op::Andn: case Op::Bextr: case Op::Blsi:
        case Op::Blsmsk: case Op::Blsr: case Op::Bzhi: case Op::Mulx: case Op::Pdep:
        case Op::Pext: case Op::Rorx: case Op::Sarx: case Op::Shlx: case Op::Shrx: {
            const bool status = d.op == Op::Adcx || d.op == Op::Adox || d.op == Op::Andn || d.op == Op::Bextr ||
                d.op == Op::Blsi || d.op == Op::Blsmsk || d.op == Op::Blsr || d.op == Op::Bzhi;
            detach(d,status,false);
            get(d,d.src,rhs);
            if (d.op == Op::Adcx || d.op == Op::Adox) get(d,d.dst,lhs);
            else if (d.aux.kind != Kind::None && d.op != Op::Mulx) get(d,d.aux,lhs);
            bit_manipulation(d);
            put(d,d.dst,result);
            attach();
            break;
        }
        case Op::Crc32: {
            detach(d,false,false);
            get(d,d.dst,lhs);
            get(d,d.src,rhs);
            const U size = static_cast<U>(std::countr_zero(d.src.width)) - 3;
            rr(0x1ac05000 | (size << 10),result,lhs,rhs,d.src.width == 64);
            put(d,d.dst,result);
            attach();
            break;
        }
        case Op::Bsr: case Op::Bsf: case Op::Lzcnt: case Op::Tzcnt: case Op::Popcnt:
            detach(d,true,false);
            get(d,d.src,rhs);
            scan(d);
            attach();
            break;
        case Op::Div: case Op::Idiv:
            detach(d,false,true);
            store_rip(d.rip);
            get(d,d.src,rhs);
            division(d);
            fault_if_failed(snapshot());
            attach();
            break;
        case Op::Clc: case Op::Stc: case Op::Cmc: case Op::Lahf: case Op::Sahf:
            detach(d,true,false);
            status_transfer(d);
            attach();
            break;
        case Op::Fence: dmb_ish(); break;
        case Op::Cld: case Op::Std:
            load(9,cpu,flags_at);
            imm(10,d.op == Op::Std);
            insert(9,10,1,10);
            store(9,cpu,flags_at);
            break;
        case Op::Pushf:
            detach(d,true,false);
            load(result,cpu,flags_at);
            imm(9,0xfcffff);
            rr(0x0a000000,result,result,9);
            push(result,d.dst.width / 8u);
            attach();
            break;
        case Op::Popf: {
            detach(d,true,false);
            const U bytes = d.dst.width / 8u;
            scalar_load(at_register(Rsp,0,bytes,reads,ordered ? bytes : 1),result);
            add_to(Rsp,bytes);
            status_transfer(d);
            attach();
            flags_written();
            break;
        }
        case Op::Enter: enter(d); break;
        case Op::Movs: case Op::Stos: case Op::Lods: case Op::Cmps: case Op::Scas: string_operation(d); break;
        case Op::Jcc: case Op::Loop: case Op::Jcxz: end_conditional(d); break;
        case Op::Jmp:
            if (loop_head) return end_loop();
            if (d.dst.kind == Kind::Imm && canonical_address(d.dst.imm)) {
                leave_state();
                if (linked) constant_exit(d.dst.imm);
                else store_rip(d.dst.imm);
                break;
            }
            [[fallthrough]];
        case Op::Call: end_call(d); break;
        case Op::Ret: end_return(d); break;
        case Op::Int3: case Op::Ud2: case Op::Privileged: case Op::FastFail:
            leave_state();
            end_trap(d.op == Op::Int3 ? 0x80000003 : d.op == Op::Ud2 ? 0xc000001d :
                     d.op == Op::Privileged ? 0xc0000096 : 0xc0000409);
            if (linked) to_dispatcher();
            break;
        default: throw std::logic_error("unsupported JIT opcode");
        }
        if (careful && !branch(d.op)) {
            close_group();
            settle();
            drop_vectors();
            clobber();
        }
    }

    // Assemble invariant runs once, including their internal branches.
    // The local static is per (captureless) emitter, not just per size.
    template<std::size_t N, class F> void fixed_sequence(F) {
        static const auto sequence = [] {
            a64::Code c;
            F{}(c);
            if (c.mark() != N) throw std::logic_error("A64 sequence length");
            std::array<U,N> result{};
            std::copy(c.words.begin(),c.words.end(),result.begin());
            return result;
        }();
        words.insert(words.end(),sequence.begin(),sequence.end());
    }
    // See guard_words. Misses leave with the PC of this block.
    void enter_linked() {
        fixed_sequence<guard_words>([](a64::Code& c) {
            c.emit(0xd2800011);                                 // MOVZ x17,#index
            c.ldp(11,16,regs::frame,static_cast<int>(chain_at(offsetof(ChainContext,rev))));
            static_assert(offsetof(ChainContext,direct_revisions) == offsetof(ChainContext,rev) + 8);
            c.load(11,11,0);
            c.ldr_index(16,16,17);
            c.load(9,regs::frame,chain_at(offsetof(ChainContext,hop_limit)));
            c.and_mask(10,regs::budget,regs::budget_shift);
            c.rr(0x6b000000,zr,9,10);
            c.ccmp(11,16,0,8);                                  // HI: EQ if still validated
            c.b_cond(1);
        });
        const auto refused = mark() - 1;
        adjust_budget(block.size(),true);
        const auto spent = budget_branch = branch_bit(regs::budget,63,true);
        add_imm(regs::budget,regs::budget,1);
        cold([=,this,pc = block.front().rip] {
            bind(spent,mark());
            adjust_budget(block.size());
            bind(refused,mark());
            store_rip(pc);
            leave_chain(offsetof(ChainContext,leave));
        });
    }

    // On the straight-line leaf path Cpu and Frame are used exclusively as
    // load/store bases. Keep either incoming argument which is never written.
    // The emitters here have no writeback addressing, calls or implicit GPR
    // results. Be conservative about Rd, even for stores and SIMD. A pair
    // load also has Rt2. Branch targets and literal fixups stay in place.
    void fold_arguments() {
        if (!leaf || careful || (!borrowed() && !std::ranges::all_of(block,keeps_windows))) return;
        U written = 0;
        for (const U w : words) {
            if ((w & 0xff000010) == 0x54000000) continue; // B.cond
            if ((w & 0xff20fc0f) == 0x1e202000) continue; // FCMP[E]
            if ((w & 31) < 2 && vector_use(w).d >= VectorUse::Read) continue;
            written |= 1u << (w & 31);
            if ((w & 0x3e400000) == 0x28400000) written |= 1u << ((w >> 10) & 31);
            if ((written & 3) == 3) return;
        }
        direct_cpu = !(written & 1);
        direct_frame = !(written & 2);
        for (U& w : words) {
            if ((w & 0x0e000000) != 0x08000000 && (w & 0x0e000000) != 0x0c000000) continue;
            if ((w & 0x3b000000) == 0x18000000) continue; // PC-relative LDR
            const U base = (w >> 5) & 31;
            if (direct_cpu && base == cpu) w ^= cpu << 5;
            if (direct_frame && base == frame) w ^= (frame ^ 1) << 5;
        }
    }

    void lower_block(bool try_loop, bool try_extended) {
        const auto& last = block.back();
        if (block.size() > 255) throw std::logic_error("A64 block length");
        standalone_fp = !linked && std::ranges::any_of(block,[](const Decoded& d) {
            return d.op == Op::Simd && fp_direct(d) && !fp_shape(d).never_raises;
        });
        if (linked) {
            emit(chain_meta_magic | link_options().meta() | static_cast<U>(guard_mode) << chain_meta_guard_shift);
            enter_linked();
            chain_layout(try_extended,try_loop);
            if (try_loop) begin_loop();
        } else if (!standalone_fp && !careful) choose_pins();
        if (counted) {
            load(14,frame,offsetof(Frame,budget));
            mov(15,14);
            loop_head = mark();
        }
        for (; retired < block.size(); ++retired) instruction(block[retired]);
        if (!branch(last.op)) {
            leave_state();
            if (!linked || last.op == Op::Popf || last.op == Op::Clflush) store_rip(last.next);
            if (linked && (last.op == Op::Popf || last.op == Op::Clflush)) to_dispatcher();
            else if (linked) constant_exit(last.next);
        } else if (strings(last.op) && linked) { shared_pins(); to_dispatcher(); }

        const auto used_pins = pins_read | pins_written, used_spares = spares_used;
        U preserved = used_spares | (1u << cpu) | (1u << frame);
        if (!linked) {
            leaf = !calls_helper;
            if (borrowed() && !leaf) throw Retry{};
            fold_arguments();
            if (direct_cpu) transfer_pins(pins_written,true,0);
            if (counted) {
                rr(0x4b000000,0,14,15);
                if (std::has_single_bit(retired)) lsl(0,0,static_cast<U>(std::countr_zero(retired)));
                else {
                    imm(9,retired);
                    rr(0x1b007c00,0,0,9);
                }
            } else imm(0,retired);
            epilogue = mark();
            for (U g = regs::caller_saved_pins; g < regs::pinned_count; ++g)
                if (used_pins & (1u << g)) preserved |= 1u << pins[g];
            finish(preserved);
        }
        for (std::size_t code = 0, site = 0; code < cold_code.size() || site < fault_sites.size();) {
            if (code < cold_code.size()) {
                const auto f = cold_code[code++];
                f.run(f.capture);
                continue;
            }
            const auto [at,s] = fault_sites[site++];
            // snapshot() already shares state between accesses to the
            // same instruction. Patch all its branches in constant time.
            if (!snapshots[s].stub) {
                snapshots[s].stub = mark();
                emit_fault(snapshots[s]);
            }
            bind(at,snapshots[s].stub);
        }
        if (linked) {
            if (!guard_misses.empty()) {
                for (const auto at : guard_misses) bind(at,mark());
                imm(17,block.front().rip);
                load(16,frame,offsetof(Frame,stubs));
                load(16,16,offsetof(ArenaStubs,guard_miss));
                br(16);
            }
            place_constants();
            // All body-relative references move together, except the two
            // entry checks which branch over the saves to the refused exit.
            if (const auto gap = prefix_gap()) {
                words.erase(words.begin() + save_at + saved_words,words.begin() + save_at + 3);
                words[guard_words] -= static_cast<U>(gap << 5);
                words[budget_branch] -= static_cast<U>(careful ? gap : gap << 5);
                for (auto& [at,slow] : guard_faults) { at -= gap; slow -= gap; }
            }
            if (exits.size() > 255) throw std::logic_error("too many direct exits");
            if (guard_mode == Guard::On) {
                if (mark() > UINT16_MAX) throw Retry{};
                std::ranges::sort(guard_faults);
                for (const auto& [at,slow] : guard_faults) emit(static_cast<U>((at - 1) << 16 | (slow - 1)));
                emit(static_cast<U>(guard_faults.size()));
            }
            words[0] |= static_cast<U>(exits.size()) << chain_meta_exit_shift;
            for (const auto& exit : exits) {
                emit(static_cast<U>(exit.target));
                emit(static_cast<U>(exit.target >> 32));
                emit(exit.offset | (exit.conditional ? 1u : 0u) | (exit.call ? 2u : 0u));
                emit(exit.fallback_offset);
            }
            return;
        }
        if ((pins_read | pins_written) != used_pins || spares_used != used_spares) throw std::logic_error("A64 late register use");
        wrap(preserved);
    }

    void transfer_pins(U mask, bool save, U base = zr) {
        if (base == zr) base = cpu;
        while (mask) {
            const auto g = static_cast<U>(std::countr_zero(mask));
            if (mask & (2u << g)) {
                if (save) stp(pins[g],pins[g + 1],base,reg(g));
                else ldp(pins[g],pins[g + 1],base,reg(g));
            } else if (save) store(pins[g],base,reg(g));
            else load(pins[g],base,reg(g));
            mask &= ~(3u << g);
        }
    }

    // Fall through into the return sequence. Only fault exits branch here.
    static constexpr int saved = 112;
    void finish(U preserved) {
        if (!direct_cpu) transfer_pins(pins_written,true);
        for (U r = leaf ? 21 : 19; r < 29; r += 2)
            if (preserved & (3u << r)) ldp(r,r + 1,31,static_cast<int>(16 + 8 * (r - 19)));
        if (standalone_fp) {
            if (cold_arguments()) ldp_post(9,10,31,saved);
            else ldp(9,10,31,96);
            emit(0xd51b4409); // MSR FPCR,x9
            emit(0xd51b442a); // MSR FPSR,x10
        }
        if (!leaf) ldp_post(29,30,31,saved);
        else if (cold_arguments()) {
            if (!standalone_fp && (preserved >> 21)) offset(31,31,saved);
        } else if (!borrowed()) ldp_post(cpu,frame,31,saved);
        else if (preserved >> 21) offset(31,31,saved);
        ret();
    }

    // Make it an AAPCS64 function (Cpu*, Frame*) that returns the instruction count.
    void wrap(U preserved) {
        place_constants();

        prologue = mark();
        if (!leaf) {
            stp_pre(29,30,31,-saved);
            emit(0x910003fd); // mov x29,sp
        } else if (cold_arguments()) {
            if (standalone_fp) {
                emit(0xd53b4409); // MRS x9,FPCR
                emit(0xd53b442a); // MRS x10,FPSR
                stp_pre(9,10,31,-saved);
            } else if (preserved >> 21) offset(31,31,-saved);
        } else if (!borrowed()) stp_pre(cpu,frame,31,-saved);
        else if (preserved >> 21) offset(31,31,-saved);
        for (U r = leaf ? 21 : 19; r < 29; r += 2)
            if (preserved & (3u << r)) stp(r,r + 1,31,static_cast<int>(16 + 8 * (r - 19)));
        if (!direct_cpu) mov(cpu,0);
        if (!direct_frame) mov(frame,1);
        if (standalone_fp) {
            if (!cold_arguments()) {
                emit(0xd53b4409); // MRS x9,FPCR
                emit(0xd53b442a); // MRS x10,FPSR
                stp(9,10,31,96);
            }
            start_fp();
        }
        transfer_pins((pins_read | pins_written) & ~overwritten,false,direct_cpu ? 0 : cpu);
    }
};

} // namespace

const X87Entry* x87_entries() noexcept {
    static constexpr auto table = make_x87_entries(std::make_index_sequence<x87::count>{});
    return table.data();
}

const LinkOptions& link_options() noexcept {
    static const LinkOptions options = [] {
        LinkOptions o;
        const char* v = std::getenv("TRANSMUTE_WIN64_OPT");
        for (std::string_view rest = v ? v : ""; !rest.empty();) {
            const auto token = rest.substr(0, rest.find(','));
            if (token == "nodirect") o.direct = false;
            else if (token == "nositeic") o.site_lookup = false;
            else if (token == "noras") o.returns = false;
            else if (token == "notrace") o.traces = false;
            rest.remove_prefix(std::min(token.size() + 1, rest.size()));
        }
        return o;
    }();
    return options;
}

bool has_chain_meta(std::span<const std::uint32_t> words) noexcept {
    return words.size() > 1 && (words.front() & 0xffff0000u) == chain_meta_magic;
}

static Guard guard_of(std::span<const std::uint32_t> words) {
    return static_cast<Guard>((words.front() >> chain_meta_guard_shift) & 3);
}

LinkedBlock linked_block(std::span<const std::uint32_t> words) {
    LinkedBlock b;
    const std::size_t count = (words.front() >> chain_meta_exit_shift) & 255;
    const auto tail = words.last(4 * count);
    b.code = words.subspan(1, words.size() - 1 - tail.size());
    if (guard_of(words) == Guard::On) {
        const std::size_t faults = b.code.back();
        for (const auto w : b.code.last(faults + 1).first(faults)) b.faults.push_back({w >> 16 << 2, (w & 0xffff) << 2});
        b.code = b.code.first(b.code.size() - faults - 1);
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto w = tail.subspan(4 * i, 4);
        b.exits.push_back({w[0] | (Va{w[1]} << 32), w[2] & ~3u, w[3], (w[2] & 1) != 0, (w[2] & 2) != 0});
    }
    return b;
}

bool matches_link_options(std::span<const std::uint32_t> words, Guard guard) noexcept {
    if (!has_chain_meta(words)) return true;
    const auto used = guard_of(words);
    return (words.front() & chain_meta_options & ~(3u << chain_meta_guard_shift)) == link_options().meta() &&
        (used == guard || (used == Guard::Avoid && guard == Guard::On));
}

bool supported(const Decoded& d) {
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
    if (branch(d.op) || d.op == Op::Clflush || d.op == Op::Popf) return true;
    if (private_rx) return false;
    return d.op == Op::Push || d.op == Op::Pushf ||
        d.op == Op::Enter ||
        (d.dst.kind == Kind::Mem && d.op != Op::Cmp && d.op != Op::Test);
}

bool continues(const Decoded& d) {
    return (d.op == Op::Jmp || d.op == Op::Jcc) && d.dst.kind == Kind::Imm && canonical_address(d.dst.imm);
}

void lower_into(std::span<const Decoded> block, std::vector<std::uint32_t>& out,
                bool linked, bool ordered, bool guest, Guard guard, bool careful) {
    if (block.empty()) throw std::logic_error("empty translation");
    // lower_loop has the standalone ABI. Keep the chain's pins and packed
    // budget through a self edge, and give the fallthrough a patch site too.
    const bool counted = !linked && !ordered && counted_loop(block);
    if (!linked && !ordered && !counted) {
        if (auto loop = lower_loop(block); !loop.empty()) {
            out = std::move(loop);
            return;
        }
    }
    thread_local Emitter emitter;
    emitter.compile(block, linked, ordered, guest, guard, careful, counted);
    emitter.copy_to(out);
}

std::vector<std::uint32_t> lower(std::span<const Decoded> block, bool linked, bool ordered, bool guest,
                                 Guard guard, bool careful) {
    std::vector<std::uint32_t> out;
    lower_into(block, out, linked, ordered, guest, guard, careful);
    return out;
}

} // namespace transmute::win64::jit
