// Hand-assembled x64 "translated regions" exercising linking, the lookup
// stub, the RSB, invalidation, fault sites, SMC and unwinding with real code.

#include "fx/runtime/tests/test_support.hpp"
#include "fx/testing/test.hpp"

#include <windows.h>

#include <cstdio>
#include <latch>
#include <memory>
#include <stdexcept>
#include <thread>

using namespace rtt;
namespace rt = transmute::fx::rt;
using x64::Alu;

namespace transmute::fx::rt {
// Empties every full inline cache site (regions.cpp). False, and nothing
// changed, while another thread may be in translated code.
bool reset_full_inline_caches_for_tests();
} // namespace transmute::fx::rt

namespace {

void init() { runtime_initialize(RuntimeOptions{}); }

constexpr std::uint32_t kRet = 0xd65f03c0;
constexpr std::uint32_t movz(unsigned rd, std::uint32_t imm) { return 0xd2800000u | (imm << 5) | rd; }

void add_x0(RegionBuilder& b, std::int32_t value) { b.as().alu(Alu::add, 64, ptr(Gp::r15, x_disp(0)), value); }

std::int32_t rel32_at(const void* host, std::uint32_t offset) {
    std::int32_t value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(host) + offset, 4);
    return value;
}
const void* rel32_target(const void* host, std::uint32_t offset) {
    return static_cast<const std::uint8_t*>(host) + offset + 4 + rel32_at(host, offset);
}

RuntimeStats delta(const RuntimeStats& a, const RuntimeStats& b) {
    RuntimeStats d;
    for (unsigned i = 0; i < 16; ++i) d.exits[i] = b.exits[i] - a.exits[i];
    d.links = b.links - a.links;
    d.unlinks = b.unlinks - a.unlinks;
    d.translations = b.translations - a.translations;
    d.invalidated_regions = b.invalidated_regions - a.invalidated_regions;
    d.smc_write_faults = b.smc_write_faults - a.smc_write_faults;
    d.cache_hits = b.cache_hits - a.cache_hits;
    return d;
}
std::uint64_t total_exits(const RuntimeStats& d) {
    std::uint64_t n = 0;
    for (auto e : d.exits) n += e;
    return n;
}
constexpr unsigned kLink = static_cast<unsigned>(ExitReason::link);
constexpr unsigned kMiss = static_cast<unsigned>(ExitReason::lookup_miss);
constexpr unsigned kReturn = static_cast<unsigned>(ExitReason::return_to_host);

// A at pa: x0 += 1; b pb.   B at pb: x0 += 10; ret (via x30).
struct LinkedPair {
    GuestCode code{{}};
    std::uint64_t pa = code.at(0), pb = code.at(16);
    std::uint32_t field = 0;
    LinkedPair() {
        set_region_factory(pa, [this](std::uint64_t) {
            RegionBuilder b(pa);
            b.entry(pa);
            add_x0(b, 1);
            field = b.direct_exit(pb);
            return b.finish();
        });
        set_region_factory(pb, [this](std::uint64_t) {
            RegionBuilder b(pb);
            b.entry(pb);
            add_x0(b, 10);
            b.return_via_x30();
            return b.finish();
        });
    }
    ~LinkedPair() {
        set_region_factory(pa, nullptr);
        set_region_factory(pb, nullptr);
    }
};

[[noreturn]] void throw_from_host() { throw std::runtime_error("thrown by a host function"); }

} // namespace

FX_TEST(direct_branch_links_on_first_exit) {
    init();
    LinkedPair p;
    const auto s0 = runtime_stats();
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const auto d1 = delta(s0, runtime_stats());
    FX_CHECK_EQ(d1.exits[kLink], 1u);
    FX_CHECK_EQ(d1.links, 1u);
    FX_CHECK_EQ(d1.translations, 2u);
    const void* a = rt::find_entry(p.pa);
    const void* b = rt::find_entry(p.pb);
    FX_REQUIRE(a && b);
    FX_CHECK(rel32_target(a, p.field) == b);
    // Steady state: linked jump, then RET through the lookup stub to the return stub.
    const auto s1 = runtime_stats();
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const auto d2 = delta(s1, runtime_stats());
    FX_CHECK_EQ(total_exits(d2), 1u);
    FX_CHECK_EQ(d2.exits[kReturn], 1u);
}

FX_TEST(shared_direct_tail_links_and_restores_both_fields) {
    init();
    LinkedPair p;
    std::uint32_t first{}, second{}, skip{};
    bool dead = false;
    set_region_factory(p.pa, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        const auto tail = a.new_label(), other = a.new_label(), save = a.new_label();
        a.cmp(64, ptr(Gp::r15, x_disp(0)), 0);
        a.jcc(x64::Cond::ne, other);
        a.align_rel32_after(1);
        skip = static_cast<std::uint32_t>(a.jmp(save));
        a.bind(save);
        a.mov(64, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, nzcv))), 0x40000000);
        a.align_rel32_after(1);
        first = static_cast<std::uint32_t>(a.jmp(tail));
        a.bind(other);
        a.align_rel32_after(1);
        second = static_cast<std::uint32_t>(a.jmp(tail));
        a.bind(tail);
        const auto fixup = a.mov_imm64(Gp::rcx, p.pb);
        a.jmp(ptr(Gp::r15, ctx_disp(offsetof(GuestContext, arena_base))));
        auto t = b.finish();
        t.fixups.push_back({static_cast<std::uint32_t>(fixup), FixupKind::guest_address_imm64, p.pb});
        t.exits.push_back({first, p.pb, skip});
        t.exits.push_back({second, p.pb});
        return t;
    });
    set_region_factory(p.pb, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        if (dead) b.as().mov(64, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, nzcv))), 0);
        add_x0(b, 10);
        b.return_via_x30();
        auto t = b.finish();
        t.entries[0].flags_dead = dead;
        return t;
    });
    const void* a = rt::translate_and_install(p.pa);
    FX_REQUIRE(a);
    const auto* tail = rel32_target(a, first);
    const auto* save = rel32_target(a, skip);
    FX_CHECK(tail == rel32_target(a, second));
    for (const auto arg : {0ull, 1ull}) {
        dead = arg != 0;
        const auto before = runtime_stats();
        const std::uint64_t args[] = {arg};
        FX_CHECK_EQ(call_guest(p.pa, args), 10 + arg);
        const auto d = delta(before, runtime_stats());
        FX_CHECK_EQ(d.links, 2u);
        FX_CHECK_EQ(d.exits[kLink], 0u);
        FX_CHECK_EQ(d.exits[kMiss], 1u);
        const auto* target = rt::find_entry(p.pb);
        FX_REQUIRE(target);
        FX_CHECK(rel32_target(a, second) == target);
        FX_CHECK(rel32_target(a, first) == (dead ? tail : target));
        FX_CHECK(rel32_target(a, skip) == (dead ? target : save));
        invalidate_guest_code(p.pb, 4);
        FX_CHECK(rel32_target(a, first) == tail && rel32_target(a, second) == tail);
        FX_CHECK(rel32_target(a, skip) == save);
    }
}

FX_TEST(live_refill_preserves_registers_and_rejects_aliases) {
    init();
    LinkedPair p;
    // The test translator has no convention. Seed all seven possible
    // convention hosts explicitly, then observe them in the destination.
    constexpr Gp hosts[] = {Gp::rbx, Gp::rsi, Gp::rdi, Gp::rbp, Gp::r13, Gp::r12, Gp::r14};
    set_region_factory(p.pa, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        for (unsigned i = 0; i < 7; ++i) a.mov_imm(hosts[i], 100 + i);
        a.mov(64, Gp::rcx, ptr(Gp::r15, x_disp(0)));
        a.mov(64, Gp::r9, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, fast_lookup))));
        a.mov(32, Gp::rax, Gp::rcx);
        a.shr(32, Gp::rax, kFastLookupBits);
        a.xor_(32, Gp::rax, Gp::rcx);
        a.and_(32, Gp::rax, kFastLookupMask4);
        a.jmp(ptr(Gp::r15, ctx_disp(offsetof(GuestContext, stub_reserved))));
        return b.finish();
    });
    set_region_factory(p.pb, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        for (unsigned i = 0; i < 7; ++i) a.mov(64, ptr(Gp::r15, x_disp(i + 1)), hosts[i]);
        a.mov(32, ptr(Gp::r15, d_exit_reason), static_cast<std::int32_t>(ExitReason::return_to_host));
        a.jmp(ptr(Gp::r15, d_stub_exit));
        return b.finish();
    });
    const auto* probe = rt::translate_and_install(p.pa);
    const auto* target = rt::translate_and_install(p.pb);
    FX_REQUIRE(probe && target);
    auto& ctx = ensure_thread_context();
    const auto run = [&](std::uint64_t pc) {
        auto* const ts = rt::current_thread_state();
        if (ts) ts->guest_inactive_seq.exchange(UINT64_MAX, std::memory_order_seq_cst);
        ctx.x[0] = pc;
        ctx.pc = p.pa;
        ctx.exit_reason = 0;
        rt::g_stubs.enter(&ctx, probe, mxcsr_for_guest(ctx.fpcr, ctx.fpsr));
        if (ts) ts->guest_inactive_seq.store(rt::current_install_seq(), std::memory_order_release);
        return ctx.exit_reason;
    };
    const auto slot = fast_lookup_index(p.pb);
    FX_CHECK_EQ(run(p.pb), kReturn);
    FX_CHECK_EQ(ctx.pc, p.pa);   // no round-trip via GuestContext::pc
    for (unsigned i = 0; i < 7; ++i) FX_CHECK_EQ(ctx.x[i + 1], 100u + i);
    FX_CHECK_EQ(ctx.fast_lookup[2 * slot], p.pb);
    FX_CHECK_EQ(ctx.fast_lookup[2 * slot + 1], reinterpret_cast<std::uint64_t>(target));
    for (const auto pc : {p.pb + 1, p.pb ^ (1ull << 54), p.pb ^ (1ull << kLookupTagShift) ^ 4ull}) {
        FX_CHECK_EQ(rt::lookup_index(pc), rt::lookup_index(p.pb));
        FX_CHECK_EQ(run(pc), kMiss);
        FX_CHECK_EQ(ctx.pc, pc);
        FX_CHECK_EQ(ctx.fast_lookup[2 * slot], p.pb);
    }
    invalidate_guest_code(p.pb, 4);
    FX_CHECK_EQ(ctx.fast_lookup[2 * slot], fast_lookup_empty(slot));
    FX_CHECK_EQ(run(p.pb), kMiss);
    FX_CHECK_EQ(ctx.pc, p.pb);
    FX_CHECK_EQ(ctx.fast_lookup[2 * slot], fast_lookup_empty(slot));
}

FX_TEST(flushed_lookup_keeps_l1_across_shared_collision_and_scrubs_on_remove) {
    init();
    auto& ctx = ensure_thread_context();
    const std::uint64_t pc = 0x0000'0123'4567'8900ULL;
    const auto alias = pc ^ (1ull << kLookupTagShift) ^ 4ull;
    FX_REQUIRE(rt::lookup_index(pc) == rt::lookup_index(alias));
    const auto slot = 2 * fast_lookup_index(pc);
    auto probe = [&] {
        ctx.pc = pc;
        ctx.exit_reason = 0;
        rt::g_stubs.enter(&ctx, rt::g_stubs.indirect, mxcsr_for_guest(ctx.fpcr, ctx.fpsr));
        return ctx.exit_reason;
    };
    rt::lookup_install(pc, rt::g_stubs.return_to_host);
    FX_CHECK_EQ(probe(), kReturn);
    FX_CHECK_EQ(ctx.fast_lookup[slot], pc);
    rt::lookup_install(alias, rt::g_stubs.interpret_pc);
    FX_CHECK(!rt::lookup_probe(pc));
    FX_CHECK_EQ(probe(), kReturn);   // hit the private copy despite shared eviction
    rt::lookup_remove(pc, rt::g_stubs.return_to_host);
    FX_CHECK_EQ(probe(), kMiss);
    FX_CHECK(rt::lookup_probe(alias) == rt::g_stubs.interpret_pc);
    rt::lookup_remove(alias, rt::g_stubs.interpret_pc);
}

FX_TEST(adjacent_inline_caches_link_independently) {
    init();
    LinkedPair p;
    std::uint32_t fields[4]{};
    set_region_factory(p.pa, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        const auto lookup = a.new_label(), miss = a.new_label();
        for (unsigned i = 0; i < 4; ++i) {
            a.align_rel32_after(2);
            fields[i] = static_cast<std::uint32_t>(a.jcc(x64::Cond::e, lookup));
            if (i % 2) {
                a.nop(3);
                a.jmp(miss);
            }
        }
        a.bind(miss);
        a.nop();
        a.bind(lookup);
        b.return_via_x30();
        a.align(16);
        const auto slots = static_cast<std::uint32_t>(a.size());
        for (unsigned i = 0; i < 4; ++i) a.dq(kInlineCacheEmpty);
        auto t = b.finish();
        for (unsigned i = 0; i < 4; ++i) t.exits.push_back({fields[i], 0, 0, slots + i * kInlineCacheStride});
        return t;
    });
    const auto* a = rt::translate_and_install(p.pa);
    const auto* b = rt::translate_and_install(p.pb);
    FX_REQUIRE(a && b);
    const auto fill = [&](unsigned i, std::uint64_t pc, const void* target) {
        rt::link_exit(reinterpret_cast<std::uintptr_t>(a) + fields[i], pc, target);
    };
    const auto* lookup = rel32_target(a, fields[1]);
    fill(0, p.pa, a);
    fill(1, p.pa, a); // same site, duplicate target
    FX_CHECK(rel32_target(a, fields[1]) == lookup);
    FX_CHECK(rel32_target(a, fields[1] + 8) != lookup);
    fill(1, p.pb, b);
    FX_CHECK(rel32_target(a, fields[1]) == b);
    FX_CHECK(rel32_target(a, fields[1] + 8) == lookup);
    fill(2, p.pb, b); // adjacent site, same target
    FX_CHECK(rel32_target(a, fields[2]) == b);
}

// The cold layout of emit_inline_cache: BR x0 with two entries. Target i sets
// x0 = i + 1 and returns.
struct InlineCacheSite {
    static constexpr unsigned kTargets = 4;
    GuestCode code{{}};
    std::uint64_t pc = code.at(0);
    std::uint32_t fields[2]{}, slots{};
    std::uint64_t target(unsigned i) const { return code.at(16 * (i + 1)); }
    InlineCacheSite() {
        set_region_factory(pc, [this](std::uint64_t) {
            RegionBuilder b(pc);
            b.entry(pc);
            auto& a = b.as();
            const auto lookup = a.new_label(), miss = a.new_label(), second = a.new_label(), keys = a.new_label();
            const auto key = [&](unsigned i) { return x64::rip(keys, static_cast<std::int32_t>(kInlineCacheStride * i)); };
            const auto pc_mem = ptr(Gp::r15, ctx_disp(offsetof(GuestContext, pc)));
            const auto link = [&](Label je) {
                a.lea(64, Gp::rax, x64::rip(je, 2));
                a.jmp(ptr(Gp::r15, ctx_disp(offsetof(GuestContext, stub_link))));
            };
            Label je[2];
            a.mov(64, Gp::rcx, ptr(Gp::r15, x_disp(0)));
            for (unsigned i = 0; i < 2; ++i) {
                a.cmp(64, Gp::rcx, key(i));
                a.align_rel32_after(2);
                je[i] = a.bound_label();
                fields[i] = static_cast<std::uint32_t>(a.jcc(x64::Cond::e, lookup));
            }
            a.nop(3);
            a.jmp(miss);
            a.nop();
            a.bind(miss);
            a.cmp(64, key(1), static_cast<std::int32_t>(kInlineCacheEmpty));
            a.jcc(x64::Cond::ne, lookup);
            a.mov(64, pc_mem, Gp::rcx);
            a.cmp(64, key(0), static_cast<std::int32_t>(kInlineCacheEmpty));
            a.jcc(x64::Cond::ne, second);
            link(je[0]);
            a.bind(second);
            link(je[1]);
            a.bind(lookup);
            a.mov(64, pc_mem, Gp::rcx);
            a.jmp(ptr(Gp::r15, ctx_disp(offsetof(GuestContext, stub_indirect))));
            a.align(16);
            a.bind(keys);
            slots = static_cast<std::uint32_t>(a.size());
            for (unsigned i = 0; i < 2; ++i) a.dq(kInlineCacheEmpty);
            auto t = b.finish();
            for (unsigned i = 0; i < 2; ++i) t.exits.push_back({fields[i], 0, 0, slots + i * kInlineCacheStride});
            return t;
        });
        for (unsigned i = 0; i < kTargets; ++i)
            set_region_factory(target(i), [i](std::uint64_t at) {
                RegionBuilder b(at);
                b.entry(at);
                b.as().mov(64, ptr(Gp::r15, x_disp(0)), static_cast<std::int32_t>(i + 1));
                b.return_via_x30();
                return b.finish();
            });
    }
    ~InlineCacheSite() {
        set_region_factory(pc, nullptr);
        for (unsigned i = 0; i < kTargets; ++i) set_region_factory(target(i), nullptr);
    }
    bool call(unsigned i) const {
        const std::uint64_t args[] = {target(i)};
        return call_guest(pc, args) == i + 1;
    }
    std::uint64_t key(const void* host, unsigned i) const {
        std::uint64_t value;
        std::memcpy(&value, static_cast<const std::uint8_t*>(host) + slots + i * kInlineCacheStride, 8);
        return value;
    }
};

