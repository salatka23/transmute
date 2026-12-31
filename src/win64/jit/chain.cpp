#include "win64/jit/chain.hpp"

#include "win64/host/darwin/jit_arena.hpp"
#include "win64/jit/a64.hpp"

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
// Entry: x0=Frame*, x1=Va addr, x2=unsigned bytes, x28=ChainContext*.
FastLoadFn emit_fast_load(JitArena& arena) {
    a64::Code c;
    using U = a64::Code::U;
    constexpr U ctx = 28;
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
    c.load(12, ctx, offsetof(ChainContext, read_tlb));
    c.load(13, ctx, offsetof(ChainContext, tlb_tag_hi));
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
    c.mov(3, ctx);
    c.load(16, ctx, offsetof(ChainContext, slow_load));
    c.emit(0xd61f0200); // br x16 (tail call)
    return std::bit_cast<FastLoadFn>(arena.publish(c.words));
}

// Shared position-independent A64 fast-path store stub for private non-executable
// writable pages (RWX, Guard, RO, MappedView and split stores go to slow_store).
// Entry: x0=Frame*, x1=Va addr, x2=Va value, x3=unsigned bytes, x28=ChainContext*.
FastStoreFn emit_fast_store(JitArena& arena) {
    a64::Code c;
    using U = a64::Code::U;
    constexpr U ctx = 28;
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
    c.load(12, ctx, offsetof(ChainContext, write_tlb));
    c.load(13, ctx, offsetof(ChainContext, tlb_tag_hi));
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
    c.mov(4, ctx);
    c.load(16, ctx, offsetof(ChainContext, slow_store));
    c.emit(0xd61f0200); // br x16 (tail call)
    return std::bit_cast<FastStoreFn>(arena.publish(c.words));
}

