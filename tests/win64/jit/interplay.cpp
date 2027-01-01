// Random programs whose functions live in image pages and in private guest
// allocations and call each other. The JIT runs them in lockstep with the
// interpreter while the test switches the memory to ordered accesses, patches
// code, takes faults and unwinds from them. Several threads may share the code.
#include "win64/engine.hpp"
#include "win64/jit/block.hpp"
#include "win64/jit/cache.hpp"
#include "win64/jit/chain.hpp"
#include "win64/x64/x64.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace transmute::win64;

namespace {

constexpr Va image = 0x200000, guest = 0x300000, service = 0x700000000000ull;
constexpr Va data = 0x100000, data_size = 4 * page_size, stack_size = 2 * page_size, thread_stride = 0x10000;
constexpr Va bad_read = 0x600000, bad_write = image;
constexpr Va slot = 1024;
constexpr unsigned code_pages = 6, functions = 2 * code_pages * page_size / slot;
constexpr unsigned rw = Read | Write, rx = Read | Execute;

using Random = std::mt19937_64;

[[noreturn]] void fail(const std::string& why) { throw std::runtime_error(why); }

struct Function {
    Va at{};
    std::vector<std::uint8_t> bytes;
};

// The functions of a program, in an order in which each only calls later ones.
struct Program {
    std::array<Function,functions> all;
    struct Immediate { Va at; std::uint8_t value; };
    std::vector<Immediate> immediates; // of one byte, which may change at any time
    bool shared{}; // Several threads run it, so stores to code change nothing.

    static bool in_guest(Va at) { return at >= guest; }
};

class Writer {
    Random& random_;
    Program& program_;
    Function& f_;
    unsigned index_;
    unsigned counter_; // register of the loops in this function

    unsigned pick(unsigned n) { return static_cast<unsigned>(random_() % n); }
    void put(std::initializer_list<unsigned> bytes) {
        for (auto b : bytes) f_.bytes.push_back(static_cast<std::uint8_t>(b));
    }
    template<class T> void put_value(T value) {
        const auto at = f_.bytes.size();
        f_.bytes.resize(at + sizeof value);
        std::memcpy(f_.bytes.data() + at, &value, sizeof value);
    }
    Va here() const { return f_.at + f_.bytes.size(); }
    void immediate() {
        const auto value = static_cast<std::uint8_t>(pick(128));
        program_.immediates.push_back({here(),value});
        put({value});
    }

    // RBX has the data and RSP the stack. RBP and R12 count loops, and R14
    // indexes memory.
    unsigned any() {
        static constexpr unsigned all[]{Rax,Rcx,Rdx,Rsi,Rdi,R8,R9,R10,R11,R13,R15};
        return all[pick(std::size(all))];
    }
    void rex(bool wide, unsigned reg, unsigned rm, bool force = false, unsigned index = 0) {
        const unsigned b = 0x40 | (wide ? 8 : 0) | (reg >> 3 << 2) | (index >> 3 << 1) | (rm >> 3);
        if (b != 0x40 || force) put({b});
    }
    void modrm(unsigned reg, unsigned rm) { put({0xc0 | (reg & 7) << 3 | (rm & 7)}); }
    // [rbx+disp], [rbx+r14+disp] or [rsp+disp]
    void memory(unsigned reg, unsigned kind, unsigned align) {
        const auto disp = pick(64) * align + (align == 1 ? pick(3) : 0);
        if (kind == 0) put({0x83 | (reg & 7) << 3});
        else if (kind == 1) put({0x84 | (reg & 7) << 3, 0x33});
        else put({0x84 | (reg & 7) << 3, 0x24});
        put_value<std::uint32_t>(kind == 2 ? disp % 24 : disp);
    }

    void integer() {
        const unsigned width = pick(4), dst = any(), src = any(); // 8, 16, 32 and 64 bits
        const bool wide = width == 3;
        const auto prefix = [&] { if (width == 1) put({0x66}); };
        static constexpr unsigned alu[]{0x00,0x08,0x10,0x18,0x20,0x28,0x30,0x38,0x84,0x88};
        const unsigned kind = pick(3);
        switch (pick(22)) {
        case 0: case 1: case 2:
            prefix(); rex(wide,src,dst,width == 0); put({alu[pick(std::size(alu))] + (width != 0)}); modrm(src,dst); break;
        case 3: case 4:
            prefix(); rex(wide,0,dst,width == 0); put({width ? 0x83u : 0x80u}); modrm(pick(8),dst); immediate(); break;
        case 5:
            prefix(); rex(wide,0,dst,width == 0); put({width ? 0xffu : 0xfeu}); modrm(pick(2),dst); break;
        case 6:
            prefix(); rex(wide,0,dst,width == 0); put({width ? 0xc1u : 0xc0u}); modrm(4 + pick(4),dst); put({pick(66)}); break;
        case 7:
            rex(false,0,dst,true); put({0x0f,0x90 + pick(16)}); modrm(0,dst); break;
        case 8:
            rex(wide,dst,src); put({0x0f,0x40 + pick(16)}); modrm(dst,src); break;
        case 9:
            rex(wide,dst,src); put({0x0f,0xaf}); modrm(dst,src); break;
        case 10:
            rex(wide,dst,src,true); put({0x0f,pick(2) ? 0xbeu : 0xb6u}); modrm(dst,src); break;
        case 11: case 12: case 13: // load, or load and compute
            prefix(); rex(wide,dst,kind == 0 ? Rbx : 0,width == 0,kind == 1 ? R14 : 0);
            put({(pick(2) ? 0x8a : alu[pick(9)] | 2) + (width != 0)}); memory(dst,kind,pick(2) ? 8 : 1); break;
        case 14: case 15: case 16: // store, or update
            prefix(); rex(wide,src,kind == 0 ? Rbx : 0,width == 0,kind == 1 ? R14 : 0);
            put({(pick(2) ? 0x88 : alu[pick(8)]) + (width != 0)}); memory(src,kind,pick(2) ? 8 : 1); break;
        case 17: // the next index
            rex(false,R14,src); put({0x89}); modrm(src,R14);
            rex(false,0,R14); put({0x81}); modrm(4,R14); put_value<std::uint32_t>(0xfff); break;
        case 18:
            rex(wide,dst,src); put({0x8d,0x84 | (dst & 7) << 3,0x08 | (src & 7)}); put_value<std::uint32_t>(pick(5000)); break;
        case 19:
            rex(true,0,dst); put({0x0f,0xba}); modrm(4 + pick(4),dst); put({pick(64)}); break;
        case 20:
            rex(wide,0,dst); put({0xf7}); modrm(2 + pick(2),dst); break;
        default:
            if (pick(2)) { put({pick(2) ? 0xf9u : 0xf8u}); break; }
            rex(wide,0,dst); put({0xf7}); modrm(pick(4) ? 4 : 5,dst); break; // MUL and IMUL
        }
    }
    void vector() {
        const unsigned dst = pick(16), src = pick(16), kind = pick(3);
        const auto rr = [&](unsigned prefix, unsigned op) {
            if (prefix) put({prefix});
            rex(false,dst,src); put({0x0f,op}); modrm(dst,src);
        };
        switch (pick(14)) {
        case 0: case 1: { // MOVUPS
            rex(false,dst,0,false,kind == 1 ? R14 : 0); put({0x0f,0x10 + pick(2)}); memory(dst,kind,pick(2) ? 16 : 1); break;
        }
        case 2: // MOVSD or MOVSS
            put({pick(2) ? 0xf2u : 0xf3u}); rex(false,dst,0,false,kind == 1 ? R14 : 0);
            put({0x0f,0x10 + pick(2)}); memory(dst,kind,8); break;
        case 3: rr(0x66,0xef); break;                       // PXOR
        case 4: rr(0x66,0xfe); break;                       // PADDD
        case 5: rr(0x66,0x74 + pick(3)); break;             // PCMPEQ
        case 6: rr(0x66,0x70); put({pick(256)}); break;     // PSHUFD
        case 7: {                                           // CVTSI2SD
            const unsigned r = any();
            put({0xf2}); rex(false,dst,r); put({0x0f,0x2a}); modrm(dst,r); break;
        }
        case 8: case 9: case 10: {
            static constexpr unsigned ops[]{0x58,0x59,0x5c,0x5e,0x5d,0x5f};
            static constexpr unsigned prefixes[]{0,0x66,0xf2,0xf3};
            const unsigned prefix = pick(4), op = ops[pick(6)];
            if (pick(2)) { rr(prefixes[prefix],op); break; }
            const unsigned from = prefix < 2 ? 0 : kind; // a packed operand must be aligned
            if (prefix) put({prefixes[prefix]});
            rex(false,dst,0,false,from == 1 ? R14 : 0); put({0x0f,op}); memory(dst,from,prefix < 2 ? 16 : pick(2) ? 8 : 1); break;
        }
        case 11: rr(pick(2) ? 0x66 : 0,0x2e); break;        // UCOMIS
        case 12: {                                          // PMOVMSKB
            const unsigned r = any();
            put({0x66}); rex(false,r,src); put({0x0f,0xd7}); modrm(r,src); break;
        }
        default: rr(0,0x28); break;                         // MOVAPS
        }
    }
    // LEA RDI and RSI into the data, a short count and a string instruction.
    void string() {
        for (const unsigned r : {Rdi,Rsi}) {
            put({0x48,0x8d,0x83 | r << 3});
            put_value<std::uint32_t>(pick(2) ? pick(256) : page_size - pick(40));
        }
        put({0xb9});
        put_value<std::uint32_t>(pick(8) ? pick(60) : pick(1500));
        const bool backwards = !pick(6);
        if (backwards) put({0xfd});
        put({pick(3) ? 0xf3u : 0xf2u});
        const unsigned width = pick(3);
        if (width == 1) put({0x66});
        if (width == 2 && pick(2)) put({0x48});
        static constexpr unsigned ops[]{0xa4,0xa4,0xa4,0xaa,0xaa,0xaa,0xa6,0xae,0xac};
        put({ops[pick(std::size(ops))] + (width != 0)});
        if (backwards) put({0xfc});
    }
    void call() {
        if (index_ + 1 >= functions) return integer();
        const auto& target = program_.all[index_ + 1 + pick(std::min(functions - index_ - 1,9u))];
        const auto direct = [&](unsigned op) {
            put({op});
            put_value(static_cast<std::int32_t>(target.at - (here() + 4)));
        };
        switch (pick(4)) {
        case 0: { // MOV R11,imm64 / CALL R11
            put({0x49,0xbb});
            put_value(target.at);
            put({0x41,0xff,0xd3});
            break;
        }
        default: direct(0xe8); break;
        }
        put({0x90,0x90}); // see leave()
    }
    void call_service() {
        put({0x49,0xbb});
        put_value(service + 16 * pick(4));
        put({0x41,0xff,0xd3,0x90,0x90});
    }
    void fault() {
        const bool store = pick(2);
        put({0x49,0xbb}); // MOV R11,imm64
        put_value(store ? bad_write + pick(2048) : bad_read + pick(64));
        put({0x45,store ? 0x89u : 0x8bu,0x2b}); // MOV [R11],R13D or back, three bytes
    }
    void store_code() {
        if (program_.immediates.empty()) return integer();
        const auto [at,value] = program_.immediates[pick(static_cast<unsigned>(program_.immediates.size()))];
        // Only odd guest pages are writable.
        if (!Program::in_guest(at) || !(at / page_size & 1)) return integer();
        put({0x49,0xbb});
        put_value(at);
        put({0x41,0xc6,0x03,program_.shared ? value : pick(128)});
    }
    void operation() {
        const auto n = pick(100);
        if (n < 62) integer();
        else if (n < 86) vector();
        else if (n < 93) call();
        else if (n < 95) call_service();
        else if (n < 96) fault();
        else if (n < 98) store_code();
        else string();
    }
    void operations(unsigned most) {
        for (auto n = 1 + pick(most); n; --n) operation();
    }
    void push(unsigned r) { rex(false,0,r); put({0x50 | (r & 7)}); }
    void pop(unsigned r) { rex(false,0,r); put({0x58 | (r & 7)}); }

