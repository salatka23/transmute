#include "win64/jit/calls.hpp"

#include <algorithm>
#include <utility>

namespace transmute::win64::jit {
namespace {
bool predicate(const Decoded& d) {
    // The emitter checks the condition against its actual flag producer.
    return d.op == Op::Jcc && d.dst.kind == Kind::Imm && d.cc / 2 != 5;
}
bool compare(const Decoded& d) { return d.op == Op::Test || d.op == Op::Cmp; }

bool registers_only(const Decoded& d) {
    if (d.lock || d.op == Op::Simd || d.op == Op::X87) return false;
    for (auto op : {&d.dst,&d.src,&d.aux}) {
        if (op->kind == Kind::Reg && op->reg == Rsp) return false;
        // LEA is arithmetic, provided it cannot observe the implicit push.
        if (op->kind == Kind::Mem &&
            (d.op != Op::Lea || op->mem.base == Rsp || op->mem.index == Rsp)) return false;
    }
    // The loop compiler separately checks each operation and register width.
    return true;
}

struct Path {
    std::vector<Decoded> ops;
    Decoded latch;
    unsigned cost{};
    Va return_pc{};
};

bool same_page(Va pc, Va start) {
    return ((pc ^ start) < page_size) && (pc & (page_size-1)) <= page_size - 15;
}

bool trace(const Memory& memory, Va start, Va pc, Path& path) {
    bool leaf = false;
    for (unsigned i=0; i<32; ++i) {
        if (!same_page(pc,start) || pc == start) return false;
        auto d = decode(memory,pc);
        ++path.cost;
        pc = d.next;
        switch (d.op) {
        case Op::Call:
            if (path.return_pc || d.dst.kind != Kind::Imm) return false;
            path.return_pc = pc;
            leaf = true;
            pc = d.dst.imm;
            break;
        case Op::Ret:
            if (!leaf || d.src.kind != Kind::None) return false;
            leaf = false;
            pc = path.return_pc;
            break;
        case Op::Jmp:
            if (leaf || d.dst.kind != Kind::Imm) return false;
            pc = d.dst.imm;
            break;
        case Op::Jcc:
            if (leaf || !predicate(d) || path.ops.empty()) return false;
            // Accept both a taken and a fall-through back edge.
            if (d.next == start) {
                d.cc ^= 1;
                std::swap(d.dst.imm,d.next);
            }
            if (d.dst.imm != start || d.next == start) return false;
            path.latch = d;
            return true;
        default:
            if (!registers_only(d) || ends_block(d)) return false;
            path.ops.push_back(d);
        }
    }
    return false;
}
} // namespace

std::optional<CallRegion> analyze_calls(const Memory& memory, std::span<const Decoded> head) {
    if (head.size() < 2 || !predicate(head.back()) || !compare(head[head.size()-2])) return {};
    const auto start = head.front().rip;
    const auto& branch = head.back();
    if (!same_page(branch.next,start) || !same_page(branch.dst.imm,start) ||
        !std::ranges::all_of(head,registers_only)) return {};
    Path a,b;
    try {
        // Avoid walking arbitrary successors on cold forward branches.
        std::uint8_t first{}, second{};
        memory.fetch(branch.next,&first,1);
        memory.fetch(branch.dst.imm,&second,1);
        if (first != 0xe8 && second != 0xe8) return {};
        if (!trace(memory,start,branch.next,a) || !trace(memory,start,branch.dst.imm,b)) return {};
    } catch (const std::runtime_error&) {
        return {}; // No speculative decode errors escape.
    }
    if (a.latch.rip != b.latch.rip || (!a.return_pc && !b.return_pc)) return {};
    // The same guest PC on this page is covered by the same SMC tag.
    std::size_t shared = 0;
    while (shared < std::min(a.ops.size(),b.ops.size()) &&
           a.ops[a.ops.size()-1-shared].rip == b.ops[b.ops.size()-1-shared].rip) ++shared;
    if (!shared) return {};
    CallRegion r;
    r.condition = branch.cc;
    r.return_pc = {a.return_pc,b.return_pc};
    r.cost = {unsigned(head.size())+a.cost,unsigned(head.size())+b.cost};
    // The branch is replaced by the two arms and the latch. Allocate
    // once, including the common suffix just once.
    r.code.reserve(head.size() + a.ops.size() - shared + b.ops.size());
    r.code.insert(r.code.end(),head.begin(),head.end()-1);
    r.fall = r.code.size();
    r.code.insert(r.code.end(),a.ops.begin(),a.ops.end()-shared);
    r.taken = r.code.size();
    r.code.insert(r.code.end(),b.ops.begin(),b.ops.end());
    r.join = r.code.size()-shared;
    r.code.push_back(a.latch);
    return r;
}

} // namespace transmute::win64::jit