ChainRunner emit_chain_runner(JitArena& arena) {
    a64::Code c;
    using U = a64::Code::U;
    constexpr U cpu = 19, frame = 20, ctx = 28;
    std::vector<std::size_t> exits19;
    std::vector<std::size_t> exits14;

    c.emit(0xa9ba7bfd);          // stp x29, x30, [sp, #-96]!
    c.emit(0x910003fd);          // mov x29, sp
    c.stp(19, 20, 31, 16);
    c.stp(21, 22, 31, 32);
    c.stp(23, 24, 31, 48);
    c.stp(25, 26, 31, 64);
    c.stp(27, 28, 31, 80);

    c.mov(cpu, 0);
    c.mov(frame, 1);
    c.mov(ctx, 2);

    c.load(16, ctx, offsetof(ChainContext, first_entry));
    c.mem(0xb9400000, 15, ctx, offsetof(ChainContext, first_flags), 4);
    const auto to_dispatch = c.mark();
    c.emit(0x14000000); // b dispatch_entry

    const auto after_block = c.mark();
    // Account for the block before any exit. One that retired more than its
    // budget wraps `remaining`, and the engine rejects the difference.
    c.ldp(9, 10, ctx, offsetof(ChainContext, remaining));
    c.rr(0x6b000000, 9, 9, 0); // subs x9, x9, x0
    c.sub_imm(10, 10, 1);
    c.stp(9, 10, ctx, offsetof(ChainContext, remaining));
    exits19.push_back(c.mark());
    c.emit(0x54000003); // b.lo exit_chain

    c.load(11, frame, offsetof(Frame, failed));
    exits19.push_back(c.mark());
    c.emit(0xb500000b); // cbnz x11, exit_chain

    exits19.push_back(c.mark());
    c.emit(0xb4000000); // cbz x0, exit_chain
    exits19.push_back(c.mark());
    c.emit(0xb400000a); // cbz x10, exit_chain

    c.load(11, cpu, offsetof(Cpu, rflags));
    exits14.push_back(c.mark());
    c.emit(0x3740000b); // tbnz w11, #8, exit_chain

    c.load(11, cpu, offsetof(Cpu, rip));
    c.load(12, ctx, offsetof(ChainContext, service_limit));
    c.rr(0x6b000000, a64::Code::zr, 11, 12);
    exits19.push_back(c.mark());
    c.emit(0x54000002); // b.hs exit_chain

    c.rr(0x4a400000 | (11u << 10), 12, 11, 11);
    c.and_mask(12, 12, static_cast<U>(fast_table_bits));
    c.load(13, ctx, offsetof(ChainContext, table));
    c.add(13, 13, 12, 5);
    c.ldp(14, 16, 13, 0);
    c.rr(0x6b000000, a64::Code::zr, 14, 11);
    exits19.push_back(c.mark());
    c.emit(0x54000001); // b.ne exit_chain

    c.ldp(14, 15, 13, 16);
    exits19.push_back(c.mark());
    c.emit(0xb400000e); // cbz x14, exit_chain

    c.extract(12, 15, 32);
    c.rr(0x6b000000, a64::Code::zr, 12, 9);
    exits19.push_back(c.mark());
    c.emit(0x54000008); // b.hi exit_chain

    // A plain load is enough in both memory modes. This thread always sees its
    // own code writes. A guest that learns of another thread's patch does so
    // by a load, and an ordered guest load is already an acquire that keeps
    // this one after it. An acquire here would only order what follows, and
    // the link and the block it selects belong to this thread.
    c.load(12, ctx, offsetof(ChainContext, rev));
    c.load(12, 12, 0);
    c.rr(0x6b000000, a64::Code::zr, 14, 12);
    exits19.push_back(c.mark());
    c.emit(0x54000001); // b.ne exit_chain

    c.lsr(15, 15, 32);

    const auto dispatch_entry = c.mark();
    c.fix26(to_dispatch, dispatch_entry);

    const auto skip_tbz = c.mark();
    c.emit(0x3600000f); // tbz w15, #0, call_block
    c.load(1, ctx, offsetof(ChainState, flag_tag));
    const auto skip_cbz = c.mark();
    c.emit(0xb4000001); // cbz x1, call_block
    c.mov(21, 16);
    c.mov(22, 15);
    c.load(0, cpu, offsetof(Cpu, rflags));
    c.load(2, ctx, offsetof(ChainState, flag_lhs));
    c.ldp(3, 4, ctx, offsetof(ChainState, flag_rhs));
    c.store(a64::Code::zr, ctx, offsetof(ChainState, flag_tag));
    c.load(16, frame, offsetof(Frame, flags));
    c.call(16);
    c.store(0, cpu, offsetof(Cpu, rflags));
    c.mov(16, 21);
    c.mov(15, 22);

    const auto call_block = c.mark();
    c.fix14(skip_tbz, call_block);
    c.fix19(skip_cbz, call_block);
    static_assert(link_needs_rflags == 1 && link_guest_code == 2);
    const auto to_guest = c.mark();
    c.emit(0x3708000f); // tbnz w15, #1, call_guest
    c.call(16);
    const auto loop_back = c.mark();
    c.emit(0x14000000);
    c.fix26(loop_back, after_block);

    // The return address remembers the kind of block, so image code pays
    // just the untaken branch above for this subtotal. Direct entries never
    // change the kind, so all blocks up to this return belong to it. The last
    // one is still in x0.
    c.fix14(to_guest, c.mark());
    c.load(9, ctx, offsetof(ChainContext, remaining));
    c.store(9, ctx, offsetof(ChainContext, guest_start));
    c.call(16);
    c.ldp(9, 10, ctx, offsetof(ChainContext, guest_insns));
    c.load(11, ctx, offsetof(ChainContext, remaining));
    c.add(9, 9, 10);
    c.rr(0x4b000000, 9, 9, 11); // sub x9, x9, x11
    c.add(9, 9, 0);
    c.store(9, ctx, offsetof(ChainContext, guest_insns));
    const auto guest_back = c.mark();
    c.emit(0x14000000);
    c.fix26(guest_back, after_block);

    const auto exit_chain = c.mark();
    for (auto at : exits19) c.fix19(at, exit_chain);
    for (auto at : exits14) c.fix14(at, exit_chain);

    c.load(1, ctx, offsetof(ChainState, flag_tag));
    const auto done_branch = c.mark();
    c.emit(0xb4000001); // cbz x1, done
    c.load(0, cpu, offsetof(Cpu, rflags));
    c.load(2, ctx, offsetof(ChainState, flag_lhs));
    c.ldp(3, 4, ctx, offsetof(ChainState, flag_rhs));
    c.store(a64::Code::zr, ctx, offsetof(ChainState, flag_tag));
    c.load(16, frame, offsetof(Frame, flags));
    c.call(16);
    c.store(0, cpu, offsetof(Cpu, rflags));

    const auto done = c.mark();
    c.fix19(done_branch, done);
    c.ldp(27, 28, 31, 80);
    c.ldp(25, 26, 31, 64);
    c.ldp(23, 24, 31, 48);
    c.ldp(21, 22, 31, 32);
    c.ldp(19, 20, 31, 16);
    c.emit(0xa8c67bfd); // ldp x29, x30, [sp], #96
    c.ret();
    return std::bit_cast<ChainRunner>(arena.publish(c.words));
}