    // Leave in one of the ways that disagree with the host's return stack.
    void leave() {
        put({0x48,0x83,0xc4,64});  // ADD RSP,64
        pop(counter_);
        switch (pick(9)) {
        case 0: put({0x41,0x5a,0x41,0xff,0xe2}); break;       // POP R10 / JMP R10
        case 1: put({0x48,0xff,0x04,0x24,0xc3}); break;       // INC QWORD [RSP] / RET
        case 2: put({0x48,0x83,0x04,0x24,2,0xc3}); break;     // ADD QWORD [RSP],2 / RET
        case 3:
            if (index_ + 1 < functions) { // a tail call
                const auto target = program_.all[index_ + 1 + pick(functions - index_ - 1)].at;
                put({0xe9});
                put_value(static_cast<std::int32_t>(target - (here() + 4)));
                break;
            }
            [[fallthrough]];
        default: put({0xc3}); break;
        }
    }
    void body() {
        push(counter_);
        put({0x48,0x83,0xec,64});  // SUB RSP,64
        for (auto parts = 1 + pick(3); parts; --parts) {
            switch (pick(4)) {
            case 0: { // a loop
                rex(false,0,counter_);
                put({0xb8 | (counter_ & 7)});
                put_value<std::uint32_t>(1 + pick(6));
                const auto top = here();
                operations(6);
                rex(false,0,counter_); put({0xff}); modrm(1,counter_); // DEC
                put({0x0f,0x85});
                put_value(static_cast<std::int32_t>(top - (here() + 4)));
                break;
            }
            case 1: case 2: { // a forward branch over some of them
                integer();
                put({0x0f,0x80 + pick(16)});
                const auto at = f_.bytes.size();
                put_value<std::int32_t>(0);
                operations(5);
                if (pick(2)) { // with an ELSE
                    put({0xe9});
                    const auto end = f_.bytes.size();
                    put_value<std::int32_t>(0);
                    patch(at);
                    operations(4);
                    patch(end);
                } else patch(at);
                break;
            }
            default: operations(9);
            }
        }
        leave();
    }
    void patch(std::size_t at) {
        const auto distance = static_cast<std::int32_t>(f_.bytes.size() - at - 4);
        std::memcpy(f_.bytes.data() + at,&distance,4);
    }

public:
    Writer(Random& random, Program& program, unsigned index)
        : random_(random), program_(program), f_(program.all[index]), index_(index),
          counter_(random() & 1 ? R12 : Rbp) {}
    void write() {
        const auto known = program_.immediates.size();
        do {
            f_.bytes.clear();
            program_.immediates.resize(known);
            body();
        } while (f_.bytes.size() > slot - 16);
    }
};

Program make_program(Random& random, bool shared) {
    Program p;
    p.shared = shared;
    std::array<unsigned,functions> order;
    for (unsigned i = 0; i < functions; ++i) order[i] = i;
    std::shuffle(order.begin(),order.end(),random);
    for (unsigned i = 0; i < functions; ++i) {
        const auto at = order[i];
        p.all[i].at = at < functions / 2 ? image + at * slot : guest + (at - functions / 2) * slot;
    }
    for (unsigned i = functions; i-- > 0;) Writer(random,p,i).write();
    return p;
}

unsigned guest_rights(Va page) { return page / page_size & 1 ? rw | Execute : rx; }

void load(Memory& m, const Program& p, unsigned threads) {
    m.map(image,code_pages * page_size,rw);
    m.map(guest,code_pages * page_size,rw,MappingOrigin::GuestAllocation);
    for (const auto& f : p.all) m.write(f.at,f.bytes.data(),f.bytes.size());
    m.protect(image,code_pages * page_size,rx);
    for (Va at = guest; at < guest + code_pages * page_size; at += page_size) m.protect(at,page_size,guest_rights(at));
    for (unsigned t = 0; t < threads; ++t) {
        const auto base = data + t * thread_stride;
        m.map(base,data_size,rw);
        m.map(base + data_size + page_size,stack_size,rw);
    }
}

// What the guest sees of a service call. `both` marks the event that must
// reach the memory of the JIT and of the oracle.
void write_code(Memory& m, Va at, std::uint8_t value) {
    if (!Program::in_guest(at)) {
        m.protect(at & ~(page_size - 1),page_size,rw);
        m.write(at,value);
        m.protect(at & ~(page_size - 1),page_size,rx);
    } else if (guest_rights(at) & Write) {
        m.write(at,value);
    } else {
        m.protect(at & ~(page_size - 1),page_size,rw);
        m.write(at,value);
        m.protect(at & ~(page_size - 1),page_size,rx);
    }
}

struct Settings {
    std::uint64_t seed{};
    unsigned calls{};
    bool flips{};    // to ordered accesses, once, in the middle
    bool patches{};  // of code, which other threads would see at another time
};

struct Totals {
    std::atomic<std::uint64_t> instructions{}, guest{}, links{}, blocks{}, translations{}, faults{}, services{};
};

// Keeps the blocks of an engine for the next one, under the rules of the
// cache on disk.
class Store final : public jit::CodeCache {
    // As on disk, an odd source length puts the first ARM instruction
    // at an unaligned address. Exercise both lookup and batched restore.
    struct Record {
        unsigned length;
        std::size_t source_size;
        std::vector<std::uint8_t> bytes;