// A full site keeps the first targets it saw. After a reset it refills with
// the ones it is called with then.
FX_TEST(full_inline_caches_refill_with_later_targets) {
    init();
    InlineCacheSite s;
    FX_CHECK(s.call(3));   // entries of all targets exist before the site's
    for (unsigned i = 0; i < 3; ++i) FX_REQUIRE(rt::translate_and_install(s.target(i)));
    invalidate_guest_code(s.pc, 4);
    FX_CHECK(s.call(0));
    FX_CHECK(s.call(1));
    const auto* site = rt::find_entry(s.pc);
    FX_REQUIRE(site);
    const auto* lookup = rel32_target(site, s.fields[1] + 8);
    const auto first_keys = [&] { return s.key(site, 0) == s.target(0) && s.key(site, 1) == s.target(1); };
    FX_CHECK(first_keys());
    auto before = runtime_stats();
    for (unsigned i = 0; i < 4; ++i) FX_CHECK(s.call(i));
    FX_CHECK_EQ(delta(before, runtime_stats()).exits[kLink], 0u);   // full: the others take the lookup
    FX_CHECK(first_keys());

    std::size_t linked0 = 0, linked = 0;
    const auto pending0 = rt::exit_refs_for_tests(&linked0);
    FX_REQUIRE(rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
    FX_CHECK(linked + 2 <= linked0);
    for (unsigned i = 0; i < 2; ++i) {
        FX_CHECK_EQ(s.key(site, i), kInlineCacheEmpty);
        FX_CHECK(rel32_target(site, s.fields[i]) == lookup);
    }
    FX_CHECK(rel32_target(site, s.fields[1] + 8) != lookup);

    before = runtime_stats();
    for (unsigned i : {2u, 3u, 2u, 3u, 0u, 1u}) FX_CHECK(s.call(i));
    FX_CHECK_EQ(delta(before, runtime_stats()).exits[kLink], 2u);
    FX_CHECK_EQ(s.key(site, 0), s.target(2));
    FX_CHECK_EQ(s.key(site, 1), s.target(3));
    FX_CHECK(rel32_target(site, s.fields[0]) == rt::find_entry(s.target(2)));
    FX_CHECK(rel32_target(site, s.fields[1]) == rt::find_entry(s.target(3)));
    FX_CHECK(rel32_target(site, s.fields[1] + 8) == lookup);

    // An entry waiting for its invalidated target is emptied too, and that
    // target's next translation must not link it again.
    invalidate_guest_code(s.target(2), 4);
    FX_CHECK(rel32_target(site, s.fields[0]) == lookup);
    FX_REQUIRE(rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(s.key(site, 0), kInlineCacheEmpty);
    FX_REQUIRE(rt::translate_and_install(s.target(2)));
    FX_CHECK(rel32_target(site, s.fields[0]) == lookup);
    for (unsigned i : {1u, 2u, 3u, 0u}) FX_CHECK(s.call(i));
    FX_CHECK_EQ(s.key(site, 0), s.target(1));
    FX_CHECK_EQ(s.key(site, 1), s.target(2));

    // A full site of a dead region is left alone.
    invalidate_guest_code(s.pc, 4);
    FX_CHECK(rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(s.key(site, 0), s.target(1));
    for (unsigned i = 0; i < 4; ++i) FX_CHECK(s.call(i));
}

// While another thread is in translated code it may have compared with a key
// and not jumped yet: nothing is emptied.
FX_TEST(inline_cache_reset_needs_every_other_thread_outside_guest_code) {
    init();
    InlineCacheSite s;
    GuestCode spin_code({});
    const auto spin = spin_code.at(0);
    alignas(8) volatile std::uint32_t state[2]{};   // {release, entered}
    set_region_factory(spin, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        a.mov_imm64(Gp::rdx, reinterpret_cast<std::uintptr_t>(&state[0]));
        a.mov(32, ptr(Gp::rdx, 4), 1);
        const auto loop = a.bound_label();
        a.cmp(32, ptr(Gp::rdx), 0);
        a.jcc(x64::Cond::e, loop);
        b.return_via_x30();
        return b.finish();
    });
    FX_CHECK(s.call(0) && s.call(1));
    const auto* site = rt::find_entry(s.pc);
    FX_REQUIRE(site && s.key(site, 1) == s.target(1));
    std::thread thread([&] { call_guest(spin, {}); });
    for (int i = 0; i < 5000 && !state[1]; ++i) Sleep(1);
    FX_CHECK_EQ(state[1], 1u);
    FX_CHECK(!rt::reset_full_inline_caches_for_tests());
    for (unsigned i = 0; i < 2; ++i) {
        FX_CHECK_EQ(s.key(site, i), s.target(i));
        FX_CHECK(rel32_target(site, s.fields[i]) == rt::find_entry(s.target(i)));
    }
    state[0] = 1;
    thread.join();
    FX_CHECK(rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(s.key(site, 0), kInlineCacheEmpty);
    set_region_factory(spin, nullptr);
}

FX_TEST(inline_cache_reset_parked_callbacks_and_nested_guest) {
    init();
    InlineCacheSite site;
    GuestCode code({});
    constexpr unsigned workers = 8;
    struct Rendezvous {
        std::atomic<unsigned> parked{0};
        std::atomic<bool> enter{false}, returned{false}, finish{false};
        std::atomic<bool> in_callback{false}, resume{false};
        std::uint64_t nested{}, nested_callback{};
        alignas(8) volatile std::uint32_t spin[2]{};   // release, entered
    } state;
    state.nested = code.at(16);
    state.nested_callback = code.at(32);
    register_host_callback(state.nested_callback, [](GuestContext&, void* user) {
        auto& r = *static_cast<Rendezvous*>(user);
        r.in_callback = true;
        while (!r.resume.load()) Sleep(1);
    }, &state);
    set_region_factory(state.nested, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        a.mov_imm64(Gp::rdx, reinterpret_cast<std::uintptr_t>(state.spin));
        a.mov(32, ptr(Gp::rdx, 4), 1);
        const auto loop = a.bound_label();
        a.cmp(32, ptr(Gp::rdx), 0);
        a.jcc(x64::Cond::e, loop);
        b.return_via_x30();
        return b.finish();
    });
    const auto callback = code.at(0);
    register_host_callback(callback, [](GuestContext&, void* user) {
        auto& r = *static_cast<Rendezvous*>(user);
        if (++r.parked == 1) {
            while (!r.enter.load()) Sleep(1);
            call_guest(r.nested_callback, {});
            call_guest(r.nested, {});
            r.returned = true;
        }
        while (!r.finish.load()) Sleep(1);
    }, &state);
    FX_REQUIRE(site.call(0) && site.call(1));
    const auto* host = rt::find_entry(site.pc);
    FX_REQUIRE(host);
    std::thread threads[workers];
    for (auto& t : threads) t = std::thread([&] { call_guest(callback, {}); });
    for (int i = 0; i < 5000 && state.parked.load() != workers; ++i) Sleep(1);
    FX_CHECK_EQ(state.parked.load(), workers);
    FX_CHECK(rt::reset_full_inline_caches_for_tests());
    FX_CHECK(site.call(2) && site.call(3));
    FX_CHECK_EQ(site.key(host, 0), site.target(2));
    state.enter = true;
    for (int i = 0; i < 5000 && !state.in_callback.load(); ++i) Sleep(1);
    FX_CHECK(state.in_callback.load());
    FX_CHECK(!rt::reset_full_inline_caches_for_tests());
    state.resume = true;
    for (int i = 0; i < 5000 && !state.spin[1]; ++i) Sleep(1);
    FX_CHECK_EQ(state.spin[1], 1u);
    FX_CHECK(!rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(site.key(host, 1), site.target(3));
    state.spin[0] = 1;
    for (int i = 0; i < 5000 && !state.returned.load(); ++i) Sleep(1);
    FX_CHECK(state.returned.load());
    FX_CHECK(rt::reset_full_inline_caches_for_tests());
    FX_CHECK_EQ(site.key(host, 1), kInlineCacheEmpty);
    state.finish = true;
    for (auto& t : threads) t.join();
    unregister_host_entry(callback);
    unregister_host_entry(state.nested_callback);
    set_region_factory(state.nested, nullptr);
}

// Threads call through one site with changing targets while it is reset:
// every call must reach its own target.
FX_TEST(inline_cache_resets_race_with_calls) {
    init();
    InlineCacheSite s;
    for (unsigned i = 0; i < 4; ++i) FX_CHECK(s.call(i));
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> wrong{0}, calls{0};
    const auto body = [&] {
        std::uint32_t random = GetCurrentThreadId() * 2654435761u | 1u;
        std::uint64_t bad = 0, n = 0;
        for (; !stop.load(std::memory_order_relaxed); ++n) {
            random = random * 1664525u + 1013904223u;
            if (!s.call(random >> 30)) ++bad;
            if ((random >> 20 & 63u) == 0) SwitchToThread();
        }
        wrong += bad;
        calls += n;
    };
    std::thread threads[3];
    for (auto& t : threads) t = std::thread(body);
    unsigned done = 0, refused = 0;
    for (const auto end = GetTickCount64() + 400; GetTickCount64() < end;) ++(rt::reset_full_inline_caches_for_tests() ? done : refused);
    stop = true;
    for (auto& t : threads) t.join();
    FX_CHECK_EQ(wrong.load(), 0u);
    FX_CHECK(calls.load() > 1000);
    std::printf("  %llu calls, %u resets, %u refused\n", static_cast<unsigned long long>(calls.load()), done, refused);
}

FX_TEST(existing_targets_link_at_install) {
    init();
    LinkedPair p;
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pb, args), 10u);    // translate B first
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 0u);
    FX_CHECK_EQ(d.links, 1u);
}

FX_TEST(rsb_call_and_return_hit) {
    init();
    GuestCode code({});
    const auto pm = code.at(0), cont = code.at(2), pf = code.at(8);
    set_region_factory(pm, [&](std::uint64_t) {
        RegionBuilder b(pm);
        b.entry(pm);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));       // keep the caller's x30 in x19
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        const Label continuation = a.new_label();
        b.call(cont, continuation, pf);
        a.bind(continuation);
        b.entry(cont);
        add_x0(b, 100);
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.ret(9);
        b.cover(pm, pm + 12);
        return b.finish();
    });
    set_region_factory(pf, [&](std::uint64_t) {
        RegionBuilder b(pf);
        b.entry(pf);
        add_x0(b, 1);
        b.ret(9);
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    for (int run = 0; run < 3; ++run) {
        const auto s0 = runtime_stats();
        ctx.x[0] = 0;
        ctx.x[9] = 0;
        call_guest_prepared(ctx, pm);
        FX_CHECK_EQ(ctx.x[0], 101u);
        FX_CHECK_EQ(ctx.x[9], 2u);   // F returned to M through the RSB, M to the host
        if (run > 0) {
            const auto d = delta(s0, runtime_stats());
            FX_CHECK_EQ(total_exits(d), 1u);
            FX_CHECK_EQ(d.exits[kReturn], 1u);
        }
    }

    // Invalidating F unlinks M's call; invalidating M scrubs RSB entries into M.
    const void* m = rt::find_entry(pm);
    FX_REQUIRE(m != nullptr);
    const auto s1 = runtime_stats();
    invalidate_guest_code(pf, 4);
    FX_CHECK(rt::find_entry(pf) == nullptr);
    auto d = delta(s1, runtime_stats());
    FX_CHECK_EQ(d.invalidated_regions, 1u);
    FX_CHECK_EQ(d.unlinks, 1u);
    bool rsb_into_m = false;
    const auto m_begin = reinterpret_cast<std::uint64_t>(m);
    for (const auto& e : ctx.rsb) {
        const auto h = reinterpret_cast<std::uint64_t>(e.host_entry);
        rsb_into_m |= h >= m_begin && h < m_begin + 0x1000;
    }
    FX_CHECK(rsb_into_m);
    invalidate_guest_code(pm, 12);
    bool redispatch = false;
    for (const auto& e : ctx.rsb) {
        const auto h = reinterpret_cast<std::uint64_t>(e.host_entry);
        FX_CHECK(!(h >= m_begin && h < m_begin + 0x100));
        redispatch |= e.host_entry == rt::g_stubs.rsb_redispatch;
    }
    FX_CHECK(redispatch);
    // Everything is retranslated and still correct.
    const auto s2 = runtime_stats();
    ctx.x[0] = 0;
    call_guest_prepared(ctx, pm);
    FX_CHECK_EQ(ctx.x[0], 101u);
    FX_CHECK_EQ(delta(s2, runtime_stats()).translations, 2u);
    set_region_factory(pm, nullptr);
    set_region_factory(pf, nullptr);
}

FX_TEST(invalidation_restores_unlinked_tail) {
    init();
    LinkedPair p;
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const void* a = rt::find_entry(p.pa);
    const void* b = rt::find_entry(p.pb);
    FX_CHECK(rel32_target(a, p.field) == b);
    FX_CHECK_EQ(rt::live_regions_on_page(p.pa), 2u);
    invalidate_guest_code(p.pb, 4);
    FX_CHECK_EQ(rt::live_regions_on_page(p.pa), 1u);
    // The exit jumps back to A's own unlinked tail.
    const auto* target = static_cast<const std::uint8_t*>(rel32_target(a, p.field));
    FX_CHECK(target > static_cast<const std::uint8_t*>(a) && target < static_cast<const std::uint8_t*>(a) + 0x100);
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 1u);
    FX_CHECK_EQ(d.translations, 1u);
}

// A single install crosses the initial entry table's load limit. Check
// the authoritative map directly so lookup-table hits cannot hide lost
// entries, then invalidate and reinstall over the erased slots.
FX_TEST(region_entries_survive_growth_and_reuse) {
    init();
    constexpr unsigned count = 4096;
    GuestCode code({}, count * 4);
    set_region_factory(code.base(), [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        for (unsigned i = 0; i < count; ++i) {
            b.entry(code.at(i));
            add_x0(b, 1);
        }
        b.cover(code.base(), code.at(count));
        b.return_via_x30();
        return b.finish();
    });
    const std::uint64_t args[] = {0};
    const auto probe = [](const void*, void*) {};
    for (unsigned pass = 0; pass < 2; ++pass) {
        FX_CHECK_EQ(call_guest(code.base(), args), count);
        for (unsigned i = 0; i < count; ++i)
            FX_CHECK(rt::with_map_entry(code.at(i), probe, nullptr));
        FX_CHECK_EQ(call_guest(code.at(count - 1), args), 1u);
        invalidate_guest_code(code.at(count / 2), 4);
        for (unsigned i = 0; i < count; ++i)
            FX_CHECK(!rt::with_map_entry(code.at(i), probe, nullptr));
    }
    set_region_factory(code.base(), nullptr);
}