// Out-of-line checked access for an inline flat-memory site. Entry:
// x1 = guest address, x2 = store value, x20 = Frame*. Returns a load in x0.
// Preserves x1..x15 and NZCV, so inline sites keep cached guest registers
// and live flags across the rare checked path. Clobbers x0, x16, x17, x30.
const void* emit_flat_slow(JitArena& arena, unsigned kind) {
    a64::Code c;
    constexpr unsigned frame = 20;
    const bool store = kind >= 8;
    const unsigned bytes = 1u << (kind & 3);
    const bool update = kind >= 4 && kind < 8;
    c.emit(0xa9b77bfd);           // stp x29, x30, [sp, #-144]!
    c.emit(0x910003fd);           // mov x29, sp
    c.stp(1, 2, 31, 16);
    c.stp(3, 4, 31, 32);
    c.stp(5, 6, 31, 48);
    c.stp(7, 8, 31, 64);
    c.stp(9, 10, 31, 80);
    c.stp(11, 12, 31, 96);
    c.stp(13, 14, 31, 112);
    c.emit(0xd53b4209);           // mrs x9, nzcv
    c.stp(15, 9, 31, 128);
    c.mov(0, frame);
    if (store) {
        c.imm(3, bytes);
        c.load(16, frame, offsetof(Frame, store));
    } else {
        c.imm(2, bytes | (update ? load_for_update : 0));
        c.load(16, frame, offsetof(Frame, load));
    }
    c.call(16);
    c.ldp(15, 9, 31, 128);
    c.emit(0xd51b4209);           // msr nzcv, x9
    c.ldp(13, 14, 31, 112);
    c.ldp(11, 12, 31, 96);
    c.ldp(9, 10, 31, 80);
    c.ldp(7, 8, 31, 64);
    c.ldp(5, 6, 31, 48);
    c.ldp(3, 4, 31, 32);
    c.ldp(1, 2, 31, 16);
    c.emit(0xa8c97bfd);           // ldp x29, x30, [sp], #144
    c.ret();
    return arena.publish(c.words);
}

} // namespace

const ArenaStubs& chain_stubs() {
    // All engines can share these immutable, context-relative stubs.
    // Allocate on first native use, inside the one process MAP_JIT region.
    static JitArena arena(64 * 1024);
    static const ArenaStubs stubs = [] {
        ArenaStubs s{emit_chain_runner(arena),emit_fast_load(arena),emit_fast_store(arena)};
        for (unsigned kind = 0; kind < 12; ++kind) s.flat_slow[kind] = emit_flat_slow(arena, kind);
        return s;
    }();
    return stubs;
}

} // namespace transmute::win64::jit