        jit::CachedBlockView view() const {
            const auto payload = std::span(bytes);
            return {length,payload.first(source_size),std::as_bytes(payload.subspan(source_size)),true};
        }
    };
    std::map<std::pair<Va,bool>,Record> blocks_;
    bool pending_[2]{};

public:
    void reopen() { pending_[0] = pending_[1] = true; }
    void preload(Va pc, bool ordered, const Visitor& visit) override {
        if (!pending_[ordered]) return;
        const auto first = lookup(pc,ordered);
        if (!first) return;
        if (!visit(pc,first)) return;
        pending_[ordered] = false;
        for (const auto& [key,record] : blocks_)
            if (key.second == ordered && key.first != pc && !visit(key.first,record.view())) break;
    }
    bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                  std::span<const std::uint32_t> words) override {
        return remember(pc,length,source,words,false);
    }
    jit::CachedBlockView lookup(Va pc, bool ordered) const override {
        const auto found = blocks_.find({pc,ordered});
        return found == blocks_.end() ? jit::CachedBlockView{} : found->second.view();
    }
    bool remember(Va pc, unsigned length, std::span<const std::uint8_t> source,
                  std::span<const std::uint32_t> words, bool ordered) override {
        if (length > 128 || source.size() < length || source.size() > 15 * length || words.size() > 32768 ||
            source.size() > page_size - pc % page_size ||
            (jit::has_chain_meta(words) && jit::linked_block(words).exits.size() > 8))
            fail("a block that the cache on disk refuses");
        Record record{length,source.size(),std::vector<std::uint8_t>(source.size()+words.size_bytes())};
        std::memcpy(record.bytes.data(),source.data(),source.size());
        std::memcpy(record.bytes.data()+source.size(),words.data(),words.size_bytes());
        blocks_.insert_or_assign({pc,ordered},std::move(record));
        return true;
    }
};

// Both access modes can have the same PCs on disk. A worker starting up
// must not strand the ordered translations behind the plain cache entries.
void ordered_preload() {
    Memory m;
    if (m.ordered()) return;
    m.map(image,page_size,rw);
    constexpr std::uint8_t code[]{0xeb,0,0xff,0xe1}; // JMP +0 / JMP RCX
    m.write(image,code,sizeof code);
    m.protect(image,page_size,rx);
    Store store;
    const auto alias = m.flat().base && m.guard_window_enabled() && m.guard_contains(0,(Va{1} << jit::guard_bits) + page_size)
        ? jit::Guard::On : jit::Guard::Off;
    for (bool ordered : {false,true}) {
        for (unsigned offset : {0,2}) {
            const auto pc = image+offset;
            const auto d = decode(m,pc);
            const auto words = jit::lower({&d,1},true,ordered,false,ordered ? jit::Guard::Off : alias);
            store.remember(pc,1,{code+offset,2},words,ordered);
        }
    }
    store.reopen();
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    Engine jit(m,Mode::Jit);
    profiler.enabled = previous;
    jit.attach(store);
    for (unsigned pass = 1; pass <= 2; ++pass) {
        if (pass == 2) {
            m.order_accesses();
            if (!m.ordered()) return;
        }
        Cpu c;
        c.rip = image;
        c.gpr[Rcx] = service;
        jit.step(c,2,service);
        if (c.rip == image+2) jit.step(c,1,service);
        const auto& s = jit.counters();
        if (c.rip != service || s.persistent_hits != 2*pass || s.arena_publishes != pass ||
            s.translations || s.exit_stale_rev) fail("ordered image was not restored as a batch");
    }
}

// Two direct exits (JMP and JE), then an indirect jump. The last PC
// collided with the first in the old 13-bit table.
void preload() {
    constexpr Va branch = image+16, middle = image+page_size, last = image+2*page_size+4;
    constexpr Va stale = image+3*page_size;
    if (jit::link_index(image) == jit::link_index(last)) fail("indirect table collision");
    for (bool ordered : {false,true}) {
        Memory m;
        if (ordered) m.order_accesses();
        m.map(image,8*page_size,rw);
        const auto put = [&](Va at,std::initializer_list<std::uint8_t> bytes) {
            m.write(at,bytes.begin(),bytes.size());
        };
        put(image,{0xb8,7,0,0,0,0xeb,9}); // MOV EAX,7 / JMP branch
        put(branch,{0x83,0xf8,7,0x0f,0x84,0xe7,0x0f,0,0}); // CMP EAX,7 / JE middle
        put(middle,{0xbe,99,0,0,0,0xff,0xe2}); // MOV ESI,99 / JMP RDX
        put(last,{0xbb,42,0,0,0,0xff,0xe1});   // MOV EBX,42 / JMP RCX
        for (unsigned i = 0; i < 5; ++i) put(stale+i*page_size,{0xb8,9,0,0,0,0xff,0xe1});
        m.protect(image,8*page_size,rx);
        Store store;
        {
            Engine cold(m,Mode::Jit);
            cold.attach(store);
            for (Va pc : {image,branch,middle,last,stale,stale+page_size,stale+2*page_size,
                          stale+3*page_size,stale+4*page_size}) {
                Cpu c;
                c.rip = pc;
                cold.step(c,2);
            }
            if (cold.counters().persistent_stores != 9) fail("cold image coverage");
        }
        write_code(m,stale+1,13);
        m.protect(stale+page_size,page_size,rx|Guard);
        m.protect(stale+2*page_size,page_size,rx|Write);
        m.unmap(stale+3*page_size,2*page_size);
        m.map(stale+4*page_size,page_size,rw,MappingOrigin::GuestAllocation);
        put(stale+4*page_size,{0xb8,9,0,0,0,0xff,0xe1});
        m.protect(stale+4*page_size,page_size,rx);
        store.reopen();
        const auto profiling = profiler.enabled;
        profiler.enabled = true;
        Engine warm(m,Mode::Jit);
        warm.attach(store);
        {
            // A worker can reach the image before its owner. It should
            // restore the requested block with those that its direct exits
            // lead to, in either mode, but not the rest of the image.
            Store view = store;
            Engine worker(m,Mode::Jit);
            profiler.enabled = profiling;
            worker.attach(view);
            Cpu w;
            w.rip = image;
            w.gpr[Rdx] = service;
            for (unsigned i = 0; i < 4 && w.rip < service; ++i) worker.step(w,8,service);
            const auto& s = worker.counters();
            if (w.rip != service || w.gpr[Rsi] != 99 || s.translations || s.persistent_hits != 3 ||
                s.jit_blocks != 3 || s.arena_publishes != (jit::link_options().direct ? 1 : 3))
                fail("worker did not restore just the blocks ahead of it");
        }
        Cpu c;
        c.rip = image;
        c.gpr[Rcx] = service;
        c.gpr[Rdx] = last;
        warm.step(c,8,service);
        const auto& s = warm.counters();
        const bool bounded = m.flat().base &&
            (std::getenv("TRANSMUTE_CHAIN_HOPS") || std::getenv("TRANSMUTE_CHAIN_LIMIT"));
        if (bounded) while (c.rip < service && s.jit_instructions < 8) warm.step(c,8,service);
        if (c.rip != service || c.gpr[Rsi] != 99 || c.gpr[Rbx] != 42 ||
            s.persistent_hits != 4 || s.arena_publishes != 1 || s.translations ||
            s.jit_blocks != 4 || (!bounded && s.native_links != 3) || s.jit_instructions != 8 ||
            !(m.rights(stale+page_size) & Guard)) fail("batch restore or first chain");
        c.rip = image;
        warm.step(c,5,service);
        if (bounded && c.rip == branch) warm.step(c,3,service);
        if (c.rip != middle || s.jit_instructions != 12) fail("restored block exceeded budget");
        warm.step(c,1,service);
        if (c.rip != middle+5 || s.jit_instructions != 13) fail("restored prefix");
        write_code(m,middle+1,73);
        c.rip = image;
        c.gpr[Rsi] = 0;
        warm.step(c,8,service);
        // A guarded image may stop to revalidate the unchanged branch too.
        if (c.rip == branch) warm.step(c,6,service);
        if (c.rip != middle || c.gpr[Rsi]) fail("stale prelinked branch");
        while (c.rip < service && s.jit_instructions < 21) warm.step(c,8,service);
        if (c.rip != service || c.gpr[Rsi] != 73 || !s.invalidations || s.persistent_hits != 4)
            fail("replaced batch member");
        if (!m.ordered()) {
            m.order_accesses();
            c.rip = image;
            const auto before = s.translations;
            for (unsigned i = 0; i < 4 && c.rip < service; ++i) warm.step(c,8,service);
            if (c.rip != service || s.translations != before+4 || s.persistent_hits != 4)
                fail("ordered entry reused a plain batch member");
        }
    }
}