FX_TEST(lookup_stub_hits_and_aliased_slots) {
    init();
    GuestCode code({});
    const auto p = code.at(0);
    // X and Y share a lookup slot; X jumps to Y through the lookup stub.
    const std::uint64_t x = 0x0000'0222'0000'0000ULL;
    std::uint64_t y = x + (std::uint64_t{1} << kLookupTagShift);
    while (rt::lookup_index(y) != rt::lookup_index(x)) y += 4;
    {
        x64::Assembler a;
        a.alu(Alu::add, 64, ptr(Gp::r15, x_disp(0)), 1);
        a.mov_imm64(Gp::rax, y);
        a.mov(64, ptr(Gp::r15, d_pc), Gp::rax);
        a.jmp(ptr(Gp::r15, d_stub_indirect));
        a.finalize();
        void* code_x = allocate_code(a.size());
        std::memcpy(code_x, a.data(), a.size());
        register_host_entry(x, code_x);
    }
    register_host_entry(y, make_add_host_entry(10));
    set_region_factory(p, [&](std::uint64_t) {
        RegionBuilder b(p);
        b.entry(p);
        b.indirect_exit(x);
        return b.finish();
    });
    const std::uint64_t args[] = {0};
    for (int i = 0; i < 3; ++i) FX_CHECK_EQ(call_guest(p, args), 11u);
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p, args), 11u);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.exits[kMiss], 2u);    // the two aliased pcs evict each other
    FX_CHECK_EQ(d.exits[kReturn], 1u);

    // A non-aliased target hits every time.
    const std::uint64_t z = 0x0000'0333'0000'0010ULL;
    register_host_entry(z, make_add_host_entry(5));
    const auto q = code.at(4);
    set_region_factory(q, [&](std::uint64_t) {
        RegionBuilder b(q);
        b.entry(q);
        b.indirect_exit(z);
        return b.finish();
    });
    FX_CHECK_EQ(call_guest(q, args), 5u);
    const auto s1 = runtime_stats();
    FX_CHECK_EQ(call_guest(q, args), 5u);
    const auto d1 = delta(s1, runtime_stats());
    FX_CHECK_EQ(total_exits(d1), 1u);
    set_region_factory(p, nullptr);
    set_region_factory(q, nullptr);
}

FX_TEST(fault_in_translated_code_recovers_pins_and_flags) {
    init();
    GuestCode code({});
    const auto p = code.at(0);
    set_region_factory(p, [&](std::uint64_t) {
        RegionBuilder b(p);
        b.entry(p);
        auto& a = b.as();
        a.mov(64, Gp::rbx, ptr(Gp::r15, x_disp(1)));   // pin x1 -> rbx (null)
        a.mov_imm(Gp::rsi, 0x1234);                      // pin x5 -> rsi (dirty)
        a.cmp(64, Gp::rsi, 0x1234);                      // Z=1, C(no borrow)=1
        const auto begin = a.size();
        a.mov(64, Gp::rax, ptr(Gp::rbx, 0x40));          // faults
        const auto end = a.size();
        a.mov(64, ptr(Gp::r15, x_disp(0)), Gp::rax);
        b.return_via_x30();
        b.fault_site(begin, end, p + 8, FlagsLocation::host_sub);
        b.pin(1, Gp::rbx);
        b.pin(5, Gp::rsi);
        return b.finish();
    });
    GuestContext seen{};
    GuestExceptionRecord record{};
    set_exception_handler([&](GuestContext& ctx, const GuestExceptionRecord& r) {
        seen = ctx;
        record = r;
        ctx.x[0] = 77;
        ctx.pc = kReturnToHostPc;
    });
    GuestContext& ctx = ensure_thread_context();
    ctx.x[1] = 0;
    ctx.x[5] = 0;
    ctx.nzcv = 0;
    call_guest_prepared(ctx, p);
    set_exception_handler(nullptr);
    FX_CHECK_EQ(ctx.x[0], 77u);
    FX_CHECK_EQ(record.code, 0xC0000005u);
    FX_CHECK_EQ(record.address, p + 8);
    FX_CHECK_EQ(record.parameters[0], 0u);
    FX_CHECK_EQ(record.parameters[1], 0x40u);
    FX_CHECK_EQ(seen.pc, p + 8);
    FX_CHECK_EQ(seen.x[5], 0x1234u);
    FX_CHECK_EQ(seen.nzcv, 0x60000000u);
    set_region_factory(p, nullptr);
}

// A fault site's map names guest registers whose current value is in a host
// register (dirty write-back cache entries); entries override pins, and
// kFaultMapContext entries say the context holds the value.
FX_TEST(fault_map_overrides_pins_and_context) {
    init();
    GuestCode code({});
    const auto p = code.at(0);
    set_region_factory(p, [&](std::uint64_t) {
        RegionBuilder b(p);
        b.entry(p);
        auto& a = b.as();
        a.mov(64, Gp::rbx, ptr(Gp::r15, x_disp(1)));   // pin x1 -> rbx (null)
        a.mov_imm(Gp::rsi, 0x9999);                      // pin x5 -> rsi, but x5 lives in the context here
        a.mov_imm(Gp::r9, 0x7777);                       // x7 dirty in r9
        a.movq(x64::Xmm::xmm2, Gp::r9);                  // v3 dirty in xmm2
        const auto begin = a.size();
        a.mov(64, Gp::rax, ptr(Gp::rbx, 0x40));          // faults
        const auto end = a.size();
        a.mov(64, ptr(Gp::r15, x_disp(0)), Gp::rax);
        b.return_via_x30();
        b.fault_site(begin, end, p + 4);
        b.pin(1, Gp::rbx);
        b.pin(5, Gp::rsi);
        b.fault_map({{7, static_cast<std::uint8_t>(x64::id(Gp::r9)), false}, {5, kFaultMapContext, false},
                     {3, 2, true}});
        return b.finish();
    });
    GuestContext seen{};
    set_exception_handler([&](GuestContext& ctx, const GuestExceptionRecord&) {
        seen = ctx;
        ctx.x[0] = 78;
        ctx.pc = kReturnToHostPc;
    });
    GuestContext& ctx = ensure_thread_context();
    ctx.x[1] = 0;
    ctx.x[5] = 0x55;
    ctx.x[7] = 1;
    ctx.v[3][0] = 2;
    ctx.v[3][1] = 3;
    call_guest_prepared(ctx, p);
    set_exception_handler(nullptr);
    FX_CHECK_EQ(ctx.x[0], 78u);
    FX_CHECK_EQ(seen.pc, p + 4);
    FX_CHECK_EQ(seen.x[1], 0u);
    FX_CHECK_EQ(seen.x[5], 0x55u);
    FX_CHECK_EQ(seen.x[7], 0x7777u);
    FX_CHECK_EQ(seen.v[3][0], 0x7777u);
    FX_CHECK_EQ(seen.v[3][1], 0u);
    set_region_factory(p, nullptr);
}

FX_TEST(smc_write_invalidates_translation) {
    init();
    set_mini_translator(true);
    GuestCode code({movz(0, 1), kRet});
    FX_CHECK_EQ(call_guest(code.at(0), {}), 1u);
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(code.at(0), {}), 1u);
    FX_CHECK_EQ(delta(s0, runtime_stats()).translations, 0u);   // translated, not interpreted
    // The page is write-protected now; this store faults, invalidates and retries.
    code.words()[0] = movz(0, 2);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.smc_write_faults, 1u);
    FX_CHECK(d.invalidated_regions >= 1u);
    FX_CHECK_EQ(code.words()[0], movz(0, 2));
    FX_CHECK_EQ(call_guest(code.at(0), {}), 2u);
    // The retranslation protected the page again: a data write on the same
    // page faults once more and invalidates; execution stays correct.
    code.words()[100] = 0;
    FX_CHECK_EQ(delta(s0, runtime_stats()).smc_write_faults, 2u);
    FX_CHECK_EQ(call_guest(code.at(0), {}), 2u);
    set_mini_translator(false);
}

FX_TEST(cpp_exception_unwinds_through_translated_code) {
    init();
    GuestCode code({});
    const auto p = code.at(0);
    set_region_factory(p, [&](std::uint64_t) {
        RegionBuilder b(p);
        b.entry(p);
        b.as().mov_imm64(Gp::rax, reinterpret_cast<std::uint64_t>(&throw_from_host));
        b.as().call(Gp::rax);
        b.return_via_x30();
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    const auto nesting = ctx.nesting;
    const auto host_rsp = ctx.host_rsp;
    bool caught = false;
    try {
        call_guest(p, {});
    } catch (const std::runtime_error&) {
        caught = true;
    }
    FX_CHECK(caught);
    FX_CHECK_EQ(ctx.nesting, nesting);
    FX_CHECK_EQ(ctx.host_rsp, host_rsp);
    LinkedPair pair;   // the runtime keeps working afterwards
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(pair.pa, args), 11u);
    set_region_factory(p, nullptr);
}

FX_TEST(interpret_helper_runs_in_place_and_raises) {
    init();
    clear_exception_log();
    GuestCode code({0x8b010000 /* add x0, x0, x1 */, 0x00000000 /* udf */});
    const auto p = code.at(0), q = code.at(1);
    const auto helper_region = [](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        b.set_pc(pc);
        b.as().lea(64, Gp::rcx, ptr(Gp::r15, -kContextBias));
        b.as().call(ptr(Gp::r15, helper_disp(helper_interpret_one)));
        b.return_via_x30();
        return b.finish();
    };
    set_region_factory(p, helper_region);
    set_region_factory(q, helper_region);
    const std::uint64_t args[] = {30, 12};
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p, args), 42u);
    FX_CHECK_EQ(delta(s0, runtime_stats()).exits[static_cast<unsigned>(ExitReason::interpret)], 0u);
    FX_CHECK_EQ(call_guest(q, args), kUnhandledMarker | 0xC000001Du);
    const auto log = exception_log();
    FX_REQUIRE(log.size() == 1);
    FX_CHECK_EQ(log[0].address, q);
    set_region_factory(p, nullptr);
    set_region_factory(q, nullptr);
}

namespace {
[[noreturn]] void throw_from_thunk() { throw std::runtime_error("thrown below an abi frame"); }

// sub rsp, frame; call throw_from_thunk; add rsp, frame; then `tail`.
void* make_framed_code(std::int32_t frame, bool entered_by_call, AbiCodeFrame& info) {
    x64::Assembler a;
    a.sub(64, Gp::rsp, frame);
    const auto prolog = a.size();
    a.mov_imm64(Gp::rax, reinterpret_cast<std::uint64_t>(&throw_from_thunk));
    a.call(Gp::rax);
    const auto epilog = a.size();
    a.add(64, Gp::rsp, frame);
    if (entered_by_call) {
        a.ret();
    } else {
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, d_pc), Gp::rax);
        a.jmp(ptr(Gp::r15, d_stub_indirect));
    }
    a.finalize();
    auto* code = static_cast<std::uint8_t*>(allocate_code(a.size()));
    std::memcpy(code, a.data(), a.size());
    info.begin = reinterpret_cast<std::uint64_t>(code);
    info.end = info.begin + a.size();
    info.prolog_bytes = static_cast<std::uint32_t>(prolog);
    info.epilog_offset = static_cast<std::uint32_t>(epilog);
    info.frame_bytes = static_cast<std::uint32_t>(frame);
    info.entered_by_call = entered_by_call;
    return code;
}
} // namespace

FX_TEST(unwind_through_abi_thunk_and_trampoline_frames) {
    init();
    // Guest-callable thunk entered by jmp (rsp == host_rsp at entry), with a
    // 0x30-byte frame around a host call that throws.
    AbiCodeFrame thunk_frame;
    void* thunk = make_framed_code(0x30, false, thunk_frame);
    add_abi_frame(thunk_frame);
    const std::uint64_t pc = 0x0000'0444'0000'0000ULL;
    register_host_entry(pc, thunk);
    GuestContext& ctx = ensure_thread_context();
    const auto nesting = ctx.nesting;
    bool caught = false;
    try {
        call_guest(pc, {});
    } catch (const std::runtime_error&) {
        caught = true;
    }
    FX_CHECK(caught);
    FX_CHECK_EQ(ctx.nesting, nesting);
    DWORD64 image = 0;
    const auto* entry = RtlLookupFunctionEntry(thunk_frame.begin + thunk_frame.prolog_bytes, &image, nullptr);
    FX_REQUIRE(entry != nullptr);
    FX_CHECK_EQ(image + entry->BeginAddress, thunk_frame.begin + thunk_frame.prolog_bytes);

    // Callback trampoline: an ordinary Win64 function with a 0x28-byte frame.
    AbiCodeFrame tramp_frame;
    void* tramp = make_framed_code(0x28, true, tramp_frame);
    add_abi_frame(tramp_frame);
    caught = false;
    try {
        reinterpret_cast<void (*)()>(tramp)();
    } catch (const std::runtime_error&) {
        caught = true;
    }
    FX_CHECK(caught);
    // Outside its body a called trampoline is a leaf ([rsp] = return address).
    FX_CHECK(RtlLookupFunctionEntry(tramp_frame.begin, &image, nullptr) == nullptr);
}

FX_TEST(cache_configured_with_jit_translate_options) {
    init();
    FX_CHECK_EQ(g_cache_configures.load(), 1);
    FX_CHECK(g_cache_config.enabled);
    FX_CHECK_EQ(g_cache_config.translate_options.profile, rt::jit_translate_options().profile);
    FX_CHECK_EQ(g_cache_config.translate_options.max_instructions, rt::jit_translate_options().max_instructions);
    GuestCode code({0x8b010000, 0xd65f03c0});
    const int stores = g_cache_stores.load();
    const std::uint64_t args[] = {1, 2};
    FX_CHECK_EQ(call_guest(code.at(0), args), 3u);
    FX_CHECK(g_cache_stores.load() > stores);   // enabled: JIT regions are offered to the cache
}

// ---- eager linking and preloading -------------------------------------------------------------

namespace {

// A at pa: x0 += 1; ret -- with a never-taken direct exit to pb after the
// return. B at pb: x0 += 10; ret.
struct DormantExit {
    GuestCode code{{}};
    std::uint64_t pa = code.at(0), pb = code.at(32);
    std::uint32_t field = 0;
    static TranslatedRegion region_a(std::uint64_t pa, std::uint64_t pb, std::uint32_t& field) {
        RegionBuilder b(pa);
        b.entry(pa);
        add_x0(b, 1);
        b.return_via_x30();
        field = b.direct_exit(pb);
        return b.finish();
    }
    static TranslatedRegion region_b(std::uint64_t pb) {
        RegionBuilder b(pb);
        b.entry(pb);
        add_x0(b, 10);
        b.return_via_x30();
        return b.finish();
    }
};

bool wait_for(const std::function<bool()>& done) {
    for (int i = 0; i < 5000; ++i) {
        if (done()) return true;
        Sleep(1);
    }
    return done();
}

} // namespace

FX_TEST(pending_exit_links_when_its_target_is_installed) {
    init();
    DormantExit p;
    set_region_factory(p.pa, [&](std::uint64_t) { return DormantExit::region_a(p.pa, p.pb, p.field); });
    set_region_factory(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 1u);   // A installed; its exit to B never ran
    const void* a = rt::find_entry(p.pa);
    FX_REQUIRE(a);
    FX_CHECK(rel32_target(a, p.field) != rt::find_entry(p.pb));
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p.pb, args), 10u);  // installing B links A's pending exit
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.links, 1u);
    FX_CHECK_EQ(d.exits[kLink], 0u);
    const void* b = rt::find_entry(p.pb);
    FX_REQUIRE(b);
    FX_CHECK(rel32_target(a, p.field) == b);
    // B invalidated: the exit returns to A's tail, then relinks to the new B.
    invalidate_guest_code(p.pb, 4);
    const auto* tail = static_cast<const std::uint8_t*>(rel32_target(a, p.field));
    FX_CHECK(tail > static_cast<const std::uint8_t*>(a) && tail < static_cast<const std::uint8_t*>(a) + 0x100);
    FX_CHECK_EQ(call_guest(p.pb, args), 10u);
    const void* b2 = rt::find_entry(p.pb);
    FX_REQUIRE(b2 && b2 != b);
    FX_CHECK(rel32_target(a, p.field) == b2);
    set_region_factory(p.pa, nullptr);
    set_region_factory(p.pb, nullptr);
}

FX_TEST(dead_region_exits_are_never_linked) {
    init();
    DormantExit p;
    set_region_factory(p.pa, [&](std::uint64_t) { return DormantExit::region_a(p.pa, p.pb, p.field); });
    set_region_factory(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 1u);
    const void* a = rt::find_entry(p.pa);
    FX_REQUIRE(a);
    const std::int32_t unlinked = rel32_at(a, p.field);
    invalidate_guest_code(p.pa, 4);            // A dies with its exit still pending
    const auto s0 = runtime_stats();
    FX_CHECK_EQ(call_guest(p.pb, args), 10u);
    FX_CHECK_EQ(delta(s0, runtime_stats()).links, 0u);
    FX_CHECK_EQ(rel32_at(a, p.field), unlinked);
    set_region_factory(p.pa, nullptr);
    set_region_factory(p.pb, nullptr);
}

