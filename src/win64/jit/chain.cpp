#include "win64/jit/chain.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"
#include "win64/jit/cache.hpp"

#include <bit>

namespace transmute::win64::jit {

// A hit is valid only for the lifetime of the VM lock. Ordinary helpers
// that release it also restore Frame's checked operand functions. Never
// cache a shared mapping, an executable write, a guard or a split access.
Va slow_load_fill(Frame* f, Va address, unsigned bytes, ChainContext* ctx) noexcept {
    Va result{};
    try {
        const bool update = (bytes & load_for_update) != 0;
        const auto n = bytes & ~load_for_update;
        if (f->batch) {
            if (auto* page = f->batch->read_page(address, &result, n, update)) {
                const auto vpn = address >> 12;
                ctx->read_tlb[vpn & (read_tlb_size - 1)] = {ctx->tlb_tag_hi | vpn, page};
            }
        } else if (update) {
            f->address_space->read_for_update(address, &result, n);
        } else {
            f->address_space->read(address, &result, n);
        }
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
    }
    return result;
}

void slow_store_fill(Frame* f, Va address, Va value, unsigned bytes, ChainContext* ctx) noexcept {
    try {
        if (f->batch) {
            if (auto* page = f->batch->write_page(address, &value, bytes)) {
                const auto vpn = address >> 12;
                ctx->write_tlb[vpn & (write_tlb_size - 1)] = {ctx->tlb_tag_hi | vpn, page};
            }
        } else {
            f->address_space->write(address, &value, bytes);
        }
    } catch (...) {
        *f->error = std::current_exception();
        f->failed = 1;
    }
}

namespace {

// Shared position-independent A64 fast-path load stub.
// Entry: x0=Frame*, x1=Va addr, x2=unsigned bytes, x20=NativeFrame*.
FastLoadFn emit_fast_load(JitArena& arena) {
    a64::Code c;
    using U = a64::Code::U;
    std::vector<std::size_t> slow19, slow14;

    // Reject load_for_update (bit 8) so Write permissions are validated.
    slow14.push_back(c.mark());
    c.emit(0x37400002); // tbnz w2, #8, slow

    // Single-page check: (addr & 4095) + bytes <= 4096
    c.and_mask(9, 1, 12);
    c.add(10, 9, 2);
    c.emit(0xf140055f); // cmp x10, #4096
    slow19.push_back(c.mark());
    c.emit(0x54000008); // b.hi slow

    // Reject noncanonical / >= 2^47 addresses before forming 35-bit VPN tag.
    c.lsr(14, 1, 47);
    slow19.push_back(c.mark());
    c.emit(0xb500000e); // cbnz x14, slow

    // Probe read_tlb[vpn & (read_tlb_size - 1)]
    c.lsr(10, 1, 12);
    c.and_mask(11, 10, static_cast<U>(read_tlb_bits));
    c.load(12, 20, chain_at(offsetof(ChainContext, read_tlb)));
    c.load(13, 20, chain_at(offsetof(ChainContext, tlb_tag_hi)));
    c.rr(0x2a000000, 10, 10, 13); // orr x10, x10, x13
    c.add(12, 12, 11, 4);         // &read_tlb[idx] (sizeof == 16)
    c.ldp(14, 15, 12, 0);         // x14 = tag, x15 = host_page
    c.rr(0x6b000000, a64::Code::zr, 14, 10);
    slow19.push_back(c.mark());
    c.emit(0x54000001); // b.ne slow

    // TLB hit: direct unaligned load from host_page + page_off
    c.add(15, 15, 9);
    c.sub_imm(a64::Code::zr, 2, 8, false, true); // cmp w2, #8
    const auto n8 = c.mark();
    c.emit(0x54000001); // b.ne
    c.emit(0xf94001e0); // ldr x0, [x15]
    c.ret();

    c.fix19(n8, c.mark());
    c.sub_imm(a64::Code::zr, 2, 4, false, true); // cmp w2, #4
    const auto n4 = c.mark();
    c.emit(0x54000001); // b.ne
    c.emit(0xb94001e0); // ldr w0, [x15]
    c.ret();

    c.fix19(n4, c.mark());
    c.sub_imm(a64::Code::zr, 2, 1, false, true); // cmp w2, #1
    const auto n1 = c.mark();
    c.emit(0x54000001); // b.ne
    c.emit(0x394001e0); // ldrb w0, [x15]
    c.ret();

    c.fix19(n1, c.mark());
    c.sub_imm(a64::Code::zr, 2, 2, false, true); // cmp w2, #2
    slow19.push_back(c.mark());
    c.emit(0x54000001); // b.ne slow
    c.emit(0x794001e0); // ldrh w0, [x15]
    c.ret();

    const auto slow = c.mark();
    for (auto at : slow19) c.fix19(at, slow);
    for (auto at : slow14) c.fix14(at, slow);
    c.add_imm(3, 20, chain_at(0));
    c.load(16, 20, chain_at(offsetof(ChainContext, slow_load)));
    c.emit(0xd61f0200); // br x16 (tail call)
    return std::bit_cast<FastLoadFn>(arena.publish(c.words));
}

// Shared position-independent A64 fast-path store stub for private non-executable
// writable pages (RWX, Guard, RO, MappedView and split stores go to slow_store).
// Entry: x0=Frame*, x1=Va addr, x2=Va value, x3=unsigned bytes, x20=NativeFrame*.
FastStoreFn emit_fast_store(JitArena& arena) {
    a64::Code c;
    using U = a64::Code::U;
    std::vector<std::size_t> slow19;

    c.and_mask(9, 1, 12);
    c.add(10, 9, 3);
    c.emit(0xf140055f); // cmp x10, #4096
    slow19.push_back(c.mark());
    c.emit(0x54000008); // b.hi slow

    c.lsr(14, 1, 47);
    slow19.push_back(c.mark());
    c.emit(0xb500000e); // cbnz x14, slow

    c.lsr(10, 1, 12);
    c.and_mask(11, 10, static_cast<U>(write_tlb_bits));
    c.load(12, 20, chain_at(offsetof(ChainContext, write_tlb)));
    c.load(13, 20, chain_at(offsetof(ChainContext, tlb_tag_hi)));
    c.rr(0x2a000000, 10, 10, 13);
    c.add(12, 12, 11, 4);
    c.ldp(14, 15, 12, 0);
    c.rr(0x6b000000, a64::Code::zr, 14, 10);
    slow19.push_back(c.mark());
    c.emit(0x54000001); // b.ne slow

    c.add(15, 15, 9);
    c.sub_imm(a64::Code::zr, 3, 8, false, true); // cmp w3, #8
    const auto n8 = c.mark();
    c.emit(0x54000001);
    c.emit(0xf90001e2); // str x2, [x15]
    c.ret();

    c.fix19(n8, c.mark());
    c.sub_imm(a64::Code::zr, 3, 4, false, true); // cmp w3, #4
    const auto n4 = c.mark();
    c.emit(0x54000001);
    c.emit(0xb90001e2); // str w2, [x15]
    c.ret();

    c.fix19(n4, c.mark());
    c.sub_imm(a64::Code::zr, 3, 1, false, true); // cmp w3, #1
    const auto n1 = c.mark();
    c.emit(0x54000001);
    c.emit(0x390001e2); // strb w2, [x15]
    c.ret();

    c.fix19(n1, c.mark());
    c.sub_imm(a64::Code::zr, 3, 2, false, true); // cmp w3, #2
    slow19.push_back(c.mark());
    c.emit(0x54000001);
    c.emit(0x790001e2); // strh w2, [x15]
    c.ret();

    const auto slow = c.mark();
    for (auto at : slow19) c.fix19(at, slow);
    c.add_imm(4, 20, chain_at(0));
    c.load(16, 20, chain_at(offsetof(ChainContext, slow_store)));
    c.emit(0xd61f0200); // br x16 (tail call)
    return std::bit_cast<FastStoreFn>(arena.publish(c.words));
}

constexpr unsigned cpu = regs::cpu, frame = regs::frame, budget = regs::budget;

void load_pins(a64::Code& c, unsigned count = regs::pinned_count) {
    static_assert(offsetof(Cpu, gpr) == 0);
    for (unsigned g = 0; g < count; g += 2) c.ldp(regs::chain_pin(g), regs::chain_pin(g + 1), cpu, 8 * g);
}
void store_pins(a64::Code& c, unsigned count = regs::pinned_count) {
    for (unsigned g = 0; g < count; g += 2) c.stp(regs::chain_pin(g), regs::chain_pin(g + 1), cpu, 8 * g);
}

void transfer_xmm(a64::Code& c, bool save, unsigned base, int offset) {
    for (unsigned h = 0; h < regs::xmm_pins; h += 2) {
        const auto v = regs::first_xmm + h;
        const int at = offset + 16 * static_cast<int>(h);
        if (save) c.stp_q(v, v + 1, base, at);
        else c.ldp_q(v, v + 1, base, at);
    }
}

// Around a call that blocks do not expect: x1..x15, NZCV and q8..q31.
void save_all(a64::Code& c) {
    c.stp_pre(29, 30, 31, -400);
    c.emit(0x910003fd);           // mov x29, sp
    c.stp(1, 2, 31, 16);
    c.stp(3, 4, 31, 32);
    c.stp(5, 6, 31, 48);
    c.stp(7, 8, 31, 64);
    c.stp(9, 10, 31, 80);
    c.stp(11, 12, 31, 96);
    c.stp(13, 14, 31, 112);
    c.read_nzcv(9);
    c.stp(15, 9, 31, 128);
    for (unsigned v = 16; v < 32; v += 2) c.stp_q(v, v + 1, 31, 144 + 16 * static_cast<int>(v - 16));
    c.offset(31, 31, -128);
    transfer_xmm(c, true, 31, 0);
}
void restore_all(a64::Code& c) {
    transfer_xmm(c, false, 31, 0);
    c.offset(31, 31, 128);
    for (unsigned v = 16; v < 32; v += 2) c.ldp_q(v, v + 1, 31, 144 + 16 * static_cast<int>(v - 16));
    c.ldp(15, 9, 31, 128);
    c.write_nzcv(9);
    c.ldp(13, 14, 31, 112);
    c.ldp(11, 12, 31, 96);
    c.ldp(9, 10, 31, 80);
    c.ldp(7, 8, 31, 64);
    c.ldp(5, 6, 31, 48);
    c.ldp(3, 4, 31, 32);
    c.ldp(1, 2, 31, 16);
    c.ldp_post(29, 30, 31, 400);
}

const void* emit_pure_call(JitArena& arena) {
    a64::Code c;
    c.stp_pre(29, 30, 31, -224);
    c.emit(0x910003fd);           // mov x29, sp
    c.stp(2, 3, 31, 16);
    c.stp(4, 5, 31, 32);
    c.stp(6, 7, 31, 48);
    c.read_nzcv(2);
    c.stp(8, 2, 31, 64);
    c.stp(12, 13, 31, 80);
    transfer_xmm(c, true, 31, 96);
    for (unsigned i = 0; i < 6; ++i) c.mov(2 + i, 9 + i);
    c.call(16);
    c.ldp(15, 14, frame, offsetof(Frame, flat_base));
    transfer_xmm(c, false, 31, 96);
    c.ldp(12, 13, 31, 80);
    c.ldp(8, 2, 31, 64);
    c.write_nzcv(2);
    c.ldp(6, 7, 31, 48);
    c.ldp(4, 5, 31, 32);
    c.ldp(2, 3, 31, 16);
    c.ldp_post(29, 30, 31, 224);
    c.ret();
    return arena.publish(c.words);
}

const void* emit_cpu_call(JitArena& arena) {
    a64::Code c;
    c.stp_pre(29, 30, 31, -16);
    c.emit(0x910003fd);           // mov x29, sp
    store_pins(c);
    c.mov(0, frame);
    c.mov(1, cpu);
    for (unsigned i = 0; i < 3; ++i) c.mov(2 + i, 9 + i);
    c.call(16);
    c.ldp(15, 14, frame, offsetof(Frame, flat_base));
    load_pins(c);
    c.ldp_post(29, 30, 31, 16);
    c.ret();
    return arena.publish(c.words);
}

const void* emit_settle(JitArena& arena) {
    a64::Code c;
    save_all(c);
    c.mov(0, frame);
    c.mov(1, cpu);
    c.load(16, frame, offsetof(Frame, settle));
    c.call(16);
    restore_all(c);
    c.ret();
    return arena.publish(c.words);
}

// Native guest arithmetic needs the default MXCSR: nearest, no FTZ or DAZ and
// every exception masked. It then runs with FPCR.FZ set, so FPSR reports each
// tiny input or result (IDC, UFC) that x64 would treat differently. Without
// the default, IOC stays set and sends every such operation to the exact path.
void sync_fp(a64::Code& c, bool preserve_flags = false) {
    c.mem(0xb9400000, 9, cpu, offsetof(Cpu, mxcsr), 4);
    c.lsr(10, 9, 6, false);
    c.sub_imm(10, 10, 0x7e, false, !preserve_flags);
    if (preserve_flags) {
        c.rr(0x4b000000, 9, a64::Code::zr, 10); // neg x9, x10
        c.rr(0x2a000000, 10, 10, 9);
        c.lsr(10, 10, 63);
    } else c.cset(10, 1);         // NE
    c.emit(0xd51b442a);           // msr fpsr, x10
    c.imm(10, 1u << 24);
    c.emit(0xd51b440a);           // msr fpcr, x10
    if (preserve_flags) c.mem(0xb9400000, 9, cpu, offsetof(Cpu, mxcsr), 4);
    c.extract(9, 9, 1, 5);        // PE
    c.lsl(9, 9, 4);               // IXC
    c.store(9, frame, offsetof(Frame, fp_allowed));
}

const void* emit_fp_sync(JitArena& arena) {
    a64::Code c;
    sync_fp(c, true);
    c.ret();
    return arena.publish(c.words);
}

const void* emit_fp_inexact(JitArena& arena) {
    a64::Code c;
    c.mem(0xb9400000, 9, cpu, offsetof(Cpu, mxcsr), 4);
    c.emit(0x321b0129); // orr w9, w9, #0x20
    c.mem(0xb9000000, 9, cpu, offsetof(Cpu, mxcsr), 4);
    c.imm(9, 0x10);
    c.store(9, frame, offsetof(Frame, fp_allowed));
    c.ret();
    return arena.publish(c.words);
}

const void* emit_guard_miss(JitArena& arena) {
    a64::Code c;
    c.store(17, frame, chain_at(offsetof(ChainContext, guard_fault)));
    c.lsr(16, budget, regs::budget_shift);
    c.load(17, frame, chain_at(offsetof(ChainContext, withheld)));
    c.add(17, 17, 16);
    c.store(17, frame, chain_at(offsetof(ChainContext, withheld)));
    // The subtotal of the running kind must not include them.
    c.load(17, frame, chain_at(offsetof(ChainContext, guest_start)));
    c.rr(0x4b000000 | (regs::budget_shift << 10), 17, 17, 16);
    c.store(17, frame, chain_at(offsetof(ChainContext, guest_start)));
    c.and_mask(budget, budget, regs::budget_shift);
    c.ret();
    return arena.publish(c.words);
}

// Out-of-line checked access for an inline flat-memory site, see ArenaStubs.
// The site may only have failed a test that was too strict for this access,
// so repeat the exact one before calling C++.
const void* emit_flat_slow(JitArena& arena, unsigned kind) {
    a64::Code c;
    const bool ordered = kind >= 12;
    const unsigned access = kind % 12, size = access & 3, bytes = 1u << size;
    const bool store = access >= 8, update = access >= 4 && !store;
    std::vector<std::size_t> slow14;
    c.extract(16, 1, 34, 12);
    c.load(17, frame, offsetof(Frame, flat_table));
    c.emit(0x38706a30);           // ldrb w16, [x17, x16]
    slow14.push_back(c.tbz(16, store || update ? 1 : 0));
    if (update) slow14.push_back(c.tbz(16, 0));
    const unsigned span = ordered ? 4 : 12; // FEAT_LSE2 is atomic within 16 bytes
    c.and_hi_low(17, 1, span);
    c.add_imm(17, 17, bytes - 1);
    c.lsr(17, 17, span);
    const auto crossing = c.cbnz(17);
    c.load(17, frame, offsetof(Frame, flat_base));
    static constexpr std::uint32_t reads[]{0x38616a20, 0x78616a20, 0xb8616a20, 0xf8616a20};
    static constexpr std::uint32_t writes[]{0x38216a20, 0x78216a20, 0xb8216a20, 0xf8216a20};
    if (ordered && store) c.dmb_ish();
    c.emit((store ? writes : reads)[size]); // [x17, x1]
    if (ordered && !store) c.dmb_ishld();
    c.mov(16, a64::Code::zr);
    c.ret();

    for (auto at : slow14) c.fix14(at, c.mark());
    c.fix19(crossing, c.mark());
    save_all(c);
    if (store) {
        c.mov(2, 0);
        c.imm(3, bytes);
        c.load(16, frame, offsetof(Frame, store));
    } else {
        c.imm(2, bytes | (update ? load_for_update : 0));
        c.load(16, frame, offsetof(Frame, load));
    }
    c.mov(0, frame);
    c.call(16);
    restore_all(c);
    c.load(16, frame, offsetof(Frame, failed));
    c.ret();
    return arena.publish(c.words);
}

const void* emit_vector_slow(JitArena& arena) {
    a64::Code c;
    save_all(c);
    c.mov(2, 0);
    c.mov(3, 17);
    c.mov(0, frame);
    c.load(16, frame, offsetof(Frame, vector_io));
    c.call(16);
    restore_all(c);
    c.load(16, frame, offsetof(Frame, failed));
    c.ret();
    return arena.publish(c.words);
}

ChainRunner emit_chain_runner(JitArena& arena) {
    a64::Code c;
    const auto chain = [](std::size_t offset) { return chain_at(offset); };
    constexpr unsigned guest_at = offsetof(ChainContext, guest);
    static_assert(offsetof(ChainContext, guest_start) == guest_at + 8 &&
                  offsetof(ChainContext, leave) == offsetof(ChainContext, hub) + 8 &&
                  offsetof(ChainContext, first_guest) == offsetof(ChainContext, first_entry) + 8);

    // x21..x24 and v8..v15 still contain the caller's values until
    // the first block that needs their bank. Keep the stack extent fixed
    // so entry stubs, service calls and the common epilogue agree on SP.
    constexpr auto high = offsetof(Frame, enter_high), vectors = offsetof(Frame, enter_vectors);
    static_assert(vectors == high + 8);
    const auto enter_high = c.mark();
    c.stp(21, 22, 31, 32);
    c.stp(23, 24, 31, 48);
    for (unsigned g = regs::pinned_count; g < regs::chain_pins; g += 2)
        c.ldp(regs::chain_pin(g), regs::chain_pin(g + 1), cpu, 8 * g);
    c.store(a64::Code::zr, frame, high);
    c.ret();
    const auto enter_vectors = c.mark();
    transfer_xmm(c, true, 31, 112);
    c.emit(0xd53b4409);           // mrs x9, fpcr
    c.emit(0xd53b442a);           // mrs x10, fpsr
    c.stp(9, 10, 31, 96);
    sync_fp(c);
    transfer_xmm(c, false, cpu, offsetof(Cpu, xmm));
    c.store(a64::Code::zr, frame, vectors);
    c.ret();

    const auto start = c.mark();
    c.stp_pre(29, 30, 31, -static_cast<int>(regs::runner_bytes));
    c.emit(0x910003fd);           // mov x29, sp
    c.stp(19, 20, 31, 16);
    c.stp(25, 26, 31, 64);
    c.stp(27, 28, 31, 80);
    c.mov(cpu, 0);
    c.mov(frame, 1);
    const auto hub_address = c.mark();
    c.adr(9, 0);
    const auto leave_address = c.mark();
    c.adr(10, 0);
    c.stp(9, 10, frame, chain(offsetof(ChainContext, hub)));
    const auto load_state = [&] {
        c.adr(9, 0);
        c.fix19(c.mark() - 1, enter_high);
        c.adr(10, 0);
        c.fix19(c.mark() - 1, enter_vectors);
        c.stp(9, 10, frame, high);
        c.ldp(15, 14, frame, offsetof(Frame, flat_base));
        load_pins(c);
    };
    load_state();
    c.load(budget, frame, chain(offsetof(ChainContext, budget)));
    c.load(16, frame, chain(offsetof(ChainContext, first_entry)));
    c.load(10, frame, chain(offsetof(ChainContext, first_guest)));
    c.stp(10, budget, frame, chain(guest_at));
    c.br(16);

    // The host LR is on the stack. Use x30 for the first key so even
    // a table probe keeps all guest registers live.
    const auto hub = c.mark();
    c.fix19(hub_address, hub); // the ADR field counts words like a B.cond
    std::vector<std::size_t> exits;
    c.ldp(11, 9, cpu, offsetof(Cpu, rip));
    const auto trap_flag = c.tbnz(9, 8);
    c.rr(0x4a400000 | (11u << 10), 9, 11, 11); // eor x9, x11, x11, lsr #11
    c.load(10, frame, chain(offsetof(ChainContext, table)));
    c.insert_zero(9, 9, static_cast<unsigned>(fast_table_bits), 4);
    c.add(10, 10, 9);
    c.ldp(30, 16, 10, 0);
    static_assert(offsetof(FastLink, entry) == 8);
    c.and_imm(0, 30, ~link_guest);
    c.rr(0x4b000000, 0, 0, 11);
    const auto second_way = c.cbnz(0);
    const auto hit = c.mark();
    c.extract(0, 30, 1, link_guest_bit);
    c.ldp(1, 17, frame, chain(guest_at));
    c.rr(0x2a000000, 30, 0, 1);
    const auto counted = c.cbnz(30);
    c.br(16);

    // Close the subtotal of the previous block's kind and start the next one.
    c.fix19(counted, c.mark());
    const auto image = c.cbz(1);
    const auto subtotal = [&] {
        c.lsr(17, 17, regs::budget_shift);
        c.lsr(9, budget, regs::budget_shift);
        c.rr(0x4b000000, 17, 17, 9);
        c.load(9, frame, chain(offsetof(ChainContext, guest_insns)));
        c.add(9, 9, 17);
        c.store(9, frame, chain(offsetof(ChainContext, guest_insns)));
    };
    subtotal();
    c.fix19(image, c.mark());
    c.stp(0, budget, frame, chain(guest_at));
    c.br(16);

    const auto settle = [&] {
        static_assert(offsetof(Frame, state) == offsetof(Frame, settle) + 8);
        c.ldp(16, 9, frame, offsetof(Frame, settle));
        const auto settled = c.cbz(9);
        c.mov(0, frame);
        c.mov(1, cpu);
        c.call(16);
        c.fix19(settled, c.mark());
    };
    const auto store_state = [&] {
        store_pins(c);
        c.ldp(16, 17, frame, high);
        const auto no_high = c.cbnz(16);
        for (unsigned g = regs::pinned_count; g < regs::chain_pins; g += 2)
            c.stp(regs::chain_pin(g), regs::chain_pin(g + 1), cpu, 8 * g);
        c.ldp(21, 22, 31, 32);
        c.ldp(23, 24, 31, 48);
        c.fix19(no_high, c.mark());
        const auto no_vectors = c.cbnz(17);
        transfer_xmm(c, true, cpu, offsetof(Cpu, xmm));
        transfer_xmm(c, false, 31, 112);
        c.ldp(9, 10, 31, 96);
        c.emit(0xd51b4409); // msr fpcr, x9
        c.emit(0xd51b442a); // msr fpsr, x10
        c.fix19(no_vectors, c.mark());
    };

    // The second way is one table stride past x10. On a hit promote it
    // for the next in-block probe. Only this thread uses the table.
    c.fix19(second_way, c.mark());
    constexpr unsigned stride = fast_sets * sizeof(FastLink);
    static_assert(stride % 4096 == 0 && stride / 4096 < 4096);
    const auto next_stride = [&](unsigned to, unsigned from) { // add to, from, #stride/4096, lsl #12
        c.emit(0x91400000 | ((stride / 4096) << 10) | (from << 5) | to);
    };
    next_stride(17, 10);
    c.ldp(14, 15, 17, 0);
    c.and_imm(0, 14, ~link_guest);
    c.rr(0x4b000000, 0, 0, 11);
    const auto crowded = c.cbnz(0);
    c.stp(30, 16, 17, 0);
    c.stp(14, 15, 10, 0);
    c.mov(30, 14);
    c.mov(16, 15);
    c.ldp(15, 14, frame, offsetof(Frame, flat_base));
    c.fix26(c.b(), hit);

    // The other ways of set i start at table + 2 * stride + 8 * 16 * i, and
    // x17 is table + stride + 16 * i. Do not look at them if the second way
    // is empty, nor at the last four if the one before is. A hit moves the
    // first two ways back by one, so the entries in use stay in front.
    static_assert(spill_ways == 8);
    c.fix19(crowded, c.mark());
    std::vector<std::size_t> spilled, misses{c.cbz(15)};
    c.rr(0x4b000000, 0, 17, 9);
    c.add(9, 0, 9, 3);
    next_stride(9, 9);
    for (std::size_t way = 0; way < spill_ways; ++way) {
        if (way == spill_ways / 2) misses.push_back(c.cbz(1));
        c.ldp_post(0, 1, 9, sizeof(FastLink));
        c.and_imm(17, 0, ~link_guest);
        c.rr(0x4b000000, 17, 17, 11);
        if (way + 1 < spill_ways) spilled.push_back(c.cbz(17));
        else misses.push_back(c.cbnz(17));
    }
    for (auto at : spilled) c.fix19(at, c.mark());
    c.stp(14, 15, 9, -static_cast<int>(sizeof(FastLink)));
    next_stride(17, 10);
    c.stp(30, 16, 17, 0);
    c.stp(0, 1, 10, 0);
    c.mov(30, 0);
    c.mov(16, 1);
    c.ldp(15, 14, frame, offsetof(Frame, flat_base));
    c.fix26(c.b(), hit);

    // The table never holds a service. Check only misses so ordinary
    // indirect edges pay nothing for the optional callback.
    for (auto at : misses) c.fix19(at, c.mark());
    c.load(9, frame, chain(offsetof(ChainContext, direct_limit)));
    c.rr(0x6b000000, a64::Code::zr, 11, 9);
    exits.push_back(c.b_cond(3)); // LO
    c.load(16, frame, chain(offsetof(ChainContext, service_dispatch)));
    exits.push_back(c.cbz(16));
    c.lsr(9, budget, regs::budget_shift);
    exits.push_back(c.cbz(9));
    store_state();
    c.store(budget, frame, chain(offsetof(ChainContext, budget)));
    settle();
    c.load(0, frame, chain(offsetof(ChainContext, service_ctx)));
    c.mov(1, cpu);
    c.load(2, cpu, offsetof(Cpu, rip));
    c.load(16, frame, chain(offsetof(ChainContext, service_dispatch)));
    c.call(16);
    const auto declined = c.cbz(0);
    load_state();

    // A service has already popped the guest stack. Consume the matching
    // CALL prediction just like RET, without popping RSP a second time.
    // A tail call or overwritten return address can miss, so use the hub
    // then. Never start another service without a guest instruction.
    c.ldp(11, 10, cpu, offsetof(Cpu, rip));
    c.load(9, frame, chain(offsetof(ChainContext, direct_limit)));
    c.rr(0x6b000000, a64::Code::zr, 11, 9);
    exits.push_back(c.b_cond(2)); // HS
    const auto service_trap = c.tbnz(10, 8);
    c.mem(0x39400000, 9, frame, chain(offsetof(ChainContext, return_top)), 1);
    c.add(16, frame, 9);
    c.ldp(10, 30, 16, static_cast<int>(chain(offsetof(ChainContext, returns))));
    c.load(17, frame, chain(guest_at));
    c.rr(0x2a000000 | (link_guest_bit << 10), 11, 11, 17);
    c.rr(0x4b000000, 10, 10, 11);
    c.fix19(c.cbnz(10), hub);
    c.sub_imm(9, 9, sizeof(ReturnEntry), false);
    c.mem(0x39000000, 9, frame, chain(offsetof(ChainContext, return_top)), 1);
    c.ret();

    for (auto at : exits) c.fix19(at, c.mark());
    c.fix14(trap_flag, c.mark());
    c.fix14(service_trap, c.mark());
    c.fix19(leave_address, c.mark());
    store_state();
    c.fix19(declined, c.mark()); // pins are already in Cpu, x2..x8 are dead
    c.ldp(1, 17, frame, chain(guest_at));
    const auto in_image = c.cbz(1);
    subtotal();
    c.fix19(in_image, c.mark());
    c.store(budget, frame, chain(offsetof(ChainContext, budget)));
    settle();
    c.ldp(19, 20, 31, 16);
    c.ldp(25, 26, 31, 64);
    c.ldp(27, 28, 31, 80);
    c.ldp_post(29, 30, 31, regs::runner_bytes);
    c.ret();
    return std::bit_cast<ChainRunner>(static_cast<const std::uint32_t*>(arena.publish(c.words)) + start);
}

} // namespace

const ArenaStubs& chain_stubs() {
    // All engines can share these immutable, context-relative stubs.
    // Allocate on first native use, inside the one process MAP_JIT region.
    static JitArena arena(64 * 1024);
    static const ArenaStubs stubs = [] {
        ArenaStubs s{emit_chain_runner(arena), emit_fast_load(arena), emit_fast_store(arena),
                     emit_pure_call(arena), emit_cpu_call(arena)};
        for (unsigned kind = 0; kind < s.flat_slow.size(); ++kind) s.flat_slow[kind] = emit_flat_slow(arena, kind);
        s.vector_slow = emit_vector_slow(arena);
        s.settle = emit_settle(arena);
        s.fp_sync = emit_fp_sync(arena);
        s.fp_inexact = emit_fp_inexact(arena);
        s.guard_miss = emit_guard_miss(arena);
        return s;
    }();
    return stubs;
}

} // namespace transmute::win64::jit