// A patched image. The blocks of a page are checked together, but each is
// restored or translated for itself.
void changed_blocks() {
    constexpr unsigned count = 3 * page_size / 128;
    // Each function jumps back to the next one, so none becomes part of a trace.
    const auto at = [](unsigned i) { return image + (count - 1 - i) * 128; };
    // By distance from the end, so that the neighbors of a page differ and one
    // page has no changed block.
    const auto changed = [](unsigned i) { return i < page_size / 128 * 2 && i % 3 == 0; };
    for (bool ordered : {false,true}) {
        Memory m;
        if (ordered) m.order_accesses();
        else if (m.ordered()) continue;
        m.map(image,3 * page_size,rw);
        for (unsigned i = 0; i < count; ++i) {
            constexpr std::uint8_t code[]{0x83,0xc0,0x01,0xe9}, last[]{0x83,0xc0,0x01,0xff,0xe1};
            if (i + 1 == count) m.write(at(i),last,sizeof last); // ADD EAX,1 / JMP RCX
            else {                                                // ADD EAX,1 / JMP to the next
                m.write(at(i),code,sizeof code);
                m.write(at(i) + 4,static_cast<std::uint32_t>(at(i + 1) - (at(i) + 8)));
            }
        }
        m.protect(image,3 * page_size,rx);
        const auto run = [&](Engine& jit) {
            Cpu c;
            c.rip = at(0);
            c.gpr[Rcx] = service;
            for (unsigned i = 0; i < 2 * count && c.rip < service; ++i) jit.step(c,20000,service);
            if (c.rip != service) fail("a chain did not end");
            return c.gpr[Rax];
        };
        Store store;
        {
            Engine cold(m,Mode::Jit);
            cold.attach(store);
            if (run(cold) != count) fail("a cold image");
        }
        unsigned changes = 0;
        for (unsigned i = 0; i < count; ++i) if (changed(i)) {
            write_code(m,at(i) + 2,5);
            ++changes;
        }
        store.reopen();
        // The first engine's lowered code would do for the ordered blocks.
        Engine warm(m,Mode::Jit);
        warm.attach(store);
        const auto& s = warm.counters();
        if (run(warm) != count + 4 * changes) fail("a patched image ran old code");
        if (s.persistent_hits != count - changes || s.translations != changes) fail("blocks next to changed ones");
        if (run(warm) != count + 4 * changes || s.translations != changes) fail("a patched image the second time");
    }
}

// The engines of several threads on one process. Each uses what another has
// lowered, unless the code has changed since.
void shared_code() {
    constexpr unsigned count = 40;
    // Each function jumps back to the next one, so none becomes part of a trace.
    const auto at = [](unsigned i) { return image + (count - 1 - i) * 128; };
    const auto load_chain = [&](Memory& m) {
        m.map(image,2 * page_size,rw);
        for (unsigned i = 0; i < count; ++i) {
            constexpr std::uint8_t code[]{0x83,0xc0,0x01,0xe9}, last[]{0x83,0xc0,0x01,0xff,0xe1};
            if (i + 1 == count) m.write(at(i),last,sizeof last); // ADD EAX,1 / JMP RCX
            else {                                                // ADD EAX,1 / JMP to the next
                m.write(at(i),code,sizeof code);
                m.write(at(i) + 4,static_cast<std::uint32_t>(at(i + 1) - (at(i) + 8)));
            }
        }
        m.protect(image,2 * page_size,rx);
        m.order_accesses();
    };
    const auto run = [&](Engine& jit, unsigned from = 0) {
        Cpu c;
        c.rip = at(from);
        c.gpr[Rcx] = service;
        for (unsigned i = 0; i < count && c.rip < service; ++i) jit.step(c,20000,service);
        if (c.rip != service) fail("a chain did not end");
        return c.gpr[Rax];
    };
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    const auto make = [](Memory& m) { return std::make_unique<Engine>(m,Mode::Jit); };
    Memory m, other;
    load_chain(m);
    load_chain(other);
    const auto first = make(m), second = make(m), elsewhere = make(other);
    const auto expect = [&](Engine& jit, Va result, unsigned translations, const char* what) {
        if (run(jit) != result || jit.counters().translations != translations) fail(what);
    };
    expect(*first,count,count,"a cold engine");
    expect(*second,count,0,"a worker lowered code again");
    if (second->counters().arena_publishes > (jit::link_options().direct ? count / 4 : count) ||
        second->counters().cache_hits < count) fail("a worker went back for each block");
    expect(*elsewhere,count,count,"code of another process");
    write_code(m,at(7) + 2,11);
    expect(*second,count + 10,1,"a changed block in a worker");
    const auto third = make(m);
    expect(*third,count + 10,1,"a changed block in a new worker");
    expect(*first,count + 10,count + 1,"a changed block in the first engine");

    // Several threads lower the same code at once.
    Memory fresh;
    load_chain(fresh);
    const auto owner = make(fresh);
    std::array<std::thread,4> threads;
    std::atomic<unsigned> wrong{};
    for (unsigned t = 0; t < threads.size(); ++t) threads[t] = std::thread([&,t] {
        try {
            const auto jit = make(fresh);
            for (unsigned i = 0; i < count; ++i) {
                const auto from = (i * 7 + t * 11) % count;
                if (run(*jit,from) != count - from) ++wrong;
            }
        } catch (const std::exception&) { ++wrong; }
    });
    for (auto& thread : threads) thread.join();
    if (wrong) fail("threads that share lowered code");
    expect(*owner,count,0,"what threads have lowered");
    profiler.enabled = previous;
}