// How many preloader threads: TRANSMUTE_FX_PRELOAD decides either way, so it can turn
// preloading on for a host that leaves it off by default (Alchemy).
FX_TEST(preload_thread_count) {
    RuntimeOptions on, off, uncached;
    off.preload_cached_regions = false;
    uncached.enable_translation_cache = false;
    FX_CHECK_EQ(rt::preload_threads(on, nullptr, 16), 3u);
    FX_CHECK_EQ(rt::preload_threads(on, nullptr, 8), 2u);
    FX_CHECK_EQ(rt::preload_threads(on, nullptr, 2), 1u);
    FX_CHECK_EQ(rt::preload_threads(on, nullptr, 0), 1u);
    FX_CHECK_EQ(rt::preload_threads(off, nullptr, 16), 0u);
    FX_CHECK_EQ(rt::preload_threads(off, "2", 16), 2u);
    FX_CHECK_EQ(rt::preload_threads(off, "20", 16), 8u);
    FX_CHECK_EQ(rt::preload_threads(on, "0", 16), 0u);
    FX_CHECK_EQ(rt::preload_threads(on, "", 16), 3u);
    FX_CHECK_EQ(rt::preload_threads(uncached, "2", 16), 0u);
}

FX_TEST(preloader_installs_and_links_cached_regions_ahead_of_use) {
    init();
    DormantExit p;
    // A takes its exit to B here: x0 += 1; b pb.
    set_cached_region(p.pa, [&](std::uint64_t) {
        RegionBuilder b(p.pa);
        b.entry(p.pa);
        add_x0(b, 1);
        p.field = b.direct_exit(p.pb);
        return b.finish();
    });
    set_cached_region(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    set_cached_starts(p.code.base(), {p.pa, p.pb});
    const auto s0 = runtime_stats();
    const int translations = g_translate_calls.load();
    FX_REQUIRE(notify_module_ready(p.code.base(), 1));
    FX_REQUIRE(wait_for([&] { return rt::find_entry(p.pa) && rt::find_entry(p.pb); }));
    FX_REQUIRE(wait_for([&] { return runtime_stats().preloaded - s0.preloaded == 2; }));
    const void* a = rt::find_entry(p.pa);
    const void* b = rt::find_entry(p.pb);
    FX_CHECK(rel32_target(a, p.field) == b);   // linked although A never ran
    const auto s1 = runtime_stats();
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 11u);
    const auto d = delta(s1, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 0u);
    FX_CHECK_EQ(d.exits[kMiss], 0u);
    FX_CHECK_EQ(g_translate_calls.load(), translations);
    // A module that is no longer (or never was) cached is skipped.
    FX_REQUIRE(notify_module_ready(p.code.base() + 0x100000, 2));
    set_cached_starts(p.code.base(), {});
    set_cached_region(p.pa, nullptr);
    set_cached_region(p.pb, nullptr);
}

FX_TEST(preload_batches_recheck_writable_pages_and_link_across_chunks) {
    init();
    GuestCode code({});
    constexpr unsigned count = 326;   // long enough for a second worker, plus a partial chunk
    std::vector<std::uint64_t> starts;
    for (unsigned i = 0; i < count; ++i) {
        const auto pc = code.at(i);
        starts.push_back(pc);
        set_cached_region(pc, [i](std::uint64_t p) {
            RegionBuilder b(p);
            b.entry(p);
            // Model a stale hash before the first publication protects
            // this shared page. No such record may survive the batch.
            add_x0(b, guest_page_protection(p) ? 1 : 1000);
            if (i + 1 == count) b.return_via_x30();
            else b.direct_exit(p + 4);
            return b.finish();
        });
    }
    set_cached_starts(code.base(), starts);
    const auto before = runtime_stats();
    FX_REQUIRE(notify_module_ready(code.base(), 3));
    FX_REQUIRE(wait_for([&] { return runtime_stats().preloaded - before.preloaded == count; }));
    for (auto pc : starts) FX_CHECK(rt::lookup_probe(pc) != nullptr);
    const auto ready = runtime_stats();
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(code.base(), args), count);
    const auto d = delta(ready, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 0u);
    FX_CHECK_EQ(d.exits[kMiss], 0u);
    FX_CHECK_EQ(d.translations, 0u);
    set_cached_starts(code.base(), {});
    for (auto pc : starts) set_cached_region(pc, nullptr);
}

FX_TEST(guest_preloads_next_cached_target_while_worker_is_behind) {
    init();
    DormantExit p;
    const auto first = p.code.at(64);
    auto blocked = std::make_shared<std::atomic<bool>>(false);
    auto resume = std::make_shared<std::atomic<bool>>(false);
    set_cached_region(first, [blocked, resume](std::uint64_t pc) {
        blocked->store(true);
        wait_for([&] { return resume->load(); });
        return DormantExit::region_b(pc);
    });
    set_cached_region(p.pa, [target = p.pb](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        b.direct_exit(target);
        return b.finish();
    });
    set_cached_region(p.pb, [](std::uint64_t pc) { return DormantExit::region_b(pc); });
    set_cached_starts(p.code.base(), {first, p.pa, p.pb});
    const auto before = runtime_stats();
    FX_REQUIRE(notify_module_ready(p.code.base(), 4));
    FX_REQUIRE(wait_for([&] { return blocked->load(); }));
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pa, args), 10u);
    const auto d = delta(before, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 0u);
    FX_CHECK_EQ(d.exits[kMiss], 0u);
    FX_CHECK_EQ(d.translations, 0u);
    FX_CHECK(!rt::lookup_probe(first));
    resume->store(true);
    FX_REQUIRE(wait_for([&] { return rt::lookup_probe(first) != nullptr; }));
    // The worker must not count either of the already published records.
    FX_REQUIRE(wait_for([&] { return runtime_stats().preloaded - before.preloaded == 2; }));
    set_cached_starts(p.code.base(), {});
    for (auto pc : {first, p.pa, p.pb}) set_cached_region(pc, nullptr);
}

FX_TEST(exit_references_follow_region_lifetimes) {
    init();
    std::size_t linked0 = 0;
    const std::size_t pending0 = rt::exit_refs_for_tests(&linked0);
    {
        DormantExit p;
        set_region_factory(p.pa, [&](std::uint64_t) { return DormantExit::region_a(p.pa, p.pb, p.field); });
        set_region_factory(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
        const std::uint64_t args[] = {0};
        FX_CHECK_EQ(call_guest(p.pa, args), 1u);   // A's exit to B waits (pending)
        std::size_t linked = 0;
        FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0 + 1);
        FX_CHECK_EQ(call_guest(p.pb, args), 10u);  // linked eagerly
        FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
        FX_CHECK_EQ(linked, linked0 + 1);
        invalidate_guest_code(p.pb, 4);            // back to pending
        FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0 + 1);
        FX_CHECK_EQ(linked, linked0);
        invalidate_guest_code(p.pa, 4);            // a dead region keeps no reference
        FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
        FX_CHECK_EQ(linked, linked0);
        set_region_factory(p.pa, nullptr);
        set_region_factory(p.pb, nullptr);
    }
}

// Thousands of exits wait for one target (V8 code calling a common builtin
// trampoline). Each removal is O(1) through the exit's own list node, in any
// order: from the middle of the pending list, while linked, and in reverse.
// (Removal walked the target's list; an SMC kill of V8 code was quadratic.)
FX_TEST(many_exits_to_one_target_are_removed_in_any_order) {
    init();
    constexpr unsigned kRegions = 4096;
    GuestCode code({}, 0x20000);
    const auto target = code.at(kRegions * 4 + 64);
    const auto pc = [&](unsigned i) { return code.at(i * 4); };
    for (unsigned i = 0; i < kRegions; ++i) {
        set_region_factory(pc(i), [&, i](std::uint64_t) {
            RegionBuilder b(pc(i));
            b.entry(pc(i));
            add_x0(b, 1);
            b.return_via_x30();
            b.direct_exit(target);
            return b.finish();
        });
    }
    set_region_factory(target, [&](std::uint64_t) {
        RegionBuilder b(target);
        b.entry(target);
        add_x0(b, 10);
        b.return_via_x30();
        return b.finish();
    });
    std::size_t linked0 = 0;
    const std::size_t pending0 = rt::exit_refs_for_tests(&linked0);
    const std::uint64_t args[] = {0};
    for (unsigned i = 0; i < kRegions; ++i) FX_REQUIRE(call_guest(pc(i), args) == 1u);
    std::size_t linked = 0;
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0 + kRegions);
    const double t0 = now_ns();
    for (unsigned i = 1; i < kRegions; i += 2) invalidate_guest_code(pc(i), 4);   // every other one
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0 + kRegions / 2);
    FX_CHECK_EQ(call_guest(target, args), 10u);   // links the survivors
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
    FX_CHECK_EQ(linked, linked0 + kRegions / 2);
    for (unsigned i = 0; i < kRegions; i += 4) invalidate_guest_code(pc(i), 4);    // linked ones
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
    FX_CHECK_EQ(linked, linked0 + kRegions / 4);
    invalidate_guest_code(target, 4);   // the rest wait again
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0 + kRegions / 4);
    FX_CHECK_EQ(linked, linked0);
    for (unsigned i = kRegions; i-- > 0;)
        if (i % 4 == 2) invalidate_guest_code(pc(i), 4);
    FX_CHECK_EQ(rt::exit_refs_for_tests(&linked), pending0);
    FX_CHECK_EQ(linked, linked0);
    std::printf("  %u exits to one target removed in %.1f ms\n", kRegions, (now_ns() - t0) / 1e6);
    for (unsigned i = 0; i < kRegions; ++i) set_region_factory(pc(i), nullptr);
    set_region_factory(target, nullptr);
}

// An exact copy of code (V8's builtins remapped from image text into its code
// range) gets its translations from the source's cache, relocated, while its
// guest bytes equal the source's; its own translations are stored for the
// source. A copy whose bytes changed is translated itself and not stored.
FX_TEST(code_copy_uses_the_sources_cache_while_its_bytes_match) {
    init();
    set_mini_translator(true);
    GuestCode source({movz(0, 1), kRet, movz(0, 2), kRet});
    GuestCode copy({movz(0, 1), kRet, movz(0, 2), kRet});
    register_guest_code_copy(copy.base(), source.base(), 0x4000);
    // The "cached" region at the source adds 42: running it proves where it came from.
    set_cached_region(source.at(0), [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        add_x0(b, 42);
        b.return_via_x30();
        return b.finish();
    });
    const std::uint64_t args[] = {0};
    const auto s0 = runtime_stats();
    const int translations0 = g_translate_calls.load();
    FX_CHECK_EQ(call_guest(copy.at(0), args), 42u);
    const auto s1 = runtime_stats();
    FX_CHECK_EQ(s1.copy_cache_hits - s0.copy_cache_hits, 1u);
    FX_CHECK_EQ(g_translate_calls.load(), translations0);
    // No cached region at the source: translated in the copy, stored for the source.
    const int copy_stores0 = g_cache_copy_stores.load();
    FX_CHECK_EQ(call_guest(copy.at(2), args), 2u);
    FX_CHECK_EQ(g_translate_calls.load(), translations0 + 1);
    FX_CHECK_EQ(runtime_stats().copy_translations - s1.copy_translations, 1u);
    FX_CHECK_EQ(g_cache_copy_stores.load(), copy_stores0 + 1);
    // The copy changes: its bytes no longer match, so the source's region is
    // not used and the copy's own translation is not stored.
    copy.words()[0] = movz(0, 7);
    invalidate_guest_code(copy.at(0), 16);   // also ends the pairing
    register_guest_code_copy(copy.base(), source.base(), 0x4000);
    const auto s2 = runtime_stats();
    FX_CHECK_EQ(call_guest(copy.at(0), args), 7u);
    FX_CHECK_EQ(runtime_stats().copy_cache_hits, s2.copy_cache_hits);
    FX_CHECK_EQ(g_translate_calls.load(), translations0 + 2);
    FX_CHECK_EQ(g_cache_copy_stores.load(), copy_stores0 + 1);
    invalidate_guest_code(copy.base(), 0x4000);
    set_cached_region(source.at(0), nullptr);
    set_mini_translator(false);
}

FX_TEST(cached_region_on_a_newly_protected_page_is_looked_up_again) {
    init();
    // The cache hashed the guest bytes before the install write-protected
    // their (writable) page; a write in between would go unseen, so the
    // install is refused once and the lookup repeated under protection.
    DormantExit p;
    set_cached_region(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    const auto s0 = runtime_stats();
    const int lookups = g_cache_lookups.load();
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(p.pb, args), 10u);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(g_cache_lookups.load() - lookups, 2);
    FX_CHECK_EQ(d.cache_hits, 2u);
    FX_CHECK_EQ(d.translations, 0u);
    set_cached_region(p.pb, nullptr);
}

FX_TEST(adjacent_pdata_keeps_unwind_interval_inside_image) {
    init();
    GuestCode code({});
    GuestModule module{};
    module.base = code.base();
    module.size = 0x4000;
    module.pdata_rva = 0x1000;
    module.pdata_size = 8;
    auto* record = code.words() + module.pdata_rva / 4;
    record[0] = 0x3ff0;
    record[1] = (4u << 2) | 1;   // packed, ends exactly at the image boundary
    std::uint64_t begin, end;
    const auto target = module.base + record[0];
    FX_CHECK(!rt::pdata_function_bounds(module, target - 4, begin, end));
    FX_REQUIRE(rt::pdata_function_bounds(module, target, begin, end));
    FX_CHECK_EQ(begin, target);
    FX_CHECK_EQ(end, module.base + module.size);
    record[1] = (5u << 2) | 1;
    FX_CHECK(!rt::pdata_function_bounds(module, target, begin, end));
}

FX_TEST(region_install_indexes_each_page_once_and_keeps_exact_ranges) {
    init();
    GuestCode code({});
    const auto root = code.at(0), cont = code.at(1), slow = code.at(32);
    const auto prefix = code.at(16), other = code.at(1024);
    RegionBuilder b(root);
    b.entry(root);
    add_x0(b, 1);
    b.entry(cont);
    add_x0(b, 2);
    b.return_via_x30();
    b.cover(root, root + 8);
    b.cover(other - 4, other + 4);   // straddles the page boundary
    b.cover(other + 16, other + 20);
    b.cover(prefix, prefix + 12);   // back to the first page
    const auto parent = b.finish();
    const auto factory = [parent](std::uint64_t) { return parent; };
    for (bool cached : {false, true}) {
        const auto before = runtime_stats();
        if (cached) set_cached_region(root, factory);
        else set_region_factory(root, factory);
        const auto* host = rt::translate_and_install(root);
        set_cached_region(root, nullptr);
        set_region_factory(root, nullptr);
        FX_REQUIRE(host && rt::find_entry(cont));
        FX_CHECK_EQ(rt::live_regions_on_page(root), 1u);
        FX_CHECK_EQ(rt::live_regions_on_page(other), 1u);
        FX_CHECK(guest_page_protection(root) && guest_page_protection(other));
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        FX_REQUIRE(rt::region_guest_ranges(reinterpret_cast<std::uint64_t>(host), ranges));
        FX_CHECK(ranges == parent.guest_ranges);
        const std::uint64_t args[] = {0};
        FX_CHECK_EQ(call_guest(cont, args), 2u);
        FX_CHECK_EQ(runtime_stats().translations - before.translations, cached ? 0u : 1u);
        if (cached) FX_CHECK(runtime_stats().cache_hits > before.cache_hits);

        set_region_factory(slow, [](std::uint64_t pc) {
            RegionBuilder arm(pc);
            arm.entry(pc);
            arm.return_via_x30();
            return arm.finish();
        });
        const auto* arm = rt::translate_and_install(slow);
        set_region_factory(slow, nullptr);
        FX_REQUIRE(arm);
        FX_CHECK_EQ(rt::live_regions_on_page(root), 2u);
        invalidate_guest_code(slow, 4);   // uncopied arm: parent survives
        FX_CHECK(!rt::find_entry(slow));
        FX_CHECK(rt::find_entry(root) == host && rt::find_entry(cont));
        FX_CHECK_EQ(rt::live_regions_on_page(root), 1u);
        FX_CHECK(guest_page_protection(root) != 0);
        invalidate_guest_code(other + 4, 12);   // gap on the second page
        FX_CHECK(rt::find_entry(root) == host);
        invalidate_guest_code(cached ? other + 16 : prefix + 4, 4);
        FX_CHECK(!rt::find_entry(root) && !rt::find_entry(cont));
        FX_CHECK_EQ(rt::live_regions_on_page(root), 0u);
        FX_CHECK_EQ(rt::live_regions_on_page(other), 0u);
        invalidate_guest_code(root, 8192);
        FX_CHECK(!guest_page_protection(root) && !guest_page_protection(other));
    }
}

