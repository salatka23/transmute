#include "win64/engine.hpp"
#include "win64/jit/cache.hpp"
#include "win64/jit/chain.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

using namespace transmute::win64;

namespace {

constexpr Va code=0x20000, other=code+page_size, data=0x40000, boundary=0x700000000000ull;
constexpr unsigned rw=Read|Write, rx=Read|Execute;

void check(bool valid,const char* what) {
    if (!valid) throw std::runtime_error(what);
}

void put(Memory& m, Va at, std::initializer_list<std::uint8_t> bytes) {
    m.write(at,bytes.begin(),bytes.size());
}

Cpu start() {
    Cpu c;
    c.rip=code;
    c.gpr[Rax]=0x7ffffffcu;
    c.gpr[Rcx]=data+1;
    c.gpr[Rdx]=data+10;
    return c;
}

void setup(Memory& m) {
    m.map(code,page_size,rw);
    m.map(data,page_size,rw);
    // mov [rcx],eax / add eax,1 / jmp B
    put(m,code,{0x89,0x01,0x83,0xc0,1,0xeb,9});
    // mov ebx,[rcx] / add [rdx],ebx / jmp A
    put(m,code+16,{0x8b,0x19,0x01,0x1a,0xeb,0xea});
    m.protect(code,page_size,rx);
}

// Exact dispatch bounds, including the first block when either override
// is zero. By default only the instructions count.
Va extent(const Memory& m, Va budget, Va length) {
    if (budget < length) return budget;
    if (!m.flat().base) return std::min<Va>(budget/length,32)*length;
    const char* limit = std::getenv("TRANSMUTE_CHAIN_LIMIT");
    const char* hops = std::getenv("TRANSMUTE_CHAIN_HOPS");
    const auto grant = limit ? std::min<Va>(std::strtoull(limit,nullptr,0),jit::regs::max_chain_blocks)
                             : jit::regs::max_chain_blocks;
    const auto count = hops ? std::strtoull(hops,nullptr,0) : UINT64_MAX;
    return std::max<Va>(1,std::min<Va>(std::min(budget,grant)/length,count))*length;
}

void bounds() {
    // At one instruction per block, refusing the next entry must not
    // overflow x28's block counter, with and without a guard in the loop.
    for (const bool guarded : {false,true}) {
        Memory m;
        m.map(code,page_size,rw,guarded ? MappingOrigin::GuestAllocation : MappingOrigin::Internal);
        put(m,code,{0xeb,0xfe});
        m.protect(code,page_size,rx);
        Engine jit(m,Mode::Jit);
        auto c=start();
        constexpr auto budget = jit::regs::max_chain_blocks + 1;
        jit.step(c,budget,boundary);
        const auto& s=jit.counters();
        check(c.rip==code && s.jit_instructions==extent(m,budget,1) &&
              s.jit_blocks==s.jit_instructions && s.native_links+1==s.jit_blocks,
              "one-instruction chain overflow or wrong limit");
    }
}

// A loop in generated code and one in an image run to their end in one grant,
// far past the 16384 blocks and the 524288 instructions that used to end one.
void long_loops() {
    for (const bool guarded : {false,true}) {
        Memory m;
        m.map(code,page_size,rw,guarded ? MappingOrigin::GuestAllocation : MappingOrigin::Internal);
        // code: add rax,rcx / dec ecx / jmp code+16
        put(m,code,{0x48,0x01,0xc8,0xff,0xc9,0xeb,9});
        // code+16: test ecx,ecx / jnz code, then code+20: jmp rdx
        put(m,code+16,{0x85,0xc9,0x75,0xec,0xff,0xe2});
        m.protect(code,page_size,rx);
        const auto previous = profiler.enabled;
        profiler.enabled = true;
        Engine jit(m,Mode::Jit);
        profiler.enabled = previous;
        constexpr Va turns = 150000, budget = 5*turns+1;
        static_assert(budget > 524288 && budget < jit::regs::max_chain_blocks);
        if (extent(m,budget,1) != budget) return;
        const auto& s = jit.counters();
        // The first turn translates both blocks.
        for (Va count : {Va{1},turns}) {
            auto c = start();
            c.gpr[Rax] = 0;
            c.gpr[Rcx] = count;
            c.gpr[Rdx] = boundary;
            const auto hops = s.exit_hops, out = s.exit_budget, blocks = s.jit_blocks;
            unsigned steps = 0;
            for (; c.rip != boundary; ++steps) jit.step(c,budget,boundary);
            check(c.gpr[Rax]==count*(count+1)/2,"result of a long loop");
            check(s.exit_hops==hops && s.exit_budget==out && (count==1 || (steps==1 && s.jit_blocks-blocks>=turns)),
                  "a long loop came back to C++");
        }
    }
}

// Plain DEC/JNZ may use a standalone loop with no fast_offset, which C++
// enters, or a linked self edge. Ordered accesses always have the edge, with
// a local hop counter.
void image_loops() {
    Memory m;
    m.map(code,page_size,rw);
    put(m,code,{0xeb,0x3e});               // jmp code+64
    put(m,code+64,{0xff,0xc9,0x75,0xfc}); // dec ecx / jnz code+64
    m.protect(code,page_size,rx);
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    const auto& s = jit.counters();
    Cpu c;
    if (!m.ordered() && extent(m,6,1) == 6) {
        c.rip = code+64;
        c.gpr[Rcx] = 1;
        jit.step(c,2,boundary);
        c.rip = code;
        c.gpr[Rcx] = 2;
        jit.step(c,5,boundary);
        check(c.rip == code+68 && !c.gpr[Rcx] && (s.exit_loop == 1 || s.native_links) && !s.exit_stale_rev &&
              s.jit_instructions == 7,"image loop reported as stale or lost its grant");
    }
    m.order_accesses();
    if (!m.ordered() || extent(m,100000,2) != 100000) return;
    c.rip = code+64;
    c.gpr[Rcx] = 50000;
    const auto before = s.jit_instructions;
    jit.step(c,100000,boundary);
    check(c.rip == code+68 && !c.gpr[Rcx] && s.jit_instructions == before+100000 &&
          !s.exit_stale_rev,"image self loop stopped at the mutable-code hop limit");
}

// Fill each record with unreachable NOPs so a small image crosses an
// arena boundary. The first and last JMPs target each other.
void multi_slab() {
    constexpr unsigned records = 130;
    constexpr Va last = code + (records-1)*8;
    Memory m;
    m.map(code,page_size,rw);
    for (Va at=code; at<=last; at+=8) {
        put(m,at,{0xe9});
        m.write(at+1,static_cast<std::uint32_t>((at==code ? last : code) - (at+5)));
    }
    m.protect(code,page_size,rx);
    struct Image final : jit::CodeCache {
        Memory& memory;
        std::vector<jit::CachedBlock> storage;
        explicit Image(Memory& m) : memory(m) {}
        const jit::CachedBlock* lookup(Va) const override { return nullptr; }
        bool remember(Va,unsigned,std::span<const std::uint8_t>,std::span<const std::uint32_t>) override {
            return false;
        }
        void preload(Va pc,bool ordered,const Visitor& visit) override {
            const auto guard = !ordered && memory.guard_window_enabled() &&
                memory.guard_contains(0,(Va{1} << jit::guard_bits) + page_size) ? jit::Guard::On : jit::Guard::Off;
            for (Va at=pc; at<=last; at+=8) {
                const auto d = decode(memory,at);
                auto words = jit::lower({&d,1},true,ordered,false,guard);
                const auto end = 1 + jit::linked_block(words).code.size();
                words.insert(words.begin()+end,16384,0xd503201fu);
                std::vector<std::uint8_t> bytes(5);
                memory.fetch(at,bytes.data(),bytes.size());
                storage.push_back({1,std::move(bytes),std::move(words),true});
                if (!visit(at,jit::CachedBlockView::of(storage.back()))) break;
            }
        }
    } image(m);
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    jit.attach(image);
    auto c=start();
    jit.step(c,8,boundary);
    const auto& s=jit.counters();
    const auto n=extent(m,8,1);
    check(s.persistent_hits==records && s.code_bytes>8*1024*1024 && s.arena_publishes==2 &&
          !s.slab_recycles && !s.translations && !s.exit_untranslated &&
          s.jit_blocks==n && s.native_links+1==n && c.rip==(n%2 ? last : code),"multi-slab preload");
    // Force the broad revision to advance while the image remains current.
    // In checked mode both cross-slab branches enter through guards.
    m.map(data,page_size,rw|Execute,MappingOrigin::GuestAllocation);
    (void)m.code_page(data);
    m.write<std::uint8_t>(data,0x90);
    c=start();
    jit.step(c,8,boundary);
    check(!s.exit_stale_rev && s.jit_blocks==2*n && s.native_links+2==s.jit_blocks &&
          c.rip==(n%2 ? last : code),"unrelated guest write invalidated prelinked image");
}

// Two indirect destinations share a set. Enter each through a third PC
// so the C++ dispatcher's own cache cannot hide a native miss.
void associative_links() {
    constexpr Va second = code + 8*page_size + 16;
    static_assert(jit::link_index(code) == jit::link_index(second));
    static_assert(jit::link_index(other) != jit::link_index(code));
    Memory m;
    m.map(code,9*page_size,rw);
    put(m,code,{0xb8,7,0,0,0,0xff,0xe1});    // mov eax,7 / jmp rcx
    put(m,second,{0xb8,42,0,0,0,0xff,0xe1}); // mov eax,42 / jmp rcx
    put(m,other,{0xff,0xe2});                 // jmp rdx
    m.protect(code,9*page_size,rx);
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    auto c = start();
    c.gpr[Rcx] = boundary;
    for (Va pc : {code,second}) {
        c.rip = pc;
        jit.step(c,2,boundary);
    }
    if (extent(m,4,1) < 3) return;
    const auto& s = jit.counters();
    for (Va pc : {code,second}) {
        c.rip = other;
        c.gpr[Rdx] = pc;
        const auto before = s.native_links;
        jit.step(c,4,boundary);
        check(c.rip == boundary && c.gpr[Rax] == (pc == code ? 7u : 42u) &&
              s.native_links == before+1 && !s.exit_slot_conflict,"two-way indirect link");
    }
    // The last hit promoted second. A stale copy of code in way one must
    // not let the jump run the old MOV before C++ can retranslate it.
    m.protect(code,page_size,rw);
    m.write<std::uint8_t>(code+1,19);
    m.protect(code,page_size,rx);
    c.rip = other;
    c.gpr[Rdx] = code;
    jit.step(c,4,boundary);
    check(c.rip == code && c.gpr[Rax] == 42,"stale second-way link");
    jit.step(c,2,boundary);
    check(c.rip == boundary && c.gpr[Rax] == 19 && s.invalidations == 1,"second-way retranslation");
}

// As many destinations as a set has ways, and then one more. Each is the only
// block on its page.
void crowded_set() {
    constexpr std::size_t ways = 2 + jit::spill_ways;
    constexpr Va base = 0x200000;
    std::vector<Va> targets;
    for (Va at = base; targets.size() <= ways; ++at)
        if (jit::link_index(at) == jit::link_index(base)) targets.push_back(at);
    Memory m;
    m.map(code,page_size,rw);
    put(m,code,{0xff,0xe2}); // jmp rdx
    m.protect(code,page_size,rx);
    const auto set_result = [&](std::size_t i,std::uint8_t value) {
        const auto page = targets[i] & ~(page_size-1);
        m.protect(page,page_size,rw);
        put(m,targets[i],{0xb8,value,0,0,0,0xff,0xe1}); // mov eax,value / jmp rcx
        m.protect(page,page_size,rx);
    };
    for (std::size_t i = 0; i < targets.size(); ++i) {
        m.map(targets[i] & ~(page_size-1),page_size,rw);
        set_result(i,static_cast<std::uint8_t>(i+1));
    }
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    if (extent(m,4,1) < 3) return;
    const auto& s = jit.counters();
    auto c = start();
    c.gpr[Rcx] = boundary;
    const auto jump = [&](std::size_t i) {
        c.rip = code;
        c.gpr[Rdx] = targets[i];
        jit.step(c,4,boundary);
    };
    const auto enter = [&](std::size_t i) {
        c.rip = targets[i];
        jit.step(c,2,boundary);
    };
    for (std::size_t i = 0; i < ways; ++i) enter(i);
    for (std::size_t n = 0; n < 5*ways; ++n) {
        const auto i = n*n % ways;
        const auto before = s.native_links;
        jump(i);
        check(c.rip==boundary && c.gpr[Rax]==i+1 && s.native_links==before+1 && !s.exit_slot_conflict,
              "destination left a set with room for it");
    }
    // Whichever way a stale block is in, it leaves without the others.
    for (std::size_t i = 0; i < ways; ++i) {
        set_result(i,static_cast<std::uint8_t>(i+101));
        const auto before = s.native_links;
        c.gpr[Rax] = 0;
        jump(i);
        check(c.rip==targets[i] && !c.gpr[Rax],"stale block in a crowded set");
        for (std::size_t n = 0; n < ways; ++n) if (n != i) {
            jump(n);
            check(c.rip==boundary && c.gpr[Rax]==n+(n<i ? 101 : 1),"neighbor of a stale block");
        }
        check(s.native_links==before+ways-1 && s.invalidations==i,"stale block took others along");
        enter(i);
        check(c.rip==boundary && c.gpr[Rax]==i+101 && s.invalidations==i+1,"crowded retranslation");
    }
    check(!s.exit_slot_conflict,"stale blocks left gaps in a set");
    enter(ways);
    for (std::size_t n = 0; n < 3*targets.size(); ++n) {
        const auto i = n % targets.size();
        jump(i);
        if (c.rip != boundary) enter(i);
        check(c.rip==boundary && c.gpr[Rax]==i+(i<ways ? 101 : 1),"overfull set");
    }
    check(s.exit_slot_conflict>=3,"overfull set without a conflict");
}

// Many branches to one block, in groups with other code between them. Changing
// the block restores them all at once, and its next translation links them.
void patched_branches() {
    constexpr unsigned callers = 200, stride = 256;
    constexpr Va target = code + 16*page_size;
    static_assert(callers*stride <= target-code);
    Memory m;
    m.map(code,target-code+page_size,rw);
    for (unsigned i = 0; i < callers; ++i) {
        // Some have 60 times pmovmskb eax,xmm0 first.
        const unsigned filler = i % 7 ? 0 : 60;
        Va at = code + i*stride;
        for (unsigned n = 0; n < filler; ++n, at += 4) put(m,at,{0x66,0x0f,0xd7,0xc0});
        put(m,at,{0xe9});
        m.write(at+1,static_cast<std::uint32_t>(target-(at+5)));
    }
    m.protect(code,target-code,rx);
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    if (extent(m,128,61) < 122) return;
    const auto& s = jit.counters();
    for (unsigned round = 1; round <= 3; ++round) {
        m.protect(target,page_size,rw);
        put(m,target,{0xbb,static_cast<std::uint8_t>(round),0,0,0,0xff,0xe2}); // mov ebx,round / jmp rdx
        m.protect(target,page_size,rx);
        const auto links = s.native_links, publishes = s.arena_publishes, translations = s.translations;
        for (unsigned i = 0; i < callers; ++i) {
            auto c = start();
            c.rip = code + i*stride;
            c.gpr[Rbx] = 0;
            c.gpr[Rdx] = boundary;
            jit.step(c,128,boundary);
            if (c.rip == target) {
                check(!i && !c.gpr[Rbx],"branch to a block that is gone");
                jit.step(c,128,boundary);
            }
            check(c.rip==boundary && c.gpr[Rbx]==round,"branch to an old translation");
        }
        const unsigned fresh = round == 1 ? callers+1 : 1;
        check(s.translations==translations+fresh && s.arena_publishes==publishes+fresh &&
              s.native_links>=links+callers-1,"branches were not linked with their target");
    }
}

void services() {
    Memory m;
    m.map(code,page_size,rw);
    m.map(data,page_size,rw);
    // add rax,1 / call rdi / jmp back to the add
    put(m,code,{0x48,0x83,0xc0,1,0xff,0xd7,0xeb,0xf8});
    m.protect(code,page_size,rx);
    Engine jit(m,Mode::Jit);
    auto initial=start();
    for (unsigned i=0;i<16;++i) initial.gpr[i]=0x1234567800000000ull+i;
    initial.gpr[Rax]=0x7fffffffffffffffull;
    initial.gpr[Rdi]=boundary;
    initial.gpr[Rsp]=data+512;
    auto c=initial;
    jit.step(c,2,boundary);
    check(c.rip==boundary,"null service dispatch");
    c=initial;
    c.rip=code+6;
    jit.step(c,1,boundary);
    Va calls=0;
    constexpr Va handled=10000;
    jit.bind_services([&](Cpu& cpu,Va pc) {
        check(pc==boundary && cpu.rip==pc && cpu.rflags==0x896,"service PC or pending flags");
        for (unsigned i=0;i<16;++i) {
            const auto expected = initial.gpr[i] + (i==Rax) - (i==Rsp ? 8 : 0);
            check(cpu.gpr[i]==expected,"service register spill");
        }
        const auto next=m.read<Va>(cpu.gpr[Rsp]);
        check(next==code+6,"service return address");
        if (++calls>handled) return false;
        cpu.gpr[Rsp]+=8;
        cpu.gpr[Rax]=initial.gpr[Rax];
        cpu.rip=next;
        return true;
    });
    c=initial;
    jit.step(c,2,boundary);
    check(!calls && c.rip==boundary,"service exceeded instruction budget");
    if (!m.flat().base || std::getenv("TRANSMUTE_CHAIN_HOPS") || std::getenv("TRANSMUTE_CHAIN_LIMIT")) return;
    c=initial;
    const auto before=jit.counters();
    jit.step(c,100000,boundary);
    const auto& s=jit.counters();
    check(calls==handled+1 && c.rip==boundary && c.gpr[Rsp]==initial.gpr[Rsp]-8 &&
          c.gpr[Rax]==initial.gpr[Rax]+1 && c.rflags==0x896 &&
          s.jit_instructions-before.jit_instructions==3*handled+2 &&
          s.native_links-before.native_links==2*handled,"service chain or decline");
    // An image change during a leaf must yield before any cached successor.
    jit.bind_services([&](Cpu& cpu,Va) {
        cpu.rip=m.read<Va>(cpu.gpr[Rsp]);
        cpu.gpr[Rsp]+=8;
        m.flush(code,page_size);
        return true;
    });
    c=initial;
    jit.step(c,10,boundary);
    check(c.rip==code+6 && c.gpr[Rsp]==initial.gpr[Rsp],"service resumed into stale image");
    jit.bind_services([](Cpu&,Va) -> bool { throw MemoryFault(data,Read); });
    c=initial;
    try { jit.step(c,10,boundary); }
    catch (const Engine::ServiceFailure& failure) {
        try { std::rethrow_exception(failure.error); }
        catch (const MemoryFault& fault) {
            check(c.rip==boundary && fault.address==data,"deferred service fault");
            return;
        }
    }
    throw std::runtime_error("missing service fault");
}

void exercise() {
    Memory m, oracle;
    setup(m);
    setup(oracle);
    Engine jit(m,Mode::Jit), interp(oracle,Mode::Interpreter);
    auto c=start();
    jit.step(c,6);
    check(c.rip==code+16 && m.read<unsigned>(data+1)==0x7ffffffcu,"default step crossed a block");
    jit.step(c,6);
    check(c.rip==code && m.read<unsigned>(data+10)==0x7ffffffcu,"initial arithmetic");
    for (Va limit=1;limit<=110;++limit) {
        c=start();
        auto expected=c;
        for (auto* vm : {&m,&oracle}) {
            vm->write(data+1,0u);
            vm->write(data+10,1u);
        }
        const auto before=jit.counters().jit_instructions;
        jit.step(c,limit,boundary);
        const auto count=jit.counters().jit_instructions-before;
        // A successor that does not fit remains for a later prefix decode.
        const auto want=extent(m,limit,3);
        check(count==want,"wrong chain extent or budget");
        for (Va i=0;i<count;++i) interp.step(expected,1);
        check(c.rip==expected.rip && c.rflags==expected.rflags &&
              std::equal(std::begin(c.gpr),std::end(c.gpr),std::begin(expected.gpr)) &&
              m.read<unsigned>(data+1)==oracle.read<unsigned>(data+1) &&
              m.read<unsigned>(data+10)==oracle.read<unsigned>(data+10),"linked state differs from x64 oracle");
    }
    c=start();
    jit.step(c,300,code+16);
    check(c.rip==code+16,"entered a service address");
    c=start();
    c.gpr[Rdx]=data+page_size-1;
    m.write<std::uint8_t>(data+page_size-1,0xab);
    bool faulted=false;
    const auto before=jit.counters().jit_instructions;
    try {
        jit.step(c,20,boundary);
        if (extent(m,20,3)==3) jit.step(c,17,boundary);
    }
    catch (const MemoryFault& fault) {
        faulted=fault.access==Write && fault.address==data+page_size;
    }
    check(faulted && c.rip==code+18 && jit.counters().jit_instructions==before+4 &&
          m.read<std::uint8_t>(data+page_size-1)==0xab,"imprecise linked RMW");
    // A throwing path cannot keep the VM lock past the exception.
    m.map(data+page_size,page_size,rw);
    jit.step(c,1);
    check(m.read<unsigned>(data+page_size-1)==0x800000a7u,"fault retry");
    check(!jit.counters().interpreted && !jit.counters().fallback,"unexpected fallback");
}

void patch() {
    Memory m;
    Engine jit(m,Mode::Jit);
    m.map(code,page_size,rw);
    m.map(other,page_size,rw|Execute);
    // mov byte [rcx],42 / jmp rdx, then mov eax,7 / jmp rbx
    put(m,code,{0xc6,1,42,0xff,0xe2});
    put(m,other,{0xb8,7,0,0,0,0xff,0xe3});
    m.protect(code,page_size,rx);
    Cpu c=start();
    c.rip=other;
    c.gpr[Rbx]=code;
    c.gpr[Rcx]=other+1;
    c.gpr[Rdx]=other;
    jit.step(c,2);
    check(c.gpr[Rax]==7 && c.rip==code,"warm patch target");
    jit.step(c,5,boundary);
    check(c.rip==other && c.gpr[Rax]==7,"chained to stale code");
    jit.step(c,2);
    check(c.rip==code && c.gpr[Rax]==42 && jit.counters().invalidations==1,"did not observe patch");
}

void atomic_and_trace() {
    Memory m;
    m.map(code,page_size,rw);
    m.map(data,page_size,rw);
    // mov [rcx],eax / lock inc dword [rcx] / popfq
    put(m,code,{0x89,1,0xf0,0xff,1,0x9d,0x31,0xc0,0xeb,0});
    m.protect(code,page_size,rx);
    Engine jit(m,Mode::Jit);
    Cpu c=start();
    c.rip=code+6;
    jit.step(c,2);
    c=start();
    c.gpr[Rsp]=data+128;
    m.write(data+128,Va{0x102});
    jit.step(c,10,boundary);
    check(c.rip==code+6 && (c.rflags&0x100) && c.gpr[Rax]==0x7ffffffcu &&
          m.read<unsigned>(data+1)==0x7ffffffdu,"crossed POPF trace boundary or lost locked update");
    check(!jit.counters().fallback,"atomic fallback");
}
}

int main() try {
    const auto begin=std::chrono::steady_clock::now();
    bounds();
    long_loops();
    image_loops();
    multi_slab();
    associative_links();
    crowded_set();
    patched_branches();
    services();
    exercise();
    patch();
    atomic_and_trace();
    std::printf("linked budgets=110 plus service, trace, atomic, precise fault and SMC checks %.3f ms\n",
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"chaining: %s\n",e.what());
    return 1;
}