// More code than the old 16 MiB for what threads share. A thread that runs a
// little of it gets a few blocks at a time, and one that runs all of it comes
// back ever less often. A thread after that does not come back at all.
void long_program() {
    constexpr unsigned count = 12000, stride = 64, adds = 8, brief = 64;
    if (!jit::link_options().direct) return;
    // Each block jumps back to the next one, so none becomes part of a trace.
    const auto at = [](unsigned i) { return Va{0x1000000} + (count - 1 - i) * stride; };
    Memory m;
    constexpr auto size = (Va{count} * stride + page_size - 1) / page_size * page_size;
    m.map(at(count - 1),size,rw);
    m.map(data,page_size,rw);
    m.write(data,1u);
    m.write(data + 8,data);
    std::array<std::uint8_t,6 * adds + 5> block;
    for (unsigned i = 0; i < adds; ++i) {
        constexpr std::uint8_t code[]{0x48,0x8b,0x5b,0x08,0x03,0x03}; // MOV RBX,[RBX+8] / ADD EAX,[RBX]
        std::ranges::copy(code,&block[6*i]);
    }
    for (unsigned i = 0; i < count; ++i) {
        const bool last = i + 1 == count;
        const auto distance = static_cast<std::uint32_t>(last ? 0 : at(i + 1) - (at(i) + block.size()));
        block[6*adds] = last ? 0xff : 0xe9; // JMP to the next, or JMP RCX
        std::memcpy(&block[6*adds + 1],&distance,sizeof distance);
        if (last) block[6*adds + 1] = 0xe1;
        m.write(at(i),block.data(),block.size());
    }
    m.protect(at(count - 1),size,rx);
    m.order_accesses();
    const auto previous = profiler.enabled;
    profiler.enabled = true;
    const auto make = [&] { return std::make_unique<Engine>(m,Mode::Jit); };
    const auto first = make(), second = make();
    auto third = make();
    profiler.enabled = previous;
    const auto run = [&](Engine& jit, unsigned from) {
        Cpu c;
        c.rip = at(from);
        c.gpr[Rcx] = service;
        c.gpr[Rbx] = data;
        while (c.rip < service) jit.step(c,1000000,service);
        if (c.gpr[Rax] != Va{count - from} * adds) fail("result of a long program");
    };
    run(*first,0);
    const auto& s = first->counters();
    if (s.translations != count || s.code_bytes < 16u * 1024 * 1024) fail("a long program is too short");
    run(*second,count - brief);
    const auto& w = second->counters();
    if (w.translations || w.arena_publishes != brief / 8 || w.code_bytes * count > 2 * brief * s.code_bytes)
        fail("a short thread got more than it runs");
    run(*third,0);
    if (third->counters().translations || third->counters().arena_publishes > count / 25)
        fail("a long thread went back too often");
    third.reset();
    third = make();
    run(*third,0);
    const auto& next = third->counters();
    if (next.translations || next.code_bytes || next.jit_blocks != count) fail("a thread did not take over the code of another");
}

// Image code enters functions that the program has generated, and the program
// keeps writing to their pages. Only a function whose own bytes change is
// translated again, and a write does not send the others back to C++ one by one.
void isolation() {
    constexpr unsigned each = 8, turns = 10;
    const bool bounded = std::getenv("TRANSMUTE_CHAIN_HOPS") || std::getenv("TRANSMUTE_CHAIN_LIMIT");
    for (const bool ordered : {false,true}) for (const unsigned pages : {4u,24u}) {
        const unsigned count = pages * each;
        const auto at = [&](unsigned i) { return guest + i / each * page_size + i % each * 64; };
        const Va end = guest + pages * page_size, split = end - 2; // the last function is on two pages
        Memory m;
        if (ordered) m.order_accesses();
        m.map(image,page_size,rw);
        constexpr std::uint8_t entry[]{0x31,0xc0,0xff,0xe2}; // XOR EAX,EAX / JMP RDX
        m.write(image,entry,sizeof entry);
        m.protect(image,page_size,rx);
        m.map(guest,(pages + 1) * page_size,rw | Execute,MappingOrigin::GuestAllocation);
        for (unsigned i = 0; i < count; ++i) {
            constexpr std::uint8_t code[]{0x83,0xc0,0x01,0xe9}; // ADD EAX,1 / JMP to the next
            m.write(at(i),code,sizeof code);
            m.write(at(i) + 4,static_cast<std::uint32_t>((i + 1 == count ? split : at(i + 1)) - (at(i) + 8)));
        }
        constexpr std::uint8_t last[]{0x05,1,0,0,0,0xff,0xe1}; // ADD EAX,1 / JMP RCX
        m.write(split,last,sizeof last);
        const auto previous = profiler.enabled;
        profiler.enabled = true;
        Engine jit(m,Mode::Jit);
        profiler.enabled = previous;
        const auto& s = jit.counters();
        // The entry, and two blocks at the end: the ADD that is on both pages
        // and the JMP after it.
        Va result = count + 1, translations = count + 3, invalidations = 0;
        const auto expect = [&](const char* what) {
            Cpu c;
            c.rip = image;
            c.gpr[Rcx] = service;
            c.gpr[Rdx] = at(0);
            for (unsigned i = 0; i < 2 * count && c.rip < service; ++i) jit.step(c,20000,service);
            if (c.rip != service || c.gpr[Rax] != result || s.translations != translations ||
                s.invalidations != invalidations) fail(what);
        };
        expect("cold generated code");
        expect("warm generated code");
        const auto stale = s.exit_stale_rev;
        for (unsigned turn = 0; turn < turns; ++turn) {
            m.write<std::uint8_t>(guest + turn % pages * page_size + 3000,0xcc);
            expect("a write next to generated code");
        }
        // After the first write, one exit for all untouched pages, one for the
        // other and one for the function on two pages.
        if (!bounded && pages == 4 && s.exit_stale_rev - stale > 3 * turns + pages)
            fail("a stale exit for each function");
        m.protect(guest + page_size,page_size,rw);
        m.protect(guest + page_size,page_size,rw | Execute);
        expect("generated code with its old rights");
        ++translations, ++invalidations;
        m.write<std::uint8_t>(at(each + 2) + 2,5);
        result += 4;
        expect("a changed function");
        ++translations, ++invalidations;
        m.write<std::uint8_t>(end,1); // the second byte of the immediate
        result += 256;
        expect("a change on the second page of a function");
        // Other rights, so each function there is translated again.
        translations += each, invalidations += each;
        m.protect(guest + page_size,page_size,rx);
        expect("generated code with new rights");
    }
}

// Code on a writable image page has to be translated again after any write to
// the page, and code that the program can run but not read does not. In both
// cases that is over after one run, even if some of it does not run again.
void unreadable_code() {
    constexpr unsigned count = 8;
    for (const bool packed : {false,true}) {
        const auto at = [](unsigned i) { return guest + (count - 1 - i) * 128; };
        const unsigned rights = packed ? rw | Execute : unsigned{Execute};
        Memory m;
        m.map(guest,page_size,rw,packed ? MappingOrigin::Internal : MappingOrigin::GuestAllocation);
        for (unsigned i = 0; i < count; ++i) {
            constexpr std::uint8_t code[]{0x83,0xc0,0x01,0xe9}, last[]{0x83,0xc0,0x01,0xff,0xe1};
            if (i + 1 == count) m.write(at(i),last,sizeof last); // ADD EAX,1 / JMP RCX
            else {                                                // ADD EAX,1 / JMP to the next
                m.write(at(i),code,sizeof code);
                m.write(at(i) + 4,static_cast<std::uint32_t>(at(i + 1) - (at(i) + 8)));
            }
        }
        m.protect(guest,page_size,rights);
        Engine jit(m,Mode::Jit);
        const auto& s = jit.counters();
        const auto run = [&](unsigned from) {
            Cpu c;
            c.rip = at(from);
            c.gpr[Rcx] = service;
            for (unsigned i = 0; i < 2 * count && c.rip < service; ++i) jit.step(c,20000,service);
            if (c.rip != service) fail("a chain on an unusual page did not end");
            return c.gpr[Rax];
        };
        if (run(0) != count || s.translations != count) fail("cold code on an unusual page");
        for (unsigned turn = 1; turn <= 4; ++turn) {
            m.protect(guest,page_size,rw);
            m.write<std::uint8_t>(at(count - 1) + 2,static_cast<std::uint8_t>(turn + 1));
            m.protect(guest,page_size,rights);
            const auto before = s.translations;
            const unsigned from = count / 2;
            if (run(from) != count - from + turn) fail("old code on an unusual page");
            if (s.translations - before != (packed ? count - from : 1)) fail("extent of a write to an unusual page");
            if (run(from) != count - from + turn || s.translations - before != (packed ? count - from : 1))
                fail("code on an unusual page does not settle");
        }
    }
}

// What the cache on disk keeps of private guest code, for the next engine.
class PageStore final : public PageCodeCache {
    struct Record {
        unsigned length;
        std::vector<std::uint8_t> source;
        std::vector<std::uint32_t> words;
    };
    std::map<std::pair<Page,bool>,std::map<std::uint32_t,Record>> pages_;

public:
    unsigned stored{}, refused{};