// ---- FPSR / MXCSR at region entry ---------------------------------------------------------------

FX_TEST(fpsr_flags_move_into_mxcsr_at_region_entry) {
    init();
    GuestCode code({});
    const auto pc = code.at(0);
    const std::int32_t d_fpsr = ctx_disp(offsetof(GuestContext, fpsr));
    // x1 = ctx.fpsr and x2 = MXCSR as seen inside the region; with x3 != 0 the
    // region then clears the MXCSR status flags (as host code such as _clearfp would).
    set_region_factory(pc, [&](std::uint64_t) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        a.mov(32, Gp::rax, ptr(Gp::r15, d_fpsr));
        a.mov(64, ptr(Gp::r15, x_disp(1)), Gp::rax);
        a.stmxcsr(ptr(Gp::r15, x_disp(2)));
        a.mov(32, ptr(Gp::r15, x_disp(2) + 4), 0);
        const Label keep = a.new_label();
        a.cmp(64, ptr(Gp::r15, x_disp(3)), 0);
        a.jcc(x64::Cond::e, keep);
        a.mov(32, Gp::rax, ptr(Gp::r15, x_disp(2)));
        a.and_(32, Gp::rax, ~0x3f);
        a.mov(32, ptr(Gp::r15, x_disp(4)), Gp::rax);
        a.ldmxcsr(ptr(Gp::r15, x_disp(4)));
        a.bind(keep);
        b.return_via_x30();
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    const std::uint32_t idc = 0x80, ioc = 0x1, ixc = 0x10;
    ctx.fpsr = idc | ioc | ixc;
    ctx.x[3] = 0;
    call_guest_prepared(ctx, pc);
    FX_CHECK_EQ(ctx.x[1] & 0x9f, std::uint64_t{idc});      // mirrored flags left ctx.fpsr; IDC stays
    FX_CHECK((ctx.x[2] & 0x21) == 0x21);                     // ...and are in MXCSR (IE, PE)
    FX_CHECK_EQ(ctx.fpsr & 0x9f, idc | ioc | ixc);          // architectural FPSR unchanged after the exit
    // Host code clearing MXCSR flags during the run clears them for good.
    ctx.x[3] = 1;
    call_guest_prepared(ctx, pc);
    FX_CHECK_EQ(ctx.fpsr & 0x9f, idc);
    ctx.fpsr = 0;
    set_region_factory(pc, nullptr);
}

// ---- native host callbacks --------------------------------------------------------------------------

namespace {
struct CallbackLog {
    int calls = 0;
    std::uint64_t pc_seen = 0;
    std::uint64_t redirect = 0;   // nonzero: set ctx.pc to this
};
void host_callback(GuestContext& ctx, void* user) {
    auto& log = *static_cast<CallbackLog*>(user);
    ++log.calls;
    log.pc_seen = ctx.pc;
    ctx.x[0] = ctx.x[0] * 3 + 1;
    if (log.redirect) ctx.pc = log.redirect;
}
} // namespace

FX_TEST(host_callback_runs_from_translated_code_without_a_dispatcher_exit) {
    init();
    GuestCode code({});
    const auto pm = code.at(0), cont = code.at(2), callee = code.at(16);
    CallbackLog log;
    register_host_callback(callee, &host_callback, &log);
    // M: bl callee; x0 += 100; ret.
    set_region_factory(pm, [&](std::uint64_t) {
        RegionBuilder b(pm);
        b.entry(pm);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        const Label continuation = a.new_label();
        b.call(cont, continuation, callee);
        a.bind(continuation);
        b.entry(cont);
        add_x0(b, 100);
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.ret(9);
        b.cover(pm, pm + 12);
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    for (int run = 0; run < 3; ++run) {
        const auto s0 = runtime_stats();
        ctx.x[0] = 5;
        call_guest_prepared(ctx, pm);
        FX_CHECK_EQ(ctx.x[0], 116u);           // 5 * 3 + 1 + 100
        FX_CHECK_EQ(log.pc_seen, cont);        // ctx.pc = return address on entry
        if (run > 0) {
            const auto d = delta(s0, runtime_stats());
            FX_CHECK_EQ(total_exits(d), 1u);   // only the return to the host
            FX_CHECK_EQ(d.exits[kReturn], 1u);
        }
    }
    FX_CHECK_EQ(log.calls, 3);
    // Called directly from the host (call_guest): returns to x30 = kReturnToHostPc.
    const std::uint64_t args[] = {2};
    FX_CHECK_EQ(call_guest(callee, args), 7u);
    // A callback that changes ctx.pc continues there instead of at x30.
    const auto target = code.at(32);
    set_region_factory(target, [&](std::uint64_t) {
        RegionBuilder b(target);
        b.entry(target);
        add_x0(b, 1000);
        b.return_via_x30();
        return b.finish();
    });
    log.redirect = target;
    ctx.x[0] = 5;
    call_guest_prepared(ctx, pm);
    FX_CHECK_EQ(ctx.x[0], 1116u);   // callback, then target (returns to cont), then M
    // Unregistered: M's linked call returns to its unlinked tail, the pc is translated again.
    unregister_host_entry(callee);
    FX_CHECK(rt::find_entry(callee) == nullptr);
    set_region_factory(callee, [&](std::uint64_t) {
        RegionBuilder b(callee);
        b.entry(callee);
        add_x0(b, 7);
        b.return_via_x30();
        return b.finish();
    });
    log.redirect = 0;
    const int calls = log.calls;
    ctx.x[0] = 5;
    call_guest_prepared(ctx, pm);
    FX_CHECK_EQ(ctx.x[0], 112u);
    FX_CHECK_EQ(log.calls, calls);
    set_region_factory(callee, nullptr);
    set_region_factory(pm, nullptr);
    set_region_factory(target, nullptr);
}

namespace {
int g_leaf_calls = 0;
// Even x0: halves it (handled). Odd x0: declines, changing nothing.
bool halve_even(GuestContext& ctx) {
    ++g_leaf_calls;
    if (ctx.x[0] & 1) return false;
    ctx.x[0] /= 2;
    return true;
}
} // namespace

// register_host_leaf: the leaf runs from translated code without a dispatcher
// exit and returns through the RSB; when it declines, the callback runs as a
// register_host_callback entry would (ctx.pc = return address).
FX_TEST(host_leaf_runs_or_falls_back_to_its_callback) {
    init();
    GuestCode code({});
    const auto pm = code.at(0), cont = code.at(2), callee = code.at(16);
    CallbackLog log;
    register_host_leaf(callee, &halve_even, &host_callback, &log);
    // M: bl callee; x0 += 100; ret.
    set_region_factory(pm, [&](std::uint64_t) {
        RegionBuilder b(pm);
        b.entry(pm);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        const Label continuation = a.new_label();
        b.call(cont, continuation, callee);
        a.bind(continuation);
        b.entry(cont);
        add_x0(b, 100);
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.ret(9);
        b.cover(pm, pm + 12);
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    g_leaf_calls = 0;
    for (int run = 0; run < 3; ++run) {
        const auto s0 = runtime_stats();
        ctx.x[0] = 10;
        call_guest_prepared(ctx, pm);
        FX_CHECK_EQ(ctx.x[0], 105u);           // 10 / 2 + 100: the leaf
        if (run > 0) {
            const auto d = delta(s0, runtime_stats());
            FX_CHECK_EQ(total_exits(d), 1u);   // only the return to the host
        }
    }
    FX_CHECK_EQ(log.calls, 0);
    ctx.x[0] = 5;
    call_guest_prepared(ctx, pm);
    FX_CHECK_EQ(ctx.x[0], 116u);              // 5 * 3 + 1 + 100: the callback
    FX_CHECK_EQ(log.calls, 1);
    FX_CHECK_EQ(log.pc_seen, cont);
    FX_CHECK_EQ(g_leaf_calls, 4);
    // Called directly from the host (call_guest): returns to x30 = kReturnToHostPc.
    const std::uint64_t even[] = {8}, odd[] = {3};
    FX_CHECK_EQ(call_guest(callee, even), 4u);
    FX_CHECK_EQ(call_guest(callee, odd), 10u);
    FX_CHECK_EQ(log.calls, 2);
    unregister_host_entry(callee);
    set_region_factory(pm, nullptr);
}

// A tail jump leaves no software RSB entry for cont. Exercise a cold
// lookup, the per-thread return hit and the same PC after invalidation.
FX_TEST(host_leaf_tail_return_follows_reinstalled_continuation) {
    init();
    GuestCode code({});
    const auto pm = code.at(0), cont = code.at(1024), callee = code.at(16);
    CallbackLog log;
    register_host_leaf(callee, &halve_even, &host_callback, &log);
    set_region_factory(pm, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        a.mov_imm64(Gp::rax, cont);
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.direct_exit(callee);
        b.cover(pc, pc + 4);
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    const auto slot = 2 * fast_lookup_index(cont);
    for (unsigned add : {10u, 90u}) {
        set_region_factory(cont, [add](std::uint64_t pc) {
            RegionBuilder b(pc);
            b.entry(pc);
            add_x0(b, add);
            auto& a = b.as();
            a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
            a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
            b.ret();
            b.cover(pc, pc + 4);
            return b.finish();
        });
        FX_REQUIRE(rt::translate_and_install(cont));
        for (int run = 0; run < 2; ++run) {
            ctx.x[0] = 8;
            call_guest_prepared(ctx, pm);
            FX_CHECK_EQ(ctx.x[0], add + 4);
            FX_CHECK_EQ(ctx.fast_lookup[slot], cont);
        }
        invalidate_guest_code(cont, 4);
        FX_CHECK_EQ(ctx.fast_lookup[slot], fast_lookup_empty(slot / 2));
    }
    FX_CHECK_EQ(log.calls, 0);
    set_region_factory(pm, nullptr);
    set_region_factory(cont, nullptr);
    unregister_host_entry(callee);
}

namespace {
// x0 a multiple of *data: divides it (handled). Else declines, changing nothing.
bool divide_by(GuestContext& ctx, void* data) {
    const auto divisor = *static_cast<const std::uint64_t*>(data);
    if (ctx.x[0] % divisor) return false;
    ctx.x[0] /= divisor;
    return true;
}
} // namespace

namespace {
// Request an interrupt on their own thread, as a process stop reaches a
// thread blocked in a host call: it sets x0 (1000 from the callback, 2000
// from the leaf).
void interrupting_callback(GuestContext& ctx, void* user) {
    ++*static_cast<int*>(user);
    request_interrupt(ctx, [](GuestContext& c) { c.x[0] = 1000; });
}
bool interrupting_leaf(GuestContext& ctx, void* data) {
    ++*static_cast<int*>(data);
    request_interrupt(ctx, [](GuestContext& c) { c.x[0] = 2000; });
    return true;
}
} // namespace

// A synthetic call's native entry (callback or leaf) checks
// interrupt_pending before it returns into translated code: an interrupt
// requested during the call runs before the caller's continuation.
FX_TEST(host_entries_poll_interrupts_before_returning) {
    init();
    GuestCode code({});
    const auto pm = code.at(0), cont = code.at(2), callee = code.at(16);
    set_region_factory(pm, [&](std::uint64_t) {   // M: bl callee; x0 += 100; ret
        RegionBuilder b(pm);
        b.entry(pm);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        const Label continuation = a.new_label();
        b.call(cont, continuation, callee);
        a.bind(continuation);
        b.entry(cont);
        add_x0(b, 100);
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.ret(9);
        b.cover(pm, pm + 12);
        return b.finish();
    });
    GuestContext& ctx = ensure_thread_context();
    int calls = 0;
    CallbackLog log;
    for (const bool leaf : {false, true}) {
        if (leaf) register_host_leaf(callee, &interrupting_leaf, &calls, &host_callback, &log);
        else register_host_callback(callee, &interrupting_callback, &calls);
        for (int run = 0; run < 3; ++run) {
            const auto s0 = runtime_stats();
            ctx.x[0] = 5;
            call_guest_prepared(ctx, pm);
            FX_CHECK_EQ(ctx.x[0], leaf ? 2100u : 1100u);   // the interrupt, then x0 += 100
            FX_CHECK_EQ(delta(s0, runtime_stats()).exits[static_cast<unsigned>(ExitReason::interrupt)], 1u);
        }
        unregister_host_entry(callee);
    }
    FX_CHECK_EQ(calls, 6);
    FX_CHECK_EQ(log.calls, 0);
    set_region_factory(pm, nullptr);
}

// register_host_leaf with leaf data: the leaf gets its data pointer.
FX_TEST(host_leaf_gets_its_data) {
    init();
    GuestCode code({});
    const auto callee = code.at(16);
    CallbackLog log;
    std::uint64_t divisor = 3;
    register_host_leaf(callee, &divide_by, &divisor, &host_callback, &log);
    const std::uint64_t nine[] = {9}, seven[] = {7};
    FX_CHECK_EQ(call_guest(callee, nine), 3u);
    FX_CHECK_EQ(log.calls, 0);
    FX_CHECK_EQ(call_guest(callee, seven), 22u);   // 7 * 3 + 1: the callback
    FX_CHECK_EQ(log.calls, 1);
    divisor = 7;
    FX_CHECK_EQ(call_guest(callee, seven), 1u);
    FX_CHECK_EQ(log.calls, 1);
    unregister_host_entry(callee);
}

// register_host_fp_leaf and register_host_stack_probe: fast paths skip adapter/C++
// call while out-of-range stack probes fall back cleanly to the callback.
FX_TEST(host_fp_leaf_and_stack_probe) {
    init();
    GuestCode code({});
    const auto fp_callee = code.at(16);
    const auto probe_callee = code.at(32);
    CallbackLog fp_log, probe_log;
    register_host_fp_leaf(fp_callee, &halve_even, &host_callback, &fp_log);
    const std::uint64_t eight[] = {8}, five[] = {5};
    FX_CHECK_EQ(call_guest(fp_callee, eight), 4u);
    FX_CHECK_EQ(fp_log.calls, 0);
    FX_CHECK_EQ(call_guest(fp_callee, five), 16u);   // fallback: 5 * 3 + 1
    FX_CHECK_EQ(fp_log.calls, 1);
    unregister_host_entry(fp_callee);

    // Stack probe: inline x64 checks x[9] (uint32_t) against [guest_stack_limit, guest_stack_base].
    register_host_stack_probe(probe_callee, &host_callback, &probe_log);
    GuestContext& ctx = ensure_thread_context();
    const auto saved_base = ctx.guest_stack_base, saved_limit = ctx.guest_stack_limit, saved_sp = ctx.x[31];
    ctx.guest_stack_base = 0x100000;
    ctx.guest_stack_limit = 0x0f0000;
    const auto run_probe = [&](std::uint64_t sp, std::uint64_t size) {
        ctx.x[0] = 7;
        ctx.x[9] = size;
        ctx.x[31] = sp;
        call_guest_prepared(ctx, probe_callee);
    };
    run_probe(0x0ff000, 4096);                    // in range -> inline fast path (x0 unchanged, no callback)
    FX_CHECK_EQ(probe_log.calls, 0);
    FX_CHECK_EQ(ctx.x[0], 7u);
    run_probe(0x0ff000, 0x1234000000001000ULL);   // high 32 bits of x9 ignored (uint32_t size = 4096) -> fast path
    FX_CHECK_EQ(probe_log.calls, 0);
    FX_CHECK_EQ(ctx.x[0], 7u);
    run_probe(0x0f0800, 4096);                    // sp - size < limit -> fallback callback (x0 = 7*3+1 = 22)
    FX_CHECK_EQ(probe_log.calls, 1);
    FX_CHECK_EQ(ctx.x[0], 22u);
    run_probe(0x101000, 16);                      // sp > base -> fallback callback
    FX_CHECK_EQ(probe_log.calls, 2);
    FX_CHECK_EQ(ctx.x[0], 22u);
    run_probe(0x000100, 4096);                    // size > sp -> fallback callback
    FX_CHECK_EQ(probe_log.calls, 3);
    FX_CHECK_EQ(ctx.x[0], 22u);
    ctx.guest_stack_base = saved_base;
    ctx.guest_stack_limit = saved_limit;
    ctx.x[31] = saved_sp;
    unregister_host_entry(probe_callee);
}

// ---- process exit ---------------------------------------------------------------------------------
// Keep last: runtime_prepare_exit stops the preloaders for good.

namespace {

struct InstallGate {
    static inline std::atomic<std::uint64_t> pc{0};
    static inline std::atomic<DWORD> thread{0};
    static inline HANDLE entered = nullptr;
    static inline HANDLE release = nullptr;
    static void hook(std::uint64_t at) {
        if (at != pc.load()) return;
        thread.store(GetCurrentThreadId());
        SetEvent(entered);
        WaitForSingleObject(release, INFINITE);
    }
    explicit InstallGate(std::uint64_t at) {
        entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        pc.store(at);
        rt::set_install_hook_for_tests(&hook);
    }
    ~InstallGate() {
        rt::set_install_hook_for_tests(nullptr);
        SetEvent(release);
        pc.store(0);
        CloseHandle(entered);
        CloseHandle(release);
    }
};

HANDLE start_thread(std::function<void()>* fn) {
    return CreateThread(nullptr, 0, [](void* p) -> DWORD {
        (*static_cast<std::function<void()>*>(p))();
        return 0;
    }, fn, 0, nullptr);
}

} // namespace

FX_TEST(process_exit_parks_a_preloader_holding_the_map_lock) {
    init();
    DormantExit p;
    set_cached_region(p.pa, [&](std::uint64_t) { return DormantExit::region_b(p.pa); });
    set_cached_region(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    set_cached_starts(p.code.base(), {p.pa, p.pb});
    const auto s0 = runtime_stats();
    {
        // A preloader stops inside install (exclusive map lock held) when exit starts.
        InstallGate gate(p.pa);
        FX_REQUIRE(notify_module_ready(p.code.base(), 100));
        FX_REQUIRE(WaitForSingleObject(InstallGate::entered, 5000) == WAIT_OBJECT_0);
        FX_CHECK(!rt::region_locks_free());
        // Don't count thread startup against the wait for runtime_prepare_exit.
        std::latch started(1);
        std::function<void()> prepare = [&] {
            started.count_down();
            runtime_prepare_exit();
        };
        HANDLE exiting = start_thread(&prepare);
        FX_REQUIRE(exiting);
        started.wait();
        // runtime_prepare_exit waits for the preloader to leave the region...
        FX_CHECK_EQ(WaitForSingleObject(exiting, 100), static_cast<DWORD>(WAIT_TIMEOUT));
        SetEvent(InstallGate::release);
        // ...and returns once it did, before it starts another region.
        FX_CHECK_EQ(WaitForSingleObject(exiting, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
        CloseHandle(exiting);
    }
    // ExitProcess may now terminate the preloaders: nothing is left held.
    FX_CHECK(rt::region_locks_free());
    FX_CHECK(runtime_exit_safe());
    FX_CHECK_EQ(runtime_stats().preloaded - s0.preloaded, 1u);
    Sleep(50);
    FX_CHECK(!rt::find_entry(p.pb));               // stopped: pb was never preloaded
    FX_CHECK(!notify_module_ready(p.code.base(), 101) || !rt::find_entry(p.pb));
    set_cached_starts(p.code.base(), {});
    set_cached_region(p.pa, nullptr);
    set_cached_region(p.pb, nullptr);
}

FX_TEST(process_exit_detects_a_lock_left_by_a_terminated_thread) {
    init();
    // Without parking, ExitProcess terminates a thread wherever it is. Here a
    // guest thread is stopped (as ExitProcess would leave it) inside install,
    // holding the map lock: the next translation miss would block forever,
    // which is what guest DLL_PROCESS_DETACH would run into.
    DormantExit p;
    set_region_factory(p.pa, [&](std::uint64_t) { return DormantExit::region_b(p.pa); });
    set_region_factory(p.pb, [&](std::uint64_t) { return DormantExit::region_b(p.pb); });
    InstallGate gate(p.pa);
    std::function<void()> guest = [&] {
        const std::uint64_t args[] = {0};
        call_guest(p.pa, args);
    };
    HANDLE victim = start_thread(&guest);
    FX_REQUIRE(WaitForSingleObject(InstallGate::entered, 5000) == WAIT_OBJECT_0);
    HANDLE suspended = OpenThread(THREAD_SUSPEND_RESUME, FALSE, InstallGate::thread.load());
    FX_REQUIRE(suspended && SuspendThread(suspended) != static_cast<DWORD>(-1));
    FX_CHECK(!runtime_exit_safe());                 // reported, never waited for
    std::function<void()> detach = [&] { (void)rt::find_entry(p.pb); };
    HANDLE detach_thread = start_thread(&detach);
    FX_CHECK_EQ(WaitForSingleObject(detach_thread, 200), static_cast<DWORD>(WAIT_TIMEOUT));   // the deadlock
    ResumeThread(suspended);
    SetEvent(InstallGate::release);
    FX_CHECK_EQ(WaitForSingleObject(victim, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
    FX_CHECK_EQ(WaitForSingleObject(detach_thread, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
    FX_CHECK(runtime_exit_safe());
    CloseHandle(suspended);
    CloseHandle(victim);
    CloseHandle(detach_thread);
    set_region_factory(p.pa, nullptr);
    set_region_factory(p.pb, nullptr);
}

// ---- tiering -------------------------------------------------------------------------------
namespace transmute::fx::rt {
void tier_up_rejection_for_tests(std::uint64_t pc, std::size_t capacity, void (*after_admission)(std::uint64_t));
}

namespace {

// A tier-0 region at pc: counts entries (dec [rip+counter]; jz -> tier_up
// exit), then x0 += add; ret through the RSB. The counter's rel32 initially
// addresses a slot at the end of the code (the runtime repoints it).
TranslatedRegion tier0_region(std::uint64_t pc, std::int32_t add, unsigned scale = 1) {
    RegionBuilder b(pc);
    b.entry(pc);
    auto& a = b.as();
    a.db(0xff);
    a.db(0x0d);
    const auto counter = static_cast<std::uint32_t>(a.size());
    a.dd(0);
    const Label up = a.new_label();
    a.jcc(x64::Cond::e, up);
    add_x0(b, add);
    b.ret(9);
    a.bind(up);
    b.set_pc(pc);
    a.mov(32, ptr(Gp::r15, d_exit_reason), static_cast<std::int32_t>(ExitReason::tier_up));
    a.jmp(ptr(Gp::r15, d_stub_exit));
    a.align(4);
    const auto slot = static_cast<std::uint32_t>(a.size());
    a.dd(3);   // a stale initial value, ignored on installation
    a.dd(scale);
    b.cover(pc, pc + 8);
    TranslatedRegion r = b.finish();
    const auto rel = static_cast<std::int32_t>(slot) - static_cast<std::int32_t>(counter + 4);
    std::memcpy(r.code.data() + counter, &rel, 4);
    r.tier = 0;
    r.tier_counter = counter;
    r.tier_counter_slot = slot;
    return r;
}

TranslatedRegion tier1_region(std::uint64_t pc, std::int32_t add) {
    RegionBuilder b(pc);
    b.entry(pc);
    add_x0(b, add);
    b.ret(9);
    b.cover(pc, pc + 8);
    return b.finish();
}

} // namespace

FX_TEST(tier_up_installs_current_counter_policy) {
    init();
    GuestCode code({});
    GuestModule module{};
    module.base = module.text_begin = code.base();
    module.size = 0x1000;
    module.text_end = module.base + module.size;
    set_fake_module(&module);
    const auto threshold = rt::jit_translate_options().tier_threshold;
    unsigned index = 0;
    for (const bool cached : {false, true}) {
        for (const bool loop : {false, true}) {
            for (const unsigned scale : {1u, 16u}) {
                const auto pc = code.at(4 * index++);
                auto region = tier0_region(pc, 1, scale);
                const auto field = region.tier_counter;
                if (loop) region.tier_counter = 0;   // leave the decrement pointing at the embedded slot
                const auto factory = [region](std::uint64_t) { return region; };
                if (cached) set_cached_region(pc, factory);
                else set_region_factory(pc, factory);
                const auto* host = rt::translate_and_install(pc);
                set_cached_region(pc, nullptr);
                set_region_factory(pc, nullptr);
                FX_CHECK(host != nullptr);
                if (!host) continue;
                const auto* counter = static_cast<const std::uint32_t*>(rel32_target(host, field));
                const auto expected = scale == 16 && threshold > 0x07ffffffu ? 0x7fffffffu : scale * threshold;
                FX_CHECK_EQ(*counter, expected);
                FX_CHECK_EQ(counter == reinterpret_cast<const std::uint32_t*>(
                    static_cast<const std::uint8_t*>(host) + region.tier_counter_slot), loop);
                rt::tier_up_rejection_for_tests(pc, 0, nullptr);   // queue full
                FX_CHECK_EQ(*counter, 256u);
                rt::tier_up_rejection_for_tests(pc, 1, nullptr);   // only worker failed to start
                FX_CHECK_EQ(*counter, 256u);
            }
        }
    }
    set_fake_module(nullptr);
}

FX_TEST(tier_up_failed_worker_leaves_replacement_counter_alone) {
    init();
    GuestCode code({});
    const auto pc = code.base();
    set_region_factory(pc, [](std::uint64_t at) { return tier0_region(at, 1, 16); });
    const auto field = tier0_region(pc, 1).tier_counter;
    const auto* original = rt::translate_and_install(pc);
    FX_REQUIRE(original != nullptr);
    const auto initial = *static_cast<const std::uint32_t*>(rel32_target(original, field));
    rt::tier_up_rejection_for_tests(pc, 1, [](std::uint64_t at) {
        const auto* host = rt::find_entry(at);
        FX_REQUIRE(host != nullptr);
        FX_CHECK_EQ(*static_cast<const std::uint32_t*>(rel32_target(host, tier0_region(at, 1).tier_counter)), 0x7fffffffu);
        invalidate_guest_code(at, 4);
        FX_CHECK(rt::translate_and_install(at) != nullptr);
    });
    set_region_factory(pc, nullptr);
    const auto* replacement = rt::find_entry(pc);
    FX_REQUIRE(replacement != nullptr && replacement != original);
    FX_CHECK_EQ(*static_cast<const std::uint32_t*>(rel32_target(replacement, field)), initial);
}

FX_TEST(tier_up_replaces_entries_links_lookup_and_rsb) {
    init();
    GuestCode code({});
    // M at pm: x19 = x30; bl F; x30 = x19; x0 += 100; ret.   F at pf: x0 += 1 (tier 0) / 2 (tier 1).
    const auto pm = code.at(0), cont = code.at(2), pf = code.at(16);
    std::uint32_t call_field = 0;
    set_region_factory(pm, [&](std::uint64_t) {
        RegionBuilder b(pm);
        b.entry(pm);
        auto& a = b.as();
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(30)));
        a.mov(64, ptr(Gp::r15, x_disp(19)), Gp::rax);
        const Label continuation = a.new_label();
        b.call(cont, continuation, pf);
        call_field = b.as().size() >= 4 ? static_cast<std::uint32_t>(b.as().size() - 4) : 0;
        a.bind(continuation);
        b.entry(cont);
        add_x0(b, 100);
        a.mov(64, Gp::rax, ptr(Gp::r15, x_disp(19)));
        a.mov(64, ptr(Gp::r15, x_disp(30)), Gp::rax);
        b.ret(9);
        b.cover(pm, pm + 12);
        return b.finish();
    });
    int tier0_built = 0, tier1_built = 0;
    set_region_factory(pf, [&](std::uint64_t) {
        TranslatedRegion region;
        if (g_last_lazy.load()) {   // first translations are lazy (tier 0)
            ++tier0_built;
            region = tier0_region(pf, 1);
        } else {
            ++tier1_built;
            region = tier1_region(pf, 2);
        }
        // A disjoint dependency shares the page across replacement and
        // retirement. Each tier must still contribute exactly one node.
        region.guest_ranges.emplace_back(pf + 32, pf + 36);
        return region;
    });
    GuestContext& ctx = ensure_thread_context();
    const auto run = [&] {
        ctx.x[0] = 0;
        call_guest_prepared(ctx, pm);
        return ctx.x[0];
    };
    FX_CHECK_EQ(run(), 101u);
    const void* f0 = rt::find_entry(pf);
    FX_REQUIRE(f0 != nullptr);
    FX_CHECK_EQ(tier0_built, 1);
    // The counter lives outside the region's code (never next to code).
    {
        const auto r0 = tier0_region(pf, 1);
        const auto* counter = static_cast<const std::uint8_t*>(rel32_target(f0, r0.tier_counter));
        const auto* begin = static_cast<const std::uint8_t*>(f0);
        FX_CHECK(counter < begin || counter >= begin + r0.code.size());
    }
    // A stale RSB entry returning into F's tier-0 entry is moved with it.
    const auto slot = (ctx.rsb_top + 5) % kRsbEntries;
    ctx.rsb[slot] = {pf, f0};
    const auto s0 = runtime_stats();
    std::uint64_t first_tier1 = 0;
    for (std::uint64_t i = 1; i <= 5000 && !first_tier1; ++i)
        if (run() == 102u) first_tier1 = i;
    FX_CHECK(first_tier1 >= 240 && first_tier1 <= 280);   // default volatile JIT threshold: 256 entries
    const auto s1 = runtime_stats();
    FX_CHECK_EQ(s1.tier_ups - s0.tier_ups, 1u);
    // F's tier-0 region lost its only entry: retired (its chunk counts it as
    // dead, so reclaim may take the chunk back), not killed.
    FX_CHECK_EQ(s1.retired_regions - s0.retired_regions, 1u);
    FX_CHECK_EQ(s1.invalidated_regions, s0.invalidated_regions);
    FX_CHECK_EQ(tier1_built, 1);
    FX_CHECK_EQ(s1.exits[static_cast<unsigned>(ExitReason::tier_up)] - s0.exits[static_cast<unsigned>(ExitReason::tier_up)], 1u);
    const void* f1 = rt::find_entry(pf);
    FX_REQUIRE(f1 != nullptr && f1 != f0);
    FX_CHECK(rt::lookup_probe(pf) == f1);
    FX_CHECK(ctx.rsb[slot].host_entry == f1);
    // M's call is linked to the tier-1 entry; steady state has no exits but the return.
    const void* m = rt::find_entry(pm);
    FX_REQUIRE(m != nullptr);
    std::size_t linked_to_f1 = 0;
    for (std::uint32_t off = 0; off + 4 <= 0x200; off += 4)
        if (rel32_target(m, off) == f1) ++linked_to_f1;
    FX_CHECK(linked_to_f1 >= 1u);
    const auto s2 = runtime_stats();
    for (int i = 0; i < 10; ++i) FX_CHECK_EQ(run(), 102u);
    const auto d = delta(s2, runtime_stats());
    FX_CHECK_EQ(total_exits(d), 10u);
    FX_CHECK_EQ(d.exits[kReturn], 10u);
    FX_CHECK_EQ(d.translations, 0u);
    // SMC invalidation reaches both tiers (the retired tier-0 region stays registered on its pages).
    FX_CHECK_EQ(rt::live_regions_on_page(pf), 3u);
    const auto s3 = runtime_stats();
    invalidate_guest_code(pf, 4);
    FX_CHECK_EQ(delta(s3, runtime_stats()).invalidated_regions, 2u);
    FX_CHECK_EQ(rt::live_regions_on_page(pf), 1u);
    FX_CHECK(rt::find_entry(pf) == nullptr);
    FX_CHECK_EQ(run(), 101u);   // retranslated as tier 0 again
    FX_CHECK_EQ(tier0_built, 2);
    (void)call_field;
    set_region_factory(pm, nullptr);
    set_region_factory(pf, nullptr);
}

FX_TEST(tier1_install_keeps_entries_of_equal_or_higher_tiers) {
    init();
    GuestCode code({});
    const auto pa = code.at(0), pb = code.at(8);
    // Tier-1 region A also provides an entry for pb; B (tier 1) was installed first and keeps pb.
    set_region_factory(pb, [&](std::uint64_t) { return tier1_region(pb, 10); });
    set_region_factory(pa, [&](std::uint64_t) {
        RegionBuilder b(pa);
        b.entry(pa);
        add_x0(b, 1);
        b.ret(9);
        b.entry(pb);
        add_x0(b, 20);
        b.ret(9);
        b.cover(pa, pa + 12);
        return b.finish();
    });
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(pb, args), 10u);
    FX_CHECK_EQ(call_guest(pa, args), 1u);
    FX_CHECK_EQ(call_guest(pb, args), 10u);   // the first translation of pb keeps it
    set_region_factory(pa, nullptr);
    set_region_factory(pb, nullptr);
}

// ---- parallel first translations -----------------------------------------------------------

FX_TEST(threads_translate_different_pcs_in_parallel_and_the_same_pc_once) {
    init();
    GuestCode code({});
    const auto pa = code.at(0), pb = code.at(16);
    HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<int> built_a{0};
    // A's translation blocks until released; B's does not.
    set_region_factory(pa, [&](std::uint64_t) {
        ++built_a;
        SetEvent(entered);
        WaitForSingleObject(release, 10000);
        return tier1_region(pa, 1);
    });
    set_region_factory(pb, [&](std::uint64_t) { return tier1_region(pb, 10); });
    const auto s0 = runtime_stats();
    const void* host_first = nullptr;
    const void* host_second = nullptr;
    std::function<void()> first = [&] { host_first = rt::translate_and_install(pa); };
    std::function<void()> second = [&] { host_second = rt::translate_and_install(pa); };
    HANDLE t1 = start_thread(&first);
    FX_REQUIRE(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0);
    HANDLE t2 = start_thread(&second);
    // Another pc translates while A's translation is in flight.
    FX_CHECK(rt::translate_and_install(pb) != nullptr);
    // The second thread waits for A instead of translating it again.
    for (int i = 0; i < 500 && runtime_stats().translation_waits == s0.translation_waits; ++i) Sleep(10);
    FX_CHECK(runtime_stats().translation_waits - s0.translation_waits >= 1u);
    FX_CHECK_EQ(WaitForSingleObject(t2, 0), static_cast<DWORD>(WAIT_TIMEOUT));
    SetEvent(release);
    FX_CHECK_EQ(WaitForSingleObject(t1, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
    FX_CHECK_EQ(WaitForSingleObject(t2, 5000), static_cast<DWORD>(WAIT_OBJECT_0));
    FX_CHECK_EQ(built_a.load(), 1);
    FX_CHECK(host_first != nullptr);
    FX_CHECK_EQ(host_first, host_second);
    const std::uint64_t args[] = {0};
    FX_CHECK_EQ(call_guest(pa, args), 1u);
    FX_CHECK_EQ(call_guest(pb, args), 10u);
    CloseHandle(t1);
    CloseHandle(t2);
    CloseHandle(entered);
    CloseHandle(release);
    set_region_factory(pa, nullptr);
    set_region_factory(pb, nullptr);
}

FX_TEST(parallel_translation_claims_survive_shared_lookup_collisions) {
    init();
    GuestCode code({});
    constexpr unsigned count = 16;
    std::atomic<unsigned> builds[count]{}, errors{0};
    std::latch start(count);
    const auto pc = [&](unsigned i) { return code.at(i * 16); };
    const auto alias = [&](unsigned i) { return pc(i) ^ (1ull << kLookupTagShift) ^ 4ull; };
    for (unsigned i = 0; i < count; ++i) {
        FX_REQUIRE(rt::lookup_index(pc(i)) == rt::lookup_index(alias(i)));
        register_host_entry(alias(i), make_add_host_entry(100 + i));
        set_region_factory(pc(i), [&, i](std::uint64_t at) {
            ++builds[i];
            return tier1_region(at, static_cast<std::int32_t>(i + 1));
        });
    }
    std::thread threads[count];
    for (unsigned t = 0; t < count; ++t) threads[t] = std::thread([&, t] {
        ensure_thread_context();
        start.arrive_and_wait();
        const std::uint64_t args[] = {0};
        for (unsigned j = 0; j < 256; ++j) {
            // Pairs of threads race on the same initial misses. The host
            // alias displaces the shared slot before the next demand hit.
            const auto i = (j + t / 2) % count;
            if (call_guest(pc(i), args) != i + 1 || call_guest(alias(i), args) != 100 + i) ++errors;
        }
    });
    for (auto& t : threads) t.join();
    FX_CHECK_EQ(errors.load(), 0u);
    for (unsigned i = 0; i < count; ++i) {
        FX_CHECK_EQ(builds[i].load(), 1u);
        set_region_factory(pc(i), nullptr);
        unregister_host_entry(alias(i));
    }
}

FX_TEST(fast_lookup_empty_keys_never_collide_at_16k_slots) {
    FX_CHECK_EQ(kFastLookupBits, 14u);
    FX_CHECK_EQ(kFastLookupSlots, 16384u);
    for (std::size_t slot = 0; slot < kFastLookupSlots; ++slot) {
        const std::uint64_t empty = fast_lookup_empty(slot);
        FX_CHECK((empty & 3u) != 0u);
        FX_CHECK(fast_lookup_index(empty) != slot);
    }
}

FX_TEST(flat_map_backward_shift_and_churn) {
    init();
    FX_CHECK(rt::flat_map_self_test_for_tests());
}

FX_TEST(install_bulk_regions_links_metadata_and_invalidation) {
    init();
    constexpr std::size_t kCount = 256;
    constexpr std::size_t kBytes = 0x4000;   // 4 pages (4,096 A64 words)
    GuestCode code({}, kBytes);
    for (std::size_t i = 0; i < kCount * 4; ++i) code.words()[i] = kRet;
    std::vector<std::uint64_t> pcs(kCount);
    for (std::size_t i = 0; i < kCount; ++i) pcs[i] = code.at(i * 4);
    for (std::size_t i = 0; i < kCount; ++i) {
        set_region_factory(pcs[i], [&, i](std::uint64_t pc) {
            RegionBuilder b(pc);
            b.entry(pc);
            add_x0(b, 1);
            const auto fault_begin = b.as().size();
            b.as().nop();
            const auto fault_end = b.as().size();
            b.fault_site(fault_begin, fault_end, pc);
            if (i + 1 < kCount) b.direct_exit(pcs[i + 1]);
            else b.return_via_x30();
            // Exercise unsorted multi-page range deduplication in LocalPages.
            b.cover(pc, pc + 16);
            if (i > 0) b.cover(pcs[0], pcs[0] + 4);
            return b.finish();
        });
    }
    const std::size_t pending_before = rt::exit_refs_for_tests(nullptr);
    // Install in forward order: each region's exit to pcs[i + 1] starts pending,
    // then immediately resolves via link_pending when pcs[i + 1] installs.
    for (std::size_t i = 0; i < kCount; ++i) {
        const void* host = rt::translate_and_install(pcs[i]);
        FX_REQUIRE(host != nullptr);
    }
    FX_CHECK_EQ(rt::exit_refs_for_tests(nullptr), pending_before);
    // Verify packed metadata and fault-site lookup on the first and last regions.
    const void* first_host = rt::find_entry(pcs.front());
    const void* last_host = rt::find_entry(pcs.back());
    FX_REQUIRE(first_host && last_host);
    std::vector<FaultSite> faults;
    FX_REQUIRE(rt::region_fault_sites(reinterpret_cast<std::uint64_t>(first_host), faults));
    FX_REQUIRE(faults.size() == 1);
    rt::FaultInfo fi{};
    FX_REQUIRE(rt::find_fault_site(reinterpret_cast<std::uint64_t>(first_host) + faults[0].host_begin, fi));
    FX_CHECK_EQ(fi.site.guest_pc, pcs.front());
    FX_CHECK(fi.pins.empty());
    FX_CHECK(fi.map.empty());
    // Execute the full linked chain: 256 increments with a single return exit.
    const auto s0 = runtime_stats();
    const std::uint64_t args[] = {100};
    FX_CHECK_EQ(call_guest(pcs.front(), args), 100u + kCount);
    const auto d = delta(s0, runtime_stats());
    FX_CHECK_EQ(d.exits[kLink], 0u);
    FX_CHECK_EQ(d.exits[kReturn], 1u);
    for (std::size_t i = 0; i < kCount; ++i) set_region_factory(pcs[i], nullptr);
    invalidate_guest_code(code.base(), kBytes);
    FX_CHECK(rt::find_entry(pcs.front()) == nullptr);
    FX_CHECK(rt::find_entry(pcs.back()) == nullptr);
}

FX_TEST(table_shadow_first_dispatch_after_context_reuse) {
    init();
    LinkedPair pair;
    const auto* host = rt::translate_and_install(pair.pa);
    FX_REQUIRE(host);
    GuestContext ctx{};
    rt::table_shadow_init_context(ctx);
    const auto* initial = ctx.table_shadow;
    const auto miss = reinterpret_cast<std::uintptr_t>(rt::g_stubs.table_shadow_miss);
    // On a change of base the generated branch decrements retry before
    // consulting the slot's disabled marker. Both first uses must miss.
    for (const auto slot : {0u, kTableShadowSlots - 1}) {
        FX_REQUIRE(ctx.table_shadow == initial);
        FX_CHECK_EQ(ctx.table_shadow_base, 0u);
        FX_REQUIRE(ctx.table_shadow_retry == 1);
        --ctx.table_shadow_retry;
        FX_CHECK_EQ(ctx.table_shadow[-1], miss);
        FX_CHECK(ctx.table_shadow[2 * slot] != pair.pa);
        ctx.table_shadow_base = 0x700012340ull;
        rt::table_shadow_miss(ctx, slot, pair.pa);
        FX_CHECK(ctx.table_shadow != initial);
        FX_CHECK_EQ(ctx.table_shadow[2 * slot], pair.pa);
        FX_CHECK_EQ(ctx.table_shadow[2 * slot + 1], reinterpret_cast<std::uintptr_t>(host));
        rt::table_shadow_destroy_context(ctx);
    }
}

FX_TEST(table_shadow_parallel_switches_scrub_both_tables) {
    init();
    LinkedPair pair;
    const auto* first = rt::translate_and_install(pair.pa);
    const auto* second = rt::translate_and_install(pair.pb);
    FX_REQUIRE(first && second);
    const auto miss = reinterpret_cast<std::uintptr_t>(rt::g_stubs.table_shadow_miss);
    std::atomic<unsigned> ready{0}, errors{0};
    std::atomic<bool> scrubbed{false};
    std::thread threads[8];
    std::latch start(std::size(threads));
    for (auto& t : threads) t = std::thread([&] {
        GuestContext ctx{};
        rt::table_shadow_init_context(ctx);
        const std::uint64_t* shadows[2]{};
        start.arrive_and_wait();
        for (unsigned i = 0; i < 4096; ++i) {
            const auto which = i & 1;
            ctx.table_shadow_base = 0x700012340ull + which * 0x10000;
            rt::table_shadow_miss(ctx, 3, which ? pair.pb : pair.pa);
            if (i < 2) shadows[which] = ctx.table_shadow;
            if (ctx.table_shadow != shadows[which] ||
                ctx.table_shadow[7] != reinterpret_cast<std::uintptr_t>(which ? second : first)) ++errors;
        }
        ++ready;
        while (!scrubbed.load()) Sleep(1);
        if (shadows[0][7] != miss || shadows[1][7] != miss) ++errors;
        rt::table_shadow_destroy_context(ctx);
    });
    const bool filled = wait_for([&] { return ready.load() == std::size(threads); });
    if (filled) invalidate_guest_code(pair.code.base(), 0x1000);
    scrubbed = true;
    for (auto& t : threads) t.join();
    FX_CHECK(filled);
    FX_CHECK_EQ(errors.load(), 0u);
}

FX_TEST(table_shadow_retarget_shared_handler_after_scrub_and_node_reuse) {
    init();
    LinkedPair pair;
    const void* first = rt::translate_and_install(pair.pa);
    const void* second = rt::translate_and_install(pair.pb);
    FX_REQUIRE(first && second && first != second);
    GuestContext ctx{};
    rt::table_shadow_init_context(ctx);
    ctx.table_shadow_base = 0x700012340ull;
    constexpr std::size_t count = 4096;
    const auto miss = reinterpret_cast<std::uintptr_t>(rt::g_stubs.table_shadow_miss);
    for (std::size_t i = 0; i < count; ++i) rt::table_shadow_miss(ctx, i, pair.pa);
    // Replace from the tail of the shared handler's registration list.
    for (std::size_t i = 0; i < count; i += 2) rt::table_shadow_miss(ctx, i, pair.pb);
    rt::table_shadow_scrub(first);
    for (std::size_t i = 0; i < count; ++i)
        FX_CHECK_EQ(ctx.table_shadow[2 * i + 1], i % 2 ? miss : reinterpret_cast<std::uintptr_t>(second));
    // Reverse the order so a scrubbed node is likely reused for another slot.
    for (std::size_t i = count; i-- > 0;) rt::table_shadow_miss(ctx, i, pair.pa);
    rt::table_shadow_scrub(second);
    for (std::size_t i = 0; i < count; ++i)
        FX_CHECK_EQ(ctx.table_shadow[2 * i + 1], reinterpret_cast<std::uintptr_t>(first));
    rt::table_shadow_scrub(first);
    for (std::size_t i = 0; i < count; ++i) FX_CHECK_EQ(ctx.table_shadow[2 * i + 1], miss);
    rt::table_shadow_destroy_context(ctx);
}

FX_TEST(table_shadow_wide_switch_1024_entries_fill_scrub_and_destroy) {
    init();
    constexpr std::size_t kHandlers = 64;
    constexpr std::size_t kSwitchEntries = 1024;
    constexpr std::size_t kBytes = 0x4000;
    GuestCode code({}, kBytes);
    for (std::size_t i = 0; i < kHandlers * 4; ++i) code.words()[i] = kRet;
    std::vector<std::uint64_t> handler_pcs(kHandlers);
    std::vector<const void*> handler_hosts(kHandlers);
    for (std::size_t i = 0; i < kHandlers; ++i) {
        handler_pcs[i] = code.at(i * 4);
        set_region_factory(handler_pcs[i], [i](std::uint64_t pc) { return tier1_region(pc, static_cast<std::int32_t>(i + 1)); });
        handler_hosts[i] = rt::translate_and_install(handler_pcs[i]);
        FX_REQUIRE(handler_hosts[i] != nullptr);
    }

    GuestContext ctx{};
    rt::table_shadow_init_context(ctx);
    const std::uint64_t table_base = 0x700012340ull;
    ctx.table_shadow_base = table_base;
    const auto miss_addr = reinterpret_cast<std::uint64_t>(rt::g_stubs.table_shadow_miss);

    // Fill all 1,024 slots (slot 0 allocates the shadow; slots 1..1023 hit the fast refill path).
    for (std::size_t slot = 0; slot < kSwitchEntries; ++slot) {
        const std::size_t h = slot % kHandlers;
        rt::table_shadow_miss(ctx, slot, handler_pcs[h]);
    }
    FX_REQUIRE(ctx.table_shadow != nullptr);
    FX_CHECK_EQ(ctx.table_shadow[-1], miss_addr);   // ABI contract: [rax - 8] == table_shadow_miss
    for (std::size_t slot = 0; slot < kSwitchEntries; ++slot) {
        const std::size_t h = slot % kHandlers;
        FX_CHECK_EQ(ctx.table_shadow[2 * slot], handler_pcs[h]);
        FX_CHECK_EQ(ctx.table_shadow[2 * slot + 1], reinterpret_cast<std::uint64_t>(handler_hosts[h]));
    }

    // Scrub handler 0: every slot holding handler_hosts[0] resets to miss_addr, others stay intact.
    rt::table_shadow_scrub(handler_hosts[0]);
    for (std::size_t slot = 0; slot < kSwitchEntries; ++slot) {
        const std::size_t h = slot % kHandlers;
        const std::uint64_t expected_host = h == 0 ? miss_addr : reinterpret_cast<std::uint64_t>(handler_hosts[h]);
        FX_CHECK_EQ(ctx.table_shadow[2 * slot + 1], expected_host);
    }
    // Refill scrubbed slot 0 cleanly with the same target.
    rt::table_shadow_miss(ctx, 0, handler_pcs[0]);
    FX_CHECK_EQ(ctx.table_shadow[0], handler_pcs[0]);
    FX_CHECK_EQ(ctx.table_shadow[1], reinterpret_cast<std::uint64_t>(handler_hosts[0]));

    // Exceeding kMaxSlotUpdates on slot 1 disables only slot 1 (pc == 1, host == miss_addr).
    for (std::size_t u = 1; u <= 10; ++u) {
        rt::table_shadow_miss(ctx, 1, handler_pcs[(1 + u) % kHandlers]);
    }
    FX_CHECK_EQ(ctx.table_shadow[2 * 1], 1u);
    FX_CHECK_EQ(ctx.table_shadow[2 * 1 + 1], miss_addr);
    FX_CHECK_EQ(ctx.table_shadow[2 * 2 + 1], reinterpret_cast<std::uint64_t>(handler_hosts[2]));

    rt::table_shadow_destroy_context(ctx);
    FX_CHECK_EQ(ctx.table_shadow_base, 0u);
    for (std::size_t i = 0; i < kHandlers; ++i) set_region_factory(handler_pcs[i], nullptr);
    invalidate_guest_code(code.base(), kBytes);
}

FX_TEST(exit_info_and_region_compact_layout_covers_skip_and_ic) {
    init();
    FX_CHECK_EQ(sizeof(rt::ExitInfo), std::size_t{32});
    FX_CHECK_EQ(sizeof(rt::Region), std::size_t{80});
    {
        rt::ExitInfo plain{0x1000, 16, -4, 0, UINT32_MAX, rt::ExitInfo::pack_aux(false, 0, 0)};
        FX_CHECK(!plain.linked());
        FX_CHECK_EQ(plain.skip_offset(), 0u);
        FX_CHECK_EQ(plain.ic_offset(), 0u);
        plain.set_linked(true);
        FX_CHECK(plain.linked());
        FX_CHECK_EQ(plain.skip_offset(), 0u);
        FX_CHECK_EQ(plain.ic_offset(), 0u);
        plain.set_linked(false);
        FX_CHECK(!plain.linked());

        rt::ExitInfo with_skip{0x2000, 32, -8, -4, UINT32_MAX, rt::ExitInfo::pack_aux(false, 20, 0)};
        FX_CHECK(!with_skip.linked());
        FX_CHECK_EQ(with_skip.skip_offset(), 20u);
        FX_CHECK_EQ(with_skip.ic_offset(), 0u);
        with_skip.set_linked(true);
        FX_CHECK(with_skip.linked());
        FX_CHECK_EQ(with_skip.skip_offset(), 20u);
        FX_CHECK_EQ(with_skip.ic_offset(), 0u);
        with_skip.set_linked(false);
        FX_CHECK(!with_skip.linked());
        FX_CHECK_EQ(with_skip.skip_offset(), 20u);

        rt::ExitInfo with_ic{0, 48, -12, 0, UINT32_MAX, rt::ExitInfo::pack_aux(false, 0, 64)};
        FX_CHECK(!with_ic.linked());
        FX_CHECK_EQ(with_ic.skip_offset(), 0u);
        FX_CHECK_EQ(with_ic.ic_offset(), 64u);
        with_ic.set_linked(true);
        FX_CHECK(with_ic.linked());
        FX_CHECK_EQ(with_ic.skip_offset(), 0u);
        FX_CHECK_EQ(with_ic.ic_offset(), 64u);
        with_ic.set_linked(false);
        FX_CHECK(!with_ic.linked());
        FX_CHECK_EQ(with_ic.ic_offset(), 64u);
    }

    // Exercise a flag-skip exit on a mapped cached region: links to skip_offset
    // when target has flags_dead, restores both fields on invalidation.
    GuestCode code({});
    const auto pa = code.at(0), pb = code.at(16);
    std::uint32_t main_off{}, skip_off{};
    set_cached_region(pa, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        auto& a = b.as();
        const auto tail = a.new_label(), save = a.new_label();
        a.align_rel32_after(1);
        skip_off = static_cast<std::uint32_t>(a.jmp(save));
        a.bind(save);
        a.mov(64, ptr(Gp::r15, ctx_disp(offsetof(GuestContext, nzcv))), 0x40000000);
        a.align_rel32_after(1);
        main_off = static_cast<std::uint32_t>(a.jmp(tail));
        a.bind(tail);
        const auto fixup = a.mov_imm64(Gp::rcx, pb);
        a.jmp(ptr(Gp::r15, ctx_disp(offsetof(GuestContext, arena_base))));
        auto t = b.finish();
        t.fixups.push_back({static_cast<std::uint32_t>(fixup), FixupKind::guest_address_imm64, pb});
        t.exits.push_back({main_off, pb, skip_off});
        return t;
    });
    set_cached_region(pb, [&](std::uint64_t pc) {
        RegionBuilder b(pc);
        b.entry(pc);
        add_x0(b, 7);
        b.return_via_x30();
        auto t = b.finish();
        t.entries[0].flags_dead = true;
        return t;
    });
    const void* host_a = rt::translate_and_install(pa);
    FX_REQUIRE(host_a != nullptr);
    const void* orig_save = rel32_target(host_a, skip_off);
    const void* orig_tail = rel32_target(host_a, main_off);
    const void* host_b = rt::translate_and_install(pb);
    FX_REQUIRE(host_b != nullptr);
    FX_CHECK(rel32_target(host_a, skip_off) == host_b);
    FX_CHECK(rel32_target(host_a, main_off) == orig_tail);
    const std::uint64_t args[] = {5};
    FX_CHECK_EQ(call_guest(pa, args), 12u);
    invalidate_guest_code(pb, 4);
    FX_CHECK(rel32_target(host_a, skip_off) == orig_save);
    FX_CHECK(rel32_target(host_a, main_off) == orig_tail);
    set_cached_region(pa, nullptr);
    set_cached_region(pb, nullptr);
    invalidate_guest_code(code.base(), 0x4000);
}

FX_TEST(mapped_cached_region_borrows_immutable_metadata_and_frees_owner_on_reclaim) {
    init();
    rt::reclaim_resume_for_tests();
    ensure_thread_context();
    // Install 64 cached regions carrying ~10 KiB of immutable metadata each
    // (~640 KiB total if copied into chunk metadata blocks). Borrowing from the
    // validated record keeps private chunk metadata growth tiny (<= 1 block)
    // while serving fault sites, fault maps, pins, sampling and guest ranges.
    constexpr std::size_t kRegions = 64;
    constexpr std::size_t kFaultsPerRegion = 256;
    GuestCode code({}, 0x4000);
    for (std::size_t i = 0; i < kRegions; ++i) {
        const auto pc = code.at(i * 4);
        set_cached_region(pc, [pc, i](std::uint64_t) {
            RegionBuilder b(pc);
            b.entry(pc);
            add_x0(b, static_cast<std::int32_t>(i + 1));
            b.pin(19, Gp::rbx);
            b.pin(20, Gp::rsi);
            for (std::size_t f = 0; f < kFaultsPerRegion; ++f) {
                const auto fb = b.as().size();
                b.as().nop();
                const auto fe = b.as().size();
                b.fault_site(fb, fe, pc + (f & 3u) * 4, FlagsLocation::context, 0);
                if (f == 0 || f + 1 == kFaultsPerRegion) {
                    b.fault_map({{static_cast<std::uint8_t>(1 + (f & 7u)), static_cast<std::uint8_t>(x64::id(Gp::r12)), false},
                                 {static_cast<std::uint8_t>(2 + (f & 7u)), static_cast<std::uint8_t>(x64::id(Gp::r13)), false}});
                }
            }
            b.return_via_x30();
            // Pad code so the batch fills multiple 2 MiB chunks and exposes a
            // non-current chunk for reclaim verification.
            for (std::size_t p = 0; p < 64 * 1024; ++p) b.as().db(0xcc);
            b.cover(pc, pc + 16);
            b.cover(pc + 16, pc + 20);
            return b.finish();
        });
    }

    const auto s0 = runtime_stats();
    std::uint32_t victim_chunk = ~0u;
    std::weak_ptr<const void> weak_owner;

    // Run installs and host-address checks on a short-lived thread so no arena
    // pointer lingers on the caller's stack during reclaim's conservative scan.
    std::thread producer([&] {
        std::vector<const void*> hosts(kRegions, nullptr);
        for (std::size_t i = 0; i < kRegions; ++i) {
            hosts[i] = rt::translate_and_install(code.at(i * 4));
            FX_REQUIRE(hosts[i] != nullptr);
        }
        // Pick a region in a full (non-current) chunk installed by this batch.
        const auto last_chunk = rt::arena_chunk_of(reinterpret_cast<std::uint64_t>(hosts.back()));
        std::size_t picked = 0;
        for (std::size_t i = kRegions; i-- > 0;) {
            const auto ch = rt::arena_chunk_of(reinterpret_cast<std::uint64_t>(hosts[i]));
            if (ch != last_chunk && ch < rt::kArenaChunks && !rt::arena_chunk(ch).cache_owners.empty()) {
                picked = i;
                victim_chunk = ch;
                break;
            }
        }
        FX_REQUIRE(victim_chunk < rt::kArenaChunks);
        const std::uint64_t sample_pc = code.at(picked * 4);
        const std::uint64_t sample_host = reinterpret_cast<std::uint64_t>(hosts[picked]);
        weak_owner = rt::arena_chunk(victim_chunk).cache_owners.back();
        FX_CHECK(!weak_owner.expired());

        // Verify all borrowed immutable queries match exact region data.
        std::vector<FaultSite> faults;
        FX_REQUIRE(rt::region_fault_sites(sample_host, faults));
        FX_REQUIRE(faults.size() == kFaultsPerRegion);
        const std::uint32_t first_fault_begin = faults.front().host_begin;
        const std::uint32_t last_fault_begin = faults.back().host_begin;
        FX_CHECK_EQ(faults.front().guest_pc, sample_pc);
        FX_CHECK_EQ(faults.back().guest_pc, sample_pc + ((kFaultsPerRegion - 1u) & 3u) * 4);

        rt::FaultInfo fi{};
        FX_REQUIRE(rt::find_fault_site(sample_host + last_fault_begin, fi));
        FX_CHECK_EQ(fi.site.guest_pc, faults.back().guest_pc);
        FX_CHECK_EQ(fi.pins.size(), 2u);
        FX_CHECK_EQ(fi.pins[0].guest, 19u);
        FX_CHECK_EQ(fi.pins[1].guest, 20u);
        FX_CHECK_EQ(fi.site.map, 1u);
        FX_REQUIRE(fi.map.size() == 2u);
        FX_CHECK_EQ(fi.map[0].host, static_cast<std::uint8_t>(x64::id(Gp::r12)));
        FX_CHECK_EQ(fi.map[1].host, static_cast<std::uint8_t>(x64::id(Gp::r13)));

        rt::RegionSample sample{};
        FX_REQUIRE(rt::sample_region(sample_host + last_fault_begin, sample));
        FX_CHECK_EQ(sample.guest_start, sample_pc);
        FX_CHECK_EQ(sample.guest_pc, faults.back().guest_pc);

        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        FX_REQUIRE(rt::region_guest_ranges(sample_host, ranges));
        FX_REQUIRE(ranges.size() == 2u);
        FX_CHECK_EQ(ranges[0].first, sample_pc);
        FX_CHECK_EQ(ranges[0].second, sample_pc + 16);
        FX_CHECK_EQ(ranges[1].first, sample_pc + 16);
        FX_CHECK_EQ(ranges[1].second, sample_pc + 20);

        const std::uint64_t args[] = {10};
        FX_CHECK_EQ(call_guest(sample_pc, args), 10u + picked + 1u);

        // Invalidate: dead region's borrowed fault sites stay valid until reclaim.
        invalidate_guest_code(code.base(), 0x4000);
        FX_CHECK(!weak_owner.expired());
        rt::FaultInfo dead_fi{};
        FX_REQUIRE(rt::find_fault_site(sample_host + first_fault_begin, dead_fi));
        FX_CHECK_EQ(dead_fi.site.guest_pc, sample_pc);
    });
    producer.join();

    // Copied immutable metadata for 64 regions * 256 faults would require > 500 KiB
    // across >= 9 64-KiB metadata blocks; borrowed metadata uses 80 B/region (~5 KiB)
    // across <= 3 chunks (at most 1 block per new chunk = <= 192 KiB).
    const auto s1 = runtime_stats();
    FX_CHECK_EQ(s1.translations - s0.translations, 0u);
    FX_CHECK(s1.cache_hits - s0.cache_hits >= kRegions);
    FX_CHECK(s1.arena_metadata - s0.arena_metadata <= 3u * 64u * 1024u);

    // Reclaim frees the dead non-current chunk and releases its cache owner.
    rt::ReclaimResult rr{};
    FX_REQUIRE(rt::reclaim_run(false, &rr));
    FX_CHECK(rr.scanned);
    FX_CHECK(rt::arena_chunk(victim_chunk).state == rt::ChunkState::free);
    FX_CHECK(rt::arena_chunk(victim_chunk).cache_owners.empty());
    FX_CHECK(weak_owner.expired());

    for (std::size_t i = 0; i < kRegions; ++i) set_cached_region(code.at(i * 4), nullptr);
}

FX_TEST(mapped_cached_region_unsorted_faults_falls_back_to_owned_sorted_meta) {
    init();
    GuestCode code({});
    const auto pc = code.at(0);
    std::uint32_t f0_begin = 0, f1_begin = 0;
    set_cached_region(pc, [&](std::uint64_t) {
        RegionBuilder b(pc);
        b.entry(pc);
        const auto a0 = b.as().size();
        b.as().nop();
        const auto a1 = b.as().size();
        const auto b0 = b.as().size();
        b.as().nop();
        const auto b1 = b.as().size();
        f0_begin = static_cast<std::uint32_t>(a0);
        f1_begin = static_cast<std::uint32_t>(b0);
        // Deliberately push fault sites in reverse host_begin order.
        b.fault_site(b0, b1, pc + 4);
        b.fault_site(a0, a1, pc);
        b.return_via_x30();
        b.cover(pc, pc + 8);
        return b.finish();
    });
    const void* host = rt::translate_and_install(pc);
    set_cached_region(pc, nullptr);
    FX_REQUIRE(host != nullptr);
    const auto host_addr = reinterpret_cast<std::uint64_t>(host);
    std::vector<FaultSite> faults;
    FX_REQUIRE(rt::region_fault_sites(host_addr, faults));
    FX_REQUIRE(faults.size() == 2u);
    FX_CHECK(faults[0].host_begin < faults[1].host_begin);
    rt::FaultInfo fi0{}, fi1{};
    FX_REQUIRE(rt::find_fault_site(host_addr + f0_begin, fi0));
    FX_REQUIRE(rt::find_fault_site(host_addr + f1_begin, fi1));
    FX_CHECK_EQ(fi0.site.guest_pc, pc);
    FX_CHECK_EQ(fi1.site.guest_pc, pc + 4);
    invalidate_guest_code(code.base(), 0x4000);
}

// Warm/idle exit preparation must complete without stalling, remain idempotent,
// and keep translated regions and guest execution intact for DLL_PROCESS_DETACH.
FX_TEST(process_exit_warm_idle_prepare_is_fast_and_preserves_detach) {
    init();
    LinkedPair p;
    const std::uint64_t args[] = {5};
    FX_CHECK_EQ(call_guest(p.pa, args), 16u);
    const int stores_before = g_cache_stores.load();
    const double t0 = now_ns();
    runtime_prepare_exit();
    runtime_prepare_exit();   // idempotent when already stopped
    const double elapsed_ms = (now_ns() - t0) / 1e6;
    FX_CHECK(elapsed_ms < 50.0);
    FX_CHECK(runtime_exit_safe());
    FX_CHECK(rt::region_locks_free());
    // Cached/installed entries stay runnable for guest DLL_PROCESS_DETACH with zero new stores.
    FX_CHECK(rt::find_entry(p.pa) != nullptr);
    FX_CHECK_EQ(call_guest(p.pa, args), 16u);
    FX_CHECK_EQ(g_cache_stores.load(), stores_before);
}