    jit::CachedBlockView lookup(Va, bool) const override { return {}; }
    bool remember(Va, unsigned, std::span<const std::uint8_t>, std::span<const std::uint32_t>) override { return false; }
    bool remember(Va, unsigned, std::span<const std::uint8_t>, std::span<const std::uint32_t>, bool) override { return false; }
    void remember(Block&& block) override {
        auto words = block.lower();
        if (words.empty()) { ++refused; return; }
        if (jit::linked_block(words).exits.size() > 8 || block.source.size() > page_size - block.offset)
            fail("a guest block that the cache on disk refuses");
        stored += pages_[{block.page,block.ordered}]
                      .try_emplace(block.offset,Record{block.length,std::move(block.source),std::move(words)}).second;
    }
    void preload(Va, bool, const Visitor&) override {}
    void preload(std::span<const Page> names, bool ordered, const PageVisitor& visit) override {
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto found = pages_.find({names[i],ordered});
            if (found == pages_.end()) continue;
            for (const auto& [offset,record] : found->second)
                if (!visit(i,offset,{record.length,record.source,std::as_bytes(std::span(record.words)),true})) return;
        }
    }
    // As if pages with different bytes had the same name.
    unsigned damage(unsigned every) {
        unsigned count = 0, seen = 0;
        for (auto& [name,blocks] : pages_) for (auto& [offset,record] : blocks)
            if (seen++ % every == 0) record.source.back() ^= 1, ++count;
        return count;
    }
};

// A program copies code to private memory, at another address in each run and
// thread. What one engine has translated of it serves all others.
void copied_code() {
    constexpr unsigned pages = 512, slots = 4, count = pages * slots;
    constexpr std::array<Va,5> bases{0x30000120000,0x140560000,0x80010000,0x1f35ffff0000,0x2d1800000000};
    std::vector<unsigned> order(count);
    for (unsigned i = 0; i < count; ++i) order[i] = i;
    Random random(count);
    std::shuffle(order.begin() + 1,order.end(),random);
    std::vector<std::uint8_t> code(pages * page_size,0xcc);
    for (unsigned i = 0; i < count; ++i) {
        const auto start = order[i] * page_size / slots;
        auto at = start;
        const auto put = [&](std::initializer_list<unsigned> bytes) { for (auto b : bytes) code[at++] = static_cast<std::uint8_t>(b); };
        const auto put32 = [&](std::uint64_t value) {
            const auto word = static_cast<std::uint32_t>(value);
            std::memcpy(&code[at],&word,sizeof word);
            at += sizeof word;
        };
        const auto relative = [&](Va to) { put32(to - (at + 4)); };
        switch (i % 4) {
        case 0: // ADD EAX,imm32. First of all ADD R8,imm32, which no branch depends on.
            if (i) put({0x05});
            else put({0x49,0x81,0xc0});
            put32(random());
            break;
        case 1: // LEA RDX,[RIP+x] of any distance / ADD R8,RDX
            put({0x48,0x8d,0x15}); put32(random());
            put({0x49,0x01,0xd0});
            break;
        case 2: // XOR EAX,[RIP+x] / CALL x: ROL EAX,3 / RET
            put({0x33,0x05}); relative(start + 256);
            put({0xe8}); relative(start + 128);
            std::ranges::copy(std::array<std::uint8_t,4>{0xc1,0xc0,0x03,0xc3},&code[start + 128]);
            break;
        default: // TEST EAX,4 / JZ x / ADD EAX,7 / x:
            put({0xa9,4,0,0,0,0x74,5,0x05,7,0,0,0});
        }
        if (i + 1 == count) put({0x41,0xff,0xe1}); // JMP R9
        else { put({0xe9}); relative(order[i+1] * page_size / slots); }
    }
    const auto run = [](Engine& engine, Va base) {
        Cpu c;
        c.rip = base;
        c.gpr[Rax] = 1;
        c.gpr[R9] = service;
        c.gpr[Rsp] = data + stack_size - 64;
        while (c.rip != service) engine.step(c,1000000,service);
        return std::array{c.gpr[Rax],c.gpr[R8],c.rflags};
    };
    const auto place = [&](Memory& m, Va base) {
        m.map(data,stack_size,rw);
        m.map(base,code.size(),rw,MappingOrigin::GuestAllocation);
        m.write(base,code.data(),code.size());
        m.protect(base,code.size(),rx);
    };
    const auto profiled = [](Memory& m) {
        const auto previous = profiler.enabled;
        profiler.enabled = true;
        auto engine = std::make_unique<Engine>(m,Mode::Jit);
        profiler.enabled = previous;
        return engine;
    };
    for (const bool ordered : {false,true}) {
        PageStore store;
        unsigned all = 0;
        for (const auto base : bases) {
            Memory m;
            if (ordered) m.order_accesses();
            place(m,base);
            Engine oracle(m,Mode::Interpreter);
            const auto want = run(oracle,base);
            const auto jit = profiled(m);
            jit->attach(store);
            const auto& s = jit->counters();
            if (run(*jit,base) != want) fail("copied code gave another result");
            if (base == bases[0]) {
                if (store.refused || store.stored != s.translations || s.translations < count || s.persistent_hits)
                    fail("copied code was not stored");
                all = store.stored;
                continue;
            }
            if (s.translations || s.exit_untranslated || s.persistent_hits != all || s.fallback)
                fail("copied code was translated again");
            // A later engine gets one page at a time.
            const auto worker = profiled(m);
            worker->attach(store);
            const auto& w = worker->counters();
            if (run(*worker,base) != want || w.translations || w.persistent_hits != all)
                fail("a worker translated copied code again");
            // The program changes one immediate, and then changes it back. Only
            // that block is translated, the first time that the page has these
            // bytes. The old one comes back.
            for (const unsigned change : {1u,0u}) {
                const auto stored = store.stored;
                m.protect(base,page_size,rw);
                m.write(base + 3,static_cast<std::uint8_t>(code[3] ^ change));
                m.protect(base,page_size,rx);
                if (run(*jit,base) != run(oracle,base) || s.translations != (base == bases[1]) || s.invalidations != 2 - change)
                    fail("a change of copied code");
                if (change && base == bases[1] ? store.stored != stored + 1 : store.stored != stored)
                    fail("stored a changed page twice or not at all");
            }
        }
        // Blocks that are not what the page has do not get in.
        Memory m;
        if (ordered) m.order_accesses();
        place(m,bases[1]);
        Engine oracle(m,Mode::Interpreter);
        const auto damaged = store.damage(7);
        const auto jit = profiled(m);
        jit->attach(store);
        const auto& s = jit->counters();
        if (run(*jit,bases[1]) != run(oracle,bases[1]) || !s.translations || s.translations > damaged)
            fail("used a block of another page");
    }
}

class Lockstep {
    Memory &m_, &oracle_memory_;
    const Program& program_;
    Settings settings_;
    Random random_;
    Engine jit_, oracle_;
    Cpu c_, d_;
    Va base_, stack_;
    unsigned patch_count_{};
    bool flipped_{};
    std::uint64_t faults_{}, services_{};
    std::vector<std::byte> left_, right_;

    std::string describe() const {
        char text[4096];
        int n = std::snprintf(text,sizeof text,"seed %llu\n",static_cast<unsigned long long>(settings_.seed));
        const auto line = [&](const char* name, Va a, Va b) {
            if (a != b && n < 3900) n += std::snprintf(text + n,sizeof text - static_cast<std::size_t>(n),"  %s jit %llx oracle %llx\n",
                                         name,static_cast<unsigned long long>(a),static_cast<unsigned long long>(b));
        };
        line("rip",c_.rip,d_.rip);
        line("rflags",c_.rflags,d_.rflags);
        line("mxcsr",c_.mxcsr,d_.mxcsr);
        for (unsigned i = 0; i < 16; ++i) line(("gpr" + std::to_string(i)).c_str(),c_.gpr[i],d_.gpr[i]);
        for (unsigned i = 0; i < 16; ++i) {
            Va a[2], b[2];
            std::memcpy(a,&c_.xmm[i],16);
            std::memcpy(b,&d_.xmm[i],16);
            line(("xmm" + std::to_string(i) + "l").c_str(),a[0],b[0]);
            line(("xmm" + std::to_string(i) + "h").c_str(),a[1],b[1]);
        }
        return text;
    }
    bool same_cpu() const {
        return c_.rip == d_.rip && c_.rflags == d_.rflags && c_.mxcsr == d_.mxcsr &&
            !std::memcmp(c_.gpr,d_.gpr,sizeof c_.gpr) && !std::memcmp(c_.xmm,d_.xmm,sizeof c_.xmm) &&
            !std::memcmp(c_.ymm_hi,d_.ymm_hi,sizeof c_.ymm_hi);
    }
    bool same_memory() {
        for (const auto& [at,size] : {std::pair{base_,data_size},std::pair{base_ + data_size + page_size,stack_size}}) {
            left_.resize(size);
            right_.resize(size);
            m_.read(at,left_.data(),size);
            oracle_memory_.read(at,right_.data(),size);
            if (left_ != right_) return false;
        }
        return true;
    }

    void serve() {
        ++services_;
        for (auto [m,c] : {std::pair{&m_,&c_},std::pair{&oracle_memory_,&d_}}) {
            c->rip = m->read<Va>(c->gpr[Rsp]);
            c->gpr[Rsp] += 8;
            c->gpr[Rax] ^= 0x1234;
        }
        const auto what = random_() % 8;
        if (settings_.flips && !flipped_ && what == 0 && services_ > settings_.calls / 2) {
            flipped_ = true;
            m_.order_accesses();
        } else if (settings_.patches && what < 4) {
            const auto at = program_.immediates[random_() % program_.immediates.size()].at;
            const auto value = static_cast<std::uint8_t>(random_() & 127);
            write_code(m_,at,value);
            write_code(oracle_memory_,at,value);
            ++patch_count_;
        } else if (what == 5) { // the same bytes under new tags
            const auto page = (random_() & 1 ? guest : image) + random_() % code_pages * page_size;
            const auto rights = page >= guest ? guest_rights(page) : rx;
            if (settings_.patches) {
                m_.protect(page,page_size,rw);
                m_.protect(page,page_size,rights);
            } else m_.flush(page,page_size);
        }
    }

    // Execute the same instructions with the interpreter. The last one faults
    // if the first engine did.
    void follow(std::uint64_t count, const MemoryFault* fault) {
        for (; count; --count) oracle_.step(d_,1);
        if (!fault) return;
        try {
            oracle_.step(d_,1);
        } catch (const MemoryFault& own) {
            if (own.address == fault->address && own.access == fault->access && own.guard == fault->guard) return;
            fail("another fault");
        }
        fail("a fault that the oracle does not have");
    }

    void advance(Va most) {
        const auto before = jit_.counters().instructions();
        const auto count = [&] { return jit_.counters().instructions() - before; };
        try {
            jit_.step(c_,most,service);
        } catch (const MemoryFault& fault) {
            follow(count(),&fault);
            if (!same_cpu()) fail("state at a fault\n" + describe());
            ++faults_;
            // A handler that continues, or one that unwinds everything.
            if (random_() % 3) {
                c_.rip = d_.rip = decode(oracle_memory_,d_.rip).next;
            } else {
                c_.rip = d_.rip = 0;
            }
            return;
        }
        if (!count() || count() > most) fail("wrong extent");
        follow(count(),nullptr);
        if (!same_cpu()) fail("state\n" + describe());
    }

public:
    Lockstep(Memory& m, Memory& oracle_memory, const Program& program, Settings settings, unsigned thread, Store* store = nullptr)
        : m_(m), oracle_memory_(oracle_memory), program_(program), settings_(settings),
          random_(settings.seed * 977 + thread), jit_(m,Mode::Jit), oracle_(oracle_memory,Mode::Interpreter),
          base_(data + thread % 1000 * thread_stride), stack_(base_ + data_size + page_size + stack_size - 512) {
        if (store) jit_.attach(*store);
    }

    void run(Totals& totals) {
        for (auto& r : c_.gpr) r = random_();
        for (auto& r : c_.xmm) for (auto& byte : r) byte = static_cast<std::uint8_t>(random_());
        c_.gpr[R14] = random_() & 0xfff;
        for (unsigned i = 0; i < settings_.calls; ++i) {
            const auto& f = program_.all[random_() % 12];
            c_.gpr[Rbx] = base_;
            c_.gpr[Rsp] = stack_;
            c_.gpr[Rbp] = c_.gpr[R12] = 0;
            c_.rflags &= ~Va{0x400};
            c_.rip = f.at;
            d_ = c_;
            m_.write(stack_,Va{0});
            oracle_memory_.write(stack_,Va{0});
            std::uint64_t spent = 0;
            const auto start = jit_.counters().instructions();
            while (c_.rip >= 16 && (spent = jit_.counters().instructions() - start) < 30000) {
                if (c_.rip >= service) {
                    serve();
                    continue;
                }
                static constexpr Va sizes[]{1,3,40,300,20000,20000,20000};
                advance(1 + random_() % sizes[random_() % std::size(sizes)]);
            }
            if (!same_memory()) fail("memory\n" + describe());
        }
        const auto& s = jit_.counters();
        if (s.fallback || s.interpreted) fail("fell back to the interpreter");
        if (s.native_links >= s.jit_blocks) fail("more links than blocks");
        totals.instructions += s.jit_instructions;
        totals.guest += s.guest_jit_instructions;
        totals.links += s.native_links;
        totals.blocks += s.jit_blocks;
        totals.translations += s.translations;
        totals.faults += faults_;
        totals.services += services_;
    }
};

void single(std::uint64_t seed, unsigned calls, Totals& totals) {
    Random random(seed);
    const auto program = make_program(random,false);
    Memory m, oracle;
    load(m,program,1);
    load(oracle,program,1);
    // Now and then a second engine starts with the code of the first, from a
    // store or, next to another engine, just as the first one has left it.
    Store store;
    const Settings settings{seed,calls,(seed & 1) != 0,true};
    const bool stored = seed % 3 == 0, handed_over = seed % 3 == 1;
    std::optional<Engine> other;
    if (handed_over) other.emplace(m,Mode::Jit);
    Lockstep(m,oracle,program,settings,0,stored ? &store : nullptr).run(totals);
    if (stored) {
        store.reopen();
        Lockstep(m,oracle,program,settings,1000,&store).run(totals);
    }
    if (handed_over) Lockstep(m,oracle,program,settings,1000).run(totals);
}

// The first thread starts alone, in plain mode, and creates the others.
void threaded(std::uint64_t seed, unsigned calls, Totals& totals) {
    constexpr unsigned count = 4;
    Random random(seed);
    const auto program = make_program(random,true);
    Memory m;
    load(m,program,count);
    std::array<std::unique_ptr<Memory>,count> oracles;
    for (auto& oracle : oracles) load(*(oracle = std::make_unique<Memory>()),program,count);
    Lockstep first(m,*oracles[0],program,{seed,calls,false,false},0);
    first.run(totals);
    m.order_accesses();
    std::array<std::thread,count> threads;
    std::array<std::exception_ptr,count> errors;
    for (unsigned t = 1; t < count; ++t) threads[t] = std::thread([&,t] {
        try {
            Lockstep(m,*oracles[t],program,{seed,calls,false,false},t).run(totals);
        } catch (...) { errors[t] = std::current_exception(); }
    });
    try { first.run(totals); }
    catch (...) { errors[0] = std::current_exception(); }
    for (unsigned t = 1; t < count; ++t) threads[t].join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    // One more, on another host thread than the one whose code it gets.
    std::thread([&] {
        try {
            Lockstep(m,*oracles[1],program,{seed + 1,calls,false,false},1).run(totals);
        } catch (...) { errors[1] = std::current_exception(); }
    }).join();
    if (errors[1]) std::rethrow_exception(errors[1]);
}

// The load at RSI crosses a page, so the whole group of SSE instructions runs
// again in the exact way. The one at RDI has not run yet by then, but the code
// after the group expects its checked address, in the register that had the one
// of RCX before.
void split_load_in_group() {
    static constexpr std::uint8_t code[]{
        0x8b,0x01,            // MOV EAX,[RCX]
        0x03,0x41,0x04,       // ADD EAX,[RCX+4]
        0x41,0x8b,0x10,       // MOV EDX,[R8]
        0x41,0x03,0x50,0x04,  // ADD EDX,[R8+4]
        0xf3,0x0f,0x10,0x03,  // MOVSS XMM0,[RBX]
        0xf3,0x0f,0x58,0xc1,  // ADDSS XMM0,XMM1
        0xf3,0x0f,0x58,0x06,  // ADDSS XMM0,[RSI]
        0xf3,0x0f,0x58,0x07,  // ADDSS XMM0,[RDI]
        0x8b,0x47,0x08,       // MOV EAX,[RDI+8]
        0x8b,0x53,0x04,       // MOV EDX,[RBX+4]
        0xc3};
    for (const bool ordered : {false,true}) {
        Memory m, oracle_memory;
        for (auto* memory : {&m,&oracle_memory}) {
            memory->map(image,page_size,rw);
            memory->write(image,code,sizeof code);
            memory->protect(image,page_size,rx);
            memory->map(data,data_size,rw);
            for (Va at = 0; at < data_size; at += 2) memory->write(data + at,static_cast<std::uint16_t>(0x3f80 + at % 62));
            memory->write(data + data_size - 64,service);
        }
        if (ordered) m.order_accesses();
        Engine jit(m,Mode::Jit), oracle(oracle_memory,Mode::Interpreter);
        Cpu c;
        c.gpr[Rcx] = data + 3 * page_size + 24;
        c.gpr[R8] = data + page_size + 256;
        c.gpr[Rbx] = data + 64;
        c.gpr[Rsi] = data + page_size - 2;
        c.gpr[Rdi] = data + 2 * page_size + 128;
        c.gpr[Rsp] = data + data_size - 64;
        c.rip = image;
        Cpu d = c;
        constexpr unsigned count = 11;
        jit.step(c,count,service);
        while (oracle.counters().interpreted < count) oracle.step(d,1);
        if (jit.counters().jit_instructions != count || c.rip != d.rip || c.mxcsr != d.mxcsr ||
            std::memcmp(c.gpr,d.gpr,sizeof c.gpr) || std::memcmp(c.xmm,d.xmm,sizeof c.xmm))
            fail("a split load in a floating point group");
    }
}

// A loop over a JMP and three forward branches is one block, which each of the
// branches and a fault leave with the exact state and instruction count.
void trace() {
    static constexpr std::uint8_t code[]{
        0x39,0xc8,            // 00: CMP EAX,ECX
        0x72,0x2c,            //     JB 30
        0x74,0x2a,            //     JE 30
        0x0f,0x58,0xc1,       //     ADDPS XMM0,XMM1
        0x89,0x43,0x04,       //     MOV [RBX+4],EAX
        0xeb,0x06,            //     JMP 14
        0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,
        0x03,0x4b,0x08,       // 14: ADD ECX,[RBX+8]
        0x78,0x17,            //     JS 30
        0xff,0xca,            //     DEC EDX
        0x75,0xe3,            //     JNZ 00
        0xc3,                 //     RET
        0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,
        0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,0xcc,
        0x11,0xc2,            // 30: ADC EDX,EAX
        0xc3};
    struct Case { Va eax, ecx, addend, base; unsigned blocks, basic_blocks; };
    static constexpr Case cases[]{
        {1000,1,1,data,4,16},                 // three times around
        {1,1000,1,data,2,2},                  // JB
        {7,7,1,data,2,3},                     // JE
        {1000,1,0x7fffffff,data,2,5},         // JS
        {1000,1,1,bad_read,1,3}};             // a fault at the store
    for (const bool ordered : {false,true}) for (const Va budget : {1,7,64,20000}) for (const auto& path : cases) {
        Memory m, oracle_memory;
        for (auto* memory : {&m,&oracle_memory}) {
            memory->map(image,page_size,rw);
            memory->write(image,code,sizeof code);
            memory->protect(image,page_size,rx);
            memory->map(data,data_size,rw);
            memory->write(data + 8,static_cast<std::uint32_t>(path.addend));
            memory->write(data + data_size - 64,service);
        }
        if (ordered) m.order_accesses();
        Engine jit(m,Mode::Jit), oracle(oracle_memory,Mode::Interpreter);
        Cpu c;
        c.gpr[Rax] = path.eax;
        c.gpr[Rcx] = path.ecx;
        c.gpr[Rdx] = 3;
        c.gpr[Rbx] = path.base;
        c.gpr[Rsp] = data + data_size - 64;
        for (unsigned i = 0; i < 16; i += 4) c.xmm[0][i + 3] = c.xmm[1][i + 3] = 0x40;
        c.rip = image;
        Cpu d = c;
        bool faulted = false;
        while (c.rip < service && !faulted) {
            try { jit.step(c,budget,service); }
            catch (const MemoryFault&) { faulted = true; }
        }
        const auto& s = jit.counters();
        while (oracle.counters().interpreted < s.jit_instructions) oracle.step(d,1);
        if (faulted != (path.base != data) || c.rip != d.rip || c.rflags != d.rflags || c.mxcsr != d.mxcsr ||
            std::memcmp(c.gpr,d.gpr,sizeof c.gpr) || std::memcmp(c.xmm,d.xmm,sizeof c.xmm) ||
            m.read<Va>(data) != oracle_memory.read<Va>(data)) fail("state after a trace");
        if (budget == 20000 && s.jit_blocks != (jit::link_options().traces ? path.blocks : path.basic_blocks))
            fail("a trace of " + std::to_string(s.jit_blocks) + " blocks");
    }
}

// A budget for only the start of a trace leaves the trace and the branch of the
// caller to it alone, and that branch is gone once the code has changed.
void short_budget() {
    static constexpr std::uint8_t callee[]{
        0x83,0xc0,0x01,       // ADD EAX,1
        0x78,0x03,            // JS to the RET
        0x83,0xc0,0x01,       // ADD EAX,1
        0xc3};
    static constexpr std::uint8_t caller[]{0xe8,0xfb,0xef,0xff,0xff,0xc3}; // one page above
    Memory m;
    m.map(image,2 * page_size,rw);
    m.write(image,callee,sizeof callee);
    m.write(image + page_size,caller,sizeof caller);
    m.protect(image,2 * page_size,rx);
    m.map(data,page_size,rw);
    m.write(data + 64,service);
    Engine jit(m,Mode::Jit);
    const auto result = [&] {
        Cpu c;
        c.gpr[Rsp] = data + 64;
        c.rip = image + page_size;
        while (c.rip < service) jit.step(c,1000,service);
        return c.gpr[Rax];
    };
    if (result() != 2) fail("a call");
    Cpu c;
    c.rip = image;
    jit.step(c,2,service);
    if (c.rip != image + 5 || c.gpr[Rax] != 1) fail("the start of a trace");
    write_code(m,image + 2,5);
    if (result() != 6) fail("a call reached code from before a change");
}

} // namespace

// interplay [first seed] [number of seeds] [stride]. Every sixth program, from
// seed 5 on, has several threads.
int main(int argc, char** argv) {
    const auto start = std::chrono::steady_clock::now();
    const auto first = argc > 1 ? std::strtoull(argv[1],nullptr,0) : 1;
    const auto seeds = argc > 2 ? std::strtoull(argv[2],nullptr,0) : 24;
    const auto stride = argc > 3 ? std::strtoull(argv[3],nullptr,0) : 1;
    Totals totals;
    auto seed = first;
    try {
        split_load_in_group();
        trace();
        short_budget();
        ordered_preload();
        preload();
        changed_blocks();
        shared_code();
        long_program();
        isolation();
        unreadable_code();
        copied_code();
        for (; seed < first + seeds * stride; seed += stride) {
            if (seed % 6 == 5) threaded(seed,12,totals);
            else single(seed,40,totals);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr,"interplay: seed %llu: %s\n",static_cast<unsigned long long>(seed),e.what());
        return 1;
    }
    if (seeds >= 24 && (!totals.links || !totals.faults || !totals.guest)) {
        std::fprintf(stderr,"interplay: nothing linked, faulted or ran in guest allocations\n");
        return 1;
    }
    std::printf("programs=%llu jit=%llu guest=%llu blocks=%llu links=%llu translations=%llu faults=%llu services=%llu %.0f ms\n",
                static_cast<unsigned long long>(seeds),static_cast<unsigned long long>(totals.instructions),
                static_cast<unsigned long long>(totals.guest),static_cast<unsigned long long>(totals.blocks),
                static_cast<unsigned long long>(totals.links),static_cast<unsigned long long>(totals.translations),
                static_cast<unsigned long long>(totals.faults),static_cast<unsigned long long>(totals.services),
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now() - start).count());
}
