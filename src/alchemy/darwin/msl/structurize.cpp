#include "structurize.hpp"
#include "prelude.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

// Structurizer (owner: A6). See structurize.hpp.
namespace alchemy::msl::detail {
namespace {

using ir::BasicBlock;
using ir::Function;
using ir::Opcode;
using ir::Value;

Value* terminator(BasicBlock* block) { return block->instructions.back(); }

bool is_phi(const Value* v) { return v->kind == Value::Kind::instruction && v->op == Opcode::phi; }

class Structurizer {
public:
    Structurizer(ir::Module& module, Function& function) : m_(module), f_(function) {}

    StructuredCfg run() {
        const bool timing = !detail::environment("ALCHEMY_MSL_TIMING").empty();
        auto t0 = std::chrono::steady_clock::now();
        auto mark = [&](const char* stage) {
            if (!timing) return;
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (ms >= 50.0) std::fprintf(stderr, "alchemy-msl structurize[%s]: %s=%.1fms (blocks=%zu)\n", f_.name.c_str(), stage, ms, f_.blocks.size());
            t0 = t1;
        };
        normalise_switches();
        normalise_branches();
        remove_unreachable();
        mark("prep");
        canonicalise_loops();
        split_switch_loop_headers();
        mark("loops");
        const auto dup_rounds = duplicate_shared_tails();
        if (timing) {
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (ms >= 50.0) std::fprintf(stderr, "alchemy-msl structurize[%s]: dup=%.1fms (blocks=%zu, rounds=%d)\n", f_.name.c_str(), ms, f_.blocks.size(), dup_rounds);
            t0 = t1;
        }
        structure_selections();
        mark("sel");
        analyse();
        StructuredCfg result;
        result.order = rpo_;
        // Blocks no edge reaches (unreachable merges) follow their header.
        for (auto& [header, merge] : merges_) {
            for (auto* block : {merge.merge, merge.continue_target}) {
                if (!block || index_.count(block)) continue;
                auto at = std::find(result.order.begin(), result.order.end(), header);
                result.order.insert(at + 1, block);
                index_[block] = -1;
            }
        }
        result.merges = merges_;
        result.demoted = find_demotions();
        mark("demote");
        result.clone_of = clone_of_;
        return result;
    }

private:
    ir::Module& m_;
    Function& f_;
    std::map<BasicBlock*, Merge> merges_;
    std::unordered_set<BasicBlock*> claimed_blocks_;
    std::unordered_map<BasicBlock*, std::vector<BasicBlock*>> merge_to_headers_;
    std::vector<BasicBlock*> rpo_;
    std::unordered_map<BasicBlock*, int> index_;     // RPO index (plus incremental join blocks)
    std::vector<int> idom_;                           // by index_
    std::vector<int> dom_in_, dom_out_;               // Euler tour for O(1) dominates()
    std::size_t base_dom_n_{};                        // indices >= base_dom_n_ are incremental leaf joins
    void record_merge(BasicBlock* header, Merge m) {
        if (m.merge) {
            claimed_blocks_.insert(m.merge);
            merge_to_headers_[m.merge].push_back(header);
        }
        if (m.continue_target) claimed_blocks_.insert(m.continue_target);
        merges_[header] = m;
    }
    std::uint32_t counter_{};
    std::uint64_t generation_{};                      // bumped on every CFG edit
    // ALCHEMY_MSL_STRUCTURIZE_TRACE: one stderr line per tail duplication / funnel.
    const bool trace_ = !detail::environment("ALCHEMY_MSL_STRUCTURIZE_TRACE").empty();
    void cfg_changed() {
        f_.compute_cfg();
        ++generation_;
    }

    // ---- IR editing ----------------------------------------------------------------------
    BasicBlock* new_block(const std::string& hint) {
        auto* block = m_.make<BasicBlock>();
        block->kind = Value::Kind::block;
        block->name = "alchemy." + hint + "." + std::to_string(counter_++);
        block->type = m_.primitive(ir::Type::Kind::label);
        block->function = &f_;
        f_.blocks.push_back(block);
        return block;
    }
    Value* new_instruction(BasicBlock* block, Opcode op, const ir::Type* type) {
        auto* v = m_.make<Value>();
        v->kind = Value::Kind::instruction;
        v->op = op;
        v->type = type;
        v->parent = block;
        return v;
    }
    void add_branch(BasicBlock* block, BasicBlock* target) {
        auto* br = new_instruction(block, Opcode::br, m_.primitive(ir::Type::Kind::void_));
        br->targets.push_back(target);
        block->instructions.push_back(br);
    }
    void add_conditional(BasicBlock* block, Value* condition, BasicBlock* yes, BasicBlock* no) {
        auto* br = new_instruction(block, Opcode::br, m_.primitive(ir::Type::Kind::void_));
        br->operands.push_back(condition);
        br->targets = {yes, no};
        block->instructions.push_back(br);
    }
    Value* add_compare(BasicBlock* block, Value* a, Value* b) {
        auto* compare = new_instruction(block, Opcode::icmp, m_.integer(1));
        compare->predicate = ir::Predicate::eq;
        compare->operands = {a, b};
        block->instructions.push_back(compare);
        return compare;
    }
    static void replace_target(BasicBlock* pred, BasicBlock* from, BasicBlock* to) {
        for (auto*& target : terminator(pred)->targets) if (target == from) target = to;
    }
    // Moves the phi entries of `block` coming from `from` to come from `to`.
    static void rename_incoming(BasicBlock* block, BasicBlock* from, BasicBlock* to) {
        for (auto* v : block->instructions) {
            if (!is_phi(v)) break;
            for (auto*& incoming : v->targets) if (incoming == from) incoming = to;
        }
    }

    // Routes the edges preds -> target through a new block; phi entries of
    // target from those preds merge into phis of the new block.
    BasicBlock* redirect(const std::vector<BasicBlock*>& preds, BasicBlock* target, const std::string& hint,
                         bool recompute_cfg = true) {
        auto* block = new_block(hint);
        for (auto* pred : preds) replace_target(pred, target, block);
        std::vector<Value*> new_phis;
        for (auto* v : target->instructions) {
            if (!is_phi(v)) break;
            std::vector<Value*> values;
            std::vector<BasicBlock*> blocks;
            for (std::size_t i = 0; i < v->targets.size();) {
                if (std::find(preds.begin(), preds.end(), v->targets[i]) != preds.end()) {
                    values.push_back(v->operands[i]);
                    blocks.push_back(v->targets[i]);
                    v->operands.erase(v->operands.begin() + static_cast<std::ptrdiff_t>(i));
                    v->targets.erase(v->targets.begin() + static_cast<std::ptrdiff_t>(i));
                    continue;
                }
                ++i;
            }
            if (values.empty()) continue;
            Value* incoming = values[0];
            if (std::any_of(values.begin(), values.end(), [&](Value* x) { return x != values[0]; })) {
                auto* phi = new_instruction(block, Opcode::phi, v->type);
                phi->operands = values;
                phi->targets = blocks;
                new_phis.push_back(phi);
                incoming = phi;
            }
            v->operands.push_back(incoming);
            v->targets.push_back(block);
        }
        block->instructions = new_phis;
        add_branch(block, target);
        if (recompute_cfg) {
            cfg_changed();
        } else {
            std::unordered_set<BasicBlock*> pred_set(preds.begin(), preds.end());
            block->predecessors.clear();
            for (auto* pred : preds) {
                for (auto*& s : pred->successors) if (s == target) s = block;
                if (std::find(block->predecessors.begin(), block->predecessors.end(), pred) == block->predecessors.end())
                    block->predecessors.push_back(pred);
            }
            block->successors = {target};
            target->predecessors.erase(
                std::remove_if(target->predecessors.begin(), target->predecessors.end(),
                               [&](BasicBlock* p) { return pred_set.count(p) != 0; }),
                target->predecessors.end());
            target->predecessors.push_back(block);
        }
        return block;
    }

    // ---- preparation ------------------------------------------------------------------------
    static bool is_selection_term(const Value* t) {
        return (t->op == Opcode::br && t->targets.size() == 2) || t->op == Opcode::switch_;
    }

    static void dedup_switch_phis(BasicBlock* block, const std::set<BasicBlock*>& targets) {
        for (auto* target : targets) {
            for (auto* v : target->instructions) {
                if (!is_phi(v)) break;
                bool seen = false;
                for (std::size_t i = 0; i < v->targets.size();) {
                    if (v->targets[i] != block) { ++i; continue; }
                    if (seen) {
                        v->operands.erase(v->operands.begin() + static_cast<std::ptrdiff_t>(i));
                        v->targets.erase(v->targets.begin() + static_cast<std::ptrdiff_t>(i));
                        continue;
                    }
                    seen = true;
                    ++i;
                }
            }
        }
    }

    // Lower a single switch block into a linear conditional-branch chain.
    void lower_one_switch(BasicBlock* block) {
        auto* sw = terminator(block);
        if (sw->op != Opcode::switch_) return;
        block->instructions.pop_back();
        auto* value = sw->operands[0];
        auto* fallback = sw->targets[0];
        auto* current = block;
        const auto cases = sw->operands.size() - 1;
        if (cases == 0) {
            add_branch(block, fallback);
            cfg_changed();
            return;
        }
        std::map<Value*, Value*> incoming;   // phi -> value from block
        std::set<BasicBlock*> targets(sw->targets.begin(), sw->targets.end());
        for (auto* target : targets) {
            for (auto* v : target->instructions) {
                if (!is_phi(v)) break;
                for (std::size_t i = 0; i < v->targets.size();) {
                    if (v->targets[i] != block) { ++i; continue; }
                    incoming.emplace(v, v->operands[i]);
                    v->operands.erase(v->operands.begin() + static_cast<std::ptrdiff_t>(i));
                    v->targets.erase(v->targets.begin() + static_cast<std::ptrdiff_t>(i));
                }
            }
        }
        std::vector<std::pair<BasicBlock*, std::vector<Value*>>> groups;
        for (std::size_t c = 0; c < cases; ++c) {
            auto* target = sw->targets[c + 1];
            if (target == fallback) continue;
            auto found = std::find_if(groups.begin(), groups.end(), [&](auto& g) { return g.first == target; });
            if (found == groups.end()) groups.push_back({target, {sw->operands[c + 1]}});
            else found->second.push_back(sw->operands[c + 1]);
        }
        if (!groups.empty() && fallback->instructions.size() == 1 &&
            fallback->instructions.front()->op == Opcode::unreachable) {
            fallback = groups.back().first;
            groups.pop_back();
        }
        std::set<BasicBlock*> chain = {block};
        if (groups.empty()) add_branch(block, fallback);
        for (std::size_t g = 0; g < groups.size(); ++g) {
            auto* target = groups[g].first;
            Value* compare = nullptr;
            for (auto* constant : groups[g].second) {
                auto* equal = add_compare(current, value, constant);
                if (!compare) {
                    compare = equal;
                    continue;
                }
                auto* either = new_instruction(current, Opcode::or_, m_.integer(1));
                either->operands = {compare, equal};
                current->instructions.push_back(either);
                compare = either;
            }
            BasicBlock* next = g + 1 < groups.size() ? new_block("switch") : fallback;
            add_conditional(current, compare, target, next);
            current = next;
            if (g + 1 < groups.size()) chain.insert(next);
        }
        cfg_changed();
        for (auto* target : targets) {
            for (auto* v : target->instructions) {
                if (!is_phi(v)) break;
                const auto found = incoming.find(v);
                if (found == incoming.end()) throw std::logic_error("switch target phi without an entry for the switch");
                std::set<BasicBlock*> added;
                for (auto* pred : target->predecessors) {
                    if (!chain.count(pred) || !added.insert(pred).second) continue;
                    v->operands.push_back(found->second);
                    v->targets.push_back(pred);
                }
            }
        }
    }

    // Keep native SPIR-V OpSwitch whenever possible (huge multi-way switches
    // stay depth-1 instead of becoming deep nested if-else chains).
    void normalise_switches() {
        const auto blocks = f_.blocks;
        for (auto* block : blocks) {
            auto* sw = terminator(block);
            if (sw->op != Opcode::switch_) continue;
            const auto* sel_ty = sw->operands[0]->type;
            if (!sel_ty || !sel_ty->is_int() || sel_ty->bits == 1 || sel_ty->bits > 64) {
                lower_one_switch(block);
                continue;
            }
            std::set<BasicBlock*> all_targets(sw->targets.begin(), sw->targets.end());
            dedup_switch_phis(block, all_targets);
            // Strip cases whose target already equals the default target.
            auto* fallback = sw->targets[0];
            std::vector<Value*> new_ops = {sw->operands[0]};
            std::vector<BasicBlock*> new_targets = {fallback};
            for (std::size_t c = 1; c < sw->operands.size(); ++c) {
                if (sw->targets[c] == fallback) continue;
                new_ops.push_back(sw->operands[c]);
                new_targets.push_back(sw->targets[c]);
            }
            // Exhaustive switch with an unreachable default: promote one case target to default.
            if (new_targets.size() > 1 && fallback->instructions.size() == 1 &&
                fallback->instructions.front()->op == Opcode::unreachable) {
                auto* promoted = new_targets.back();
                std::vector<Value*> ops2 = {sw->operands[0]};
                std::vector<BasicBlock*> tgts2 = {promoted};
                for (std::size_t c = 1; c < new_ops.size(); ++c) {
                    if (new_targets[c] == promoted) continue;
                    ops2.push_back(new_ops[c]);
                    tgts2.push_back(new_targets[c]);
                }
                new_ops = std::move(ops2);
                new_targets = std::move(tgts2);
            }
            sw->operands = std::move(new_ops);
            sw->targets = std::move(new_targets);
            // Degenerate 0-case or 1-case switches lower to plain br.
            if (sw->targets.size() <= 2) {
                lower_one_switch(block);
            }
        }
        cfg_changed();
    }

    // SPIR-V OpLoopMerge may only precede OpBranch or OpBranchConditional, never OpSwitch.
    // Split any loop header ending in a switch into [phis + br body] -> [non-phis + switch].
    void split_switch_loop_headers() {
        bool any = false;
        for (auto& [header, merge] : merges_) {
            if (merge.kind != Merge::Kind::loop) continue;
            if (terminator(header)->op != Opcode::switch_) continue;
            auto* body = new_block("loopsw");
            std::size_t first_non_phi = 0;
            while (first_non_phi < header->instructions.size() && is_phi(header->instructions[first_non_phi]))
                ++first_non_phi;
            for (std::size_t i = first_non_phi; i < header->instructions.size(); ++i) {
                auto* v = header->instructions[i];
                v->parent = body;
                body->instructions.push_back(v);
            }
            header->instructions.resize(first_non_phi);
            const std::set<BasicBlock*> succs(header->successors.begin(), header->successors.end());
            for (auto* s : succs) rename_incoming(s, header, body);
            add_branch(header, body);
            any = true;
        }
        if (any) cfg_changed();
    }

    void normalise_branches() {
        for (auto* block : f_.blocks) {
            auto* t = terminator(block);
            if (t->op == Opcode::br && t->targets.size() == 2 && t->targets[0] == t->targets[1]) {
                t->operands.clear();
                t->targets.pop_back();
            }
        }
        cfg_changed();
        // One phi entry per predecessor.
        for (auto* block : f_.blocks) {
            for (auto* v : block->instructions) {
                if (!is_phi(v)) break;
                std::vector<Value*> values;
                std::vector<BasicBlock*> blocks;
                for (std::size_t i = 0; i < v->targets.size(); ++i) {
                    if (std::find(blocks.begin(), blocks.end(), v->targets[i]) != blocks.end()) continue;
                    values.push_back(v->operands[i]);
                    blocks.push_back(v->targets[i]);
                }
                v->operands = values;
                v->targets = blocks;
            }
        }
    }

    void remove_unreachable() {
        std::set<BasicBlock*> reached;
        std::vector<BasicBlock*> stack = {f_.blocks.front()};
        while (!stack.empty()) {
            auto* b = stack.back();
            stack.pop_back();
            if (!reached.insert(b).second) continue;
            for (auto* s : b->successors) stack.push_back(s);
        }
        std::vector<BasicBlock*> kept;
        for (auto* b : f_.blocks) if (reached.count(b)) kept.push_back(b);
        for (auto* b : kept) {
            for (auto* v : b->instructions) {
                if (!is_phi(v)) break;
                for (std::size_t i = 0; i < v->targets.size();) {
                    if (!reached.count(v->targets[i])) {
                        v->operands.erase(v->operands.begin() + static_cast<std::ptrdiff_t>(i));
                        v->targets.erase(v->targets.begin() + static_cast<std::ptrdiff_t>(i));
                        continue;
                    }
                    ++i;
                }
            }
        }
        f_.blocks = kept;
        cfg_changed();
    }

    // ---- analyses -----------------------------------------------------------------------
    void analyse() {
        cfg_changed();
        rpo_.clear();
        index_.clear();
        std::unordered_set<BasicBlock*> visited;
        visited.reserve(f_.blocks.size());
        std::vector<BasicBlock*> post;
        post.reserve(f_.blocks.size());
        std::vector<std::pair<BasicBlock*, std::size_t>> stack = {{f_.blocks.front(), 0}};
        visited.insert(f_.blocks.front());
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            if (next < block->successors.size()) {
                auto* s = block->successors[next++];
                if (visited.insert(s).second) stack.push_back({s, 0});
                continue;
            }
            post.push_back(block);
            stack.pop_back();
        }
        rpo_.assign(post.rbegin(), post.rend());
        for (std::size_t i = 0; i < rpo_.size(); ++i) index_[rpo_[i]] = static_cast<int>(i);
        // Cooper-Harvey-Kennedy dominators.
        idom_.assign(rpo_.size(), -1);
        idom_[0] = 0;
        bool changed = true;
        while (changed) {
            changed = false;
            for (std::size_t i = 1; i < rpo_.size(); ++i) {
                int candidate = -1;
                for (auto* pred : rpo_[i]->predecessors) {
                    const auto found = index_.find(pred);
                    if (found == index_.end() || idom_[found->second] < 0) continue;
                    candidate = candidate < 0 ? found->second : intersect(found->second, candidate);
                }
                if (candidate >= 0 && idom_[i] != candidate) {
                    idom_[i] = candidate;
                    changed = true;
                }
            }
        }
        // Euler tour over the dominator tree for O(1) dominates().
        const std::size_t n = rpo_.size();
        base_dom_n_ = n;
        std::vector<std::vector<int>> children(n);
        for (std::size_t i = 1; i < n; ++i)
            if (idom_[i] >= 0) children[static_cast<std::size_t>(idom_[i])].push_back(static_cast<int>(i));
        dom_in_.assign(n, 0);
        dom_out_.assign(n, 0);
        int timer = 0;
        std::vector<std::pair<int, std::size_t>> dfs = {{0, 0}};
        dom_in_[0] = ++timer;
        while (!dfs.empty()) {
            auto& [u, idx] = dfs.back();
            const auto& ch = children[static_cast<std::size_t>(u)];
            if (idx < ch.size()) {
                const int v = ch[idx++];
                dom_in_[static_cast<std::size_t>(v)] = ++timer;
                dfs.push_back({v, 0});
            } else {
                dom_out_[static_cast<std::size_t>(u)] = timer;
                dfs.pop_back();
            }
        }
    }
    int intersect(int a, int b) const {
        while (a != b) {
            while (a > b) a = idom_[a];
            while (b > a) b = idom_[b];
        }
        return a;
    }
    bool dominates(BasicBlock* a, BasicBlock* b) const {
        if (a == b) return true;
        const auto ia = index_.find(a), ib = index_.find(b);
        if (ia == index_.end() || ib == index_.end()) return false;
        auto u = static_cast<std::size_t>(ia->second), v = static_cast<std::size_t>(ib->second);
        if (u >= base_dom_n_) return false;
        while (v >= base_dom_n_) {
            const int p = idom_[v];
            if (p < 0) return false;
            v = static_cast<std::size_t>(p);
        }
        return dom_in_[u] <= dom_in_[v] && dom_out_[v] <= dom_out_[u];
    }

    struct Loop {
        BasicBlock* header{};
        std::set<BasicBlock*> body;
    };
    std::vector<Loop> find_loops() {
        // Back edges by DFS; reject irreducible retreating edges.
        std::vector<Loop> loops;
        std::map<BasicBlock*, int> state;   // 1 on stack, 2 done
        std::map<BasicBlock*, std::vector<BasicBlock*>> latches;
        std::vector<std::pair<BasicBlock*, std::size_t>> stack = {{f_.blocks.front(), 0}};
        state[f_.blocks.front()] = 1;
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            if (next < block->successors.size()) {
                auto* s = block->successors[next++];
                const auto st = state[s];
                if (st == 0) {
                    state[s] = 1;
                    stack.push_back({s, 0});
                } else if (st == 1) {
                    if (!dominates(s, block))
                        throw std::runtime_error("irreducible control flow (a loop with several entries) is unsupported");
                    latches[s].push_back(block);
                }
                continue;
            }
            state[block] = 2;
            stack.pop_back();
        }
        for (auto& [header, sources] : latches) {
            Loop loop;
            loop.header = header;
            loop.body.insert(header);
            std::vector<BasicBlock*> work = sources;
            while (!work.empty()) {
                auto* b = work.back();
                work.pop_back();
                if (!loop.body.insert(b).second) continue;
                for (auto* p : b->predecessors) if (index_.count(p)) work.push_back(p);
            }
            loops.push_back(std::move(loop));
        }
        return loops;
    }

    void register_leaf(BasicBlock* block, BasicBlock* dom_parent) {
        const auto it = index_.find(dom_parent);
        const int parent_idx = it != index_.end() ? it->second : 0;
        const int idx = static_cast<int>(idom_.size());
        index_[block] = idx;
        idom_.push_back(parent_idx);
    }

    // ---- loops ----------------------------------------------------------------------------
    void canonicalise_loops() {
        analyse();
        auto loops = find_loops();
        if (loops.empty()) return;
        // Equal-sized loops can share an exit and a preheader. Their
        // processing order determines the order of incoming phi edges.
        std::sort(loops.begin(), loops.end(), [&](const Loop& a, const Loop& b) {
            if (a.body.size() != b.body.size()) return a.body.size() < b.body.size();
            return index_.at(a.header) < index_.at(b.header);
        });
        for (const auto& loop : loops) canonicalise(loop);
        cfg_changed();
    }

    void canonicalise(const Loop& loop) {
        auto* header = loop.header;
        // 1. Single continue block holding the only back edge.
        std::vector<BasicBlock*> latches;
        for (auto* p : header->predecessors) if (dominates(header, p)) latches.push_back(p);
        auto* continue_block = redirect(latches, header, "continue", /*recompute_cfg=*/false);
        register_leaf(continue_block, header);
        // 2. Header holds only phis and an unconditional branch to the body.
        auto* body_entry = new_block("body");
        register_leaf(body_entry, header);
        auto first = std::find_if(header->instructions.begin(), header->instructions.end(), [](Value* v) { return !is_phi(v); });
        body_entry->instructions.assign(first, header->instructions.end());
        header->instructions.erase(first, header->instructions.end());
        for (auto* v : body_entry->instructions) v->parent = body_entry;
        const auto old_succs = header->successors;
        for (auto* s : old_succs) {
            rename_incoming(s, header, body_entry);
            for (auto*& p : s->predecessors) if (p == header) p = body_entry;
        }
        add_branch(header, body_entry);
        header->successors = {body_entry};
        body_entry->predecessors = {header};
        body_entry->successors = old_succs;
        // 3. Exits through one merge block.
        std::unordered_set<BasicBlock*> body;
        body.insert(header);
        body.insert(body_entry);
        body.insert(continue_block);
        // Reverse BFS from continue_block stopping at header captures the exact
        // natural loop body, including blocks created inside by inner loops.
        {
            std::vector<BasicBlock*> rev_work = {continue_block};
            while (!rev_work.empty()) {
                auto* b = rev_work.back();
                rev_work.pop_back();
                if (b == header) continue;
                for (auto* p : b->predecessors)
                    if (dominates(header, p) && body.insert(p).second) rev_work.push_back(p);
            }
        }
        std::vector<std::pair<BasicBlock*, BasicBlock*>> exits;
        for (auto* b : body)
            for (auto* s : b->successors)
                if (!body.count(s)) exits.push_back({b, s});
        std::sort(exits.begin(), exits.end(), [&](auto& a, auto& b) {
            return std::pair(index_[a.first], index_[a.second]) < std::pair(index_[b.first], index_[b.second]); });
        std::vector<BasicBlock*> targets;
        for (auto& [from, to] : exits) if (std::find(targets.begin(), targets.end(), to) == targets.end()) targets.push_back(to);
        BasicBlock* merge = nullptr;
        if (targets.empty()) {
            merge = new_block("unreachable");
            auto* u = new_instruction(merge, Opcode::unreachable, m_.primitive(ir::Type::Kind::void_));
            merge->instructions.push_back(u);
            register_leaf(merge, header);
        } else if (targets.size() == 1 && std::all_of(targets[0]->predecessors.begin(), targets[0]->predecessors.end(),
                                                       [&](BasicBlock* p) { return body.count(p) != 0; }) &&
                   !claimed(targets[0])) {
            merge = targets[0];
        } else if (targets.size() == 1) {
            std::vector<BasicBlock*> sources;
            for (auto& [from, to] : exits) sources.push_back(from);
            merge = redirect(sources, targets[0], "merge", /*recompute_cfg=*/false);
            register_leaf(merge, header);
        } else {
            merge = funnel(exits, targets, "merge", /*recompute_cfg=*/false, header);
        }
        record_merge(header, {Merge::Kind::loop, merge, continue_block});
    }

    // Routes the edges `exits` (from -> to, every `to` in `targets`) through
    // one new block: one edge block per edge, a selector phi in the new block
    // and a dispatch chain from it to the original targets (whose phis take
    // their values through it). Returns the new block.
    BasicBlock* funnel(const std::vector<std::pair<BasicBlock*, BasicBlock*>>& exits,
                       const std::vector<BasicBlock*>& targets, const std::string& hint,
                       bool recompute_cfg = true, BasicBlock* dom_parent = nullptr) {
        BasicBlock* merge = nullptr;
        {
            merge = new_block(hint);
            if (!recompute_cfg && dom_parent) register_leaf(merge, dom_parent);
            auto* selector = new_instruction(merge, Opcode::phi, m_.integer(32));
            merge->instructions.push_back(selector);
            std::map<BasicBlock*, std::vector<std::pair<BasicBlock*, BasicBlock*>>> edges_by_target;   // target -> (edge block, from)
            for (auto& [from, to] : exits) {
                auto* edge = redirect({from}, to, "exit", /*recompute_cfg=*/false);
                if (!recompute_cfg && dom_parent) register_leaf(edge, dom_parent);
                // edge -> merge instead of edge -> to.
                const auto position = std::find(targets.begin(), targets.end(), to) - targets.begin();
                terminator(edge)->targets[0] = merge;
                edge->successors = {merge};
                to->predecessors.erase(
                    std::remove(to->predecessors.begin(), to->predecessors.end(), edge),
                    to->predecessors.end());
                merge->predecessors.push_back(edge);
                selector->operands.push_back(m_.constant_int(m_.integer(32), static_cast<std::uint64_t>(position)));
                selector->targets.push_back(edge);
                edges_by_target[to].push_back({edge, from});
            }
            // Phis of each target: their entries from edge blocks become merge
            // phis, fed through the dispatch block that reaches the target.
            std::vector<BasicBlock*> dispatch(targets.size(), nullptr);
            BasicBlock* current = merge;
            for (std::size_t t = 0; t < targets.size(); ++t) {
                dispatch[t] = current;
                if (t + 1 == targets.size()) {
                    add_branch(current, targets[t]);
                    current->successors = {targets[t]};
                    targets[t]->predecessors.push_back(current);
                    break;
                }
                auto* compare = add_compare(current, selector, m_.constant_int(m_.integer(32), t));
                auto* rest = new_block("dispatch");
                if (!recompute_cfg && dom_parent) register_leaf(rest, dom_parent);
                add_conditional(current, compare, targets[t], rest);
                current->successors = {targets[t], rest};
                targets[t]->predecessors.push_back(current);
                rest->predecessors = {current};
                current = rest;
            }
            for (std::size_t t = 0; t < targets.size(); ++t) {
                auto* target = targets[t];
                for (auto* v : target->instructions) {
                    if (!is_phi(v)) break;
                    auto* through = new_instruction(merge, Opcode::phi, v->type);
                    for (std::size_t i = 0; i < v->targets.size();) {
                        const auto& edges = edges_by_target[target];
                        const bool from_edge = std::any_of(edges.begin(), edges.end(),
                            [&](auto& e) { return e.first == v->targets[i]; });
                        if (!from_edge) { ++i; continue; }
                        through->operands.push_back(v->operands[i]);
                        through->targets.push_back(v->targets[i]);
                        v->operands.erase(v->operands.begin() + static_cast<std::ptrdiff_t>(i));
                        v->targets.erase(v->targets.begin() + static_cast<std::ptrdiff_t>(i));
                    }
                    // Edge blocks that go to other targets contribute undef.
                    for (auto* edge_block : selector->targets) {
                        if (std::find(through->targets.begin(), through->targets.end(), edge_block) != through->targets.end()) continue;
                        through->operands.push_back(m_.special(Value::Kind::constant_undef, v->type));
                        through->targets.push_back(edge_block);
                    }
                    merge->instructions.insert(merge->instructions.begin() + 1, through);
                    v->operands.push_back(through);
                    v->targets.push_back(dispatch[t]);
                }
            }
            if (recompute_cfg) cfg_changed();
        }
        return merge;
    }

    // A loop header `header` entered from inside a selection construct and
    // from outside it (clang threads a branch so that two arms of nested
    // selections reach the same loop, the others bypassing it): a loop
    // cannot be duplicated, so every entry into the loop and every edge that
    // bypasses it to the block where its paths rejoin (`rejoin`, the first
    // block after the loop entered from elsewhere) go through one funnel
    // block that dispatches to the loop or to `rejoin`. The selections then
    // merge at the funnel, and the funnel's own selection contains the loop.
    std::uint32_t funnels_{};
    bool funnel_loop_entry(BasicBlock* header) {
        // Funnels can feed further duplication; a bounded number keeps a CFG
        // this does not structure from looping.
        if (++funnels_ > 256) { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
        analyse();
        const auto found_loop = merges_.find(header);
        BasicBlock* continue_target = found_loop != merges_.end() ? found_loop->second.continue_target : nullptr;
        const auto [block_loop, parent_loop] = compute_block_loops();
        BasicBlock* outer = nullptr;
        if (const auto pit = parent_loop.find(header); pit != parent_loop.end()) {
            outer = pit->second;
        } else if (const auto bit = block_loop.find(header); bit != block_loop.end() && bit->second != header) {
            outer = bit->second;
        }
        // The selection that contains every entry: the nearest common
        // dominator of the entries that heads a two-way branch in the region.
        std::vector<BasicBlock*> entries;
        for (auto* p : header->predecessors)
            if (p != continue_target) entries.push_back(p);
        if (entries.empty()) { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
        int common = index_.at(entries.front());
        for (auto* p : entries) common = intersect(common, index_.at(p));
        BasicBlock* selection = rpo_[static_cast<std::size_t>(common)];
        while (true) {
            auto* t = terminator(selection);
            if (in_region(selection, outer) && is_selection_term(t) && !merges_.count(selection)) break;
            if (common == 0 || !in_region(selection, outer))
                { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
            common = idom_[static_cast<std::size_t>(common)];
            selection = rpo_[static_cast<std::size_t>(common)];
        }
        // Its merge: the paths that do not enter the loop meet the loop's
        // paths there (or nullptr when the other side exits `region`, e.g.
        // breaks/continues out of an enclosing loop).
        BasicBlock* rejoin = selection_merge(selection, outer);
        if (rejoin == header) { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
        // The loop's side: blocks reached from the header before the rejoin.
        std::unordered_set<BasicBlock*> loop_side;
        {
            std::vector<BasicBlock*> work = {header};
            while (!work.empty()) {
                auto* b = work.back();
                work.pop_back();
                if (b == rejoin || !in_region(b, outer) || !loop_side.insert(b).second) continue;
                for (auto* s : b->successors) work.push_back(s);
            }
        }
        // The selection's other side: blocks reached from it before the loop
        // and the rejoin; their edges into the rejoin (or out of `region` /
        // into function-exit blocks when rejoin is absent or an exit) are
        // funnelled too.
        const bool funnel_exits = !rejoin || rejoin->successors.empty();
        std::unordered_set<BasicBlock*> other_side;
        {
            std::vector<BasicBlock*> work = {selection};
            while (!work.empty()) {
                auto* b = work.back();
                work.pop_back();
                if (b == rejoin || b == header || !in_region(b, outer) || (funnel_exits && b->successors.empty()) ||
                    loop_side.count(b) || !other_side.insert(b).second)
                    continue;
                for (auto* s : b->successors) work.push_back(s);
            }
        }
        // Every edge from the other side into the loop's side (the loop
        // header, and blocks after the loop that the other side also
        // reaches) or into the rejoin (or leaving `region` / returning when
        // rejoin is absent or an exit) goes through the funnel.
        std::vector<std::pair<BasicBlock*, BasicBlock*>> edges;
        for (auto* p : entries)
            if (!other_side.count(p)) edges.push_back({p, header});
        for (auto* u : other_side) {
            for (auto* s : u->successors) {
                const bool leaving = (rejoin && s == rejoin) ||
                                     (funnel_exits && (!in_region(s, outer) || s->successors.empty()));
                if (!leaving && !loop_side.count(s)) continue;
                edges.push_back({u, s});
            }
        }
        if (edges.size() <= 1) { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
        std::sort(edges.begin(), edges.end(), [&](auto& a, auto& b) {
            return std::pair(index_[a.first], index_[a.second]) < std::pair(index_[b.first], index_[b.second]); });
        // The target order determines the selector constants and the order
        // of the funnel's phis. Use sorted edges, not pointer order in other_side.
        std::vector<BasicBlock*> targets = {header};
        for (auto& [from, to] : edges)
            if (std::find(targets.begin(), targets.end(), to) == targets.end()) targets.push_back(to);
        if (targets.size() < 2) { if (trace_) std::fprintf(stderr, "alchemy-msl structurize: no funnel for %s (line %d)\n", header->name.c_str(), __LINE__); return false; }
        funnel(edges, targets, "funnel");
        return true;
    }

    bool claimed(BasicBlock* block) const {
        return claimed_blocks_.count(block) != 0;
    }

    // ---- selections -------------------------------------------------------------------------
    // O(1) region membership: `owner == nullptr` is the full reachable function;
    // otherwise the body of loop `owner` excluding `owner` and its continue block.
    bool in_region(BasicBlock* b, BasicBlock* owner) const {
        if (!owner) return index_.count(b) != 0;
        const auto it = merges_.find(owner);
        if (it == merges_.end()) return false;
        const auto& lm = it->second;
        return b != owner && b != lm.continue_target &&
               dominates(owner, b) && !dominates(lm.merge, b);
    }

    // O(N) single-pass innermost loop mapping + loop-nesting parent map.
    std::pair<std::unordered_map<BasicBlock*, BasicBlock*>, std::unordered_map<BasicBlock*, BasicBlock*>>
    compute_block_loops() const {
        std::unordered_map<BasicBlock*, BasicBlock*> block_loop;
        std::unordered_map<BasicBlock*, BasicBlock*> parent_loop;
        block_loop.reserve(rpo_.size());
        std::vector<BasicBlock*> arr(rpo_.size(), nullptr);
        for (std::size_t i = 0; i < rpo_.size(); ++i) {
            auto* b = rpo_[i];
            BasicBlock* cur = i == 0 ? nullptr : arr[static_cast<std::size_t>(idom_[i])];
            while (cur) {
                const auto& lm = merges_.at(cur);
                if (b == lm.merge || dominates(lm.merge, b)) cur = parent_loop[cur];
                else break;
            }
            const auto it = merges_.find(b);
            if (it != merges_.end() && it->second.kind == Merge::Kind::loop &&
                !dominates(it->second.merge, b)) {
                parent_loop[b] = cur;
                cur = b;
            }
            arr[i] = cur;
            if (cur) block_loop[b] = cur;
        }
        return {std::move(block_loop), std::move(parent_loop)};
    }

    // Post-dominator tree of a region (exits are virtual), computed once per
    // (owner, CFG generation): the tail duplication and selection passes ask
    // for the immediate post-dominator of every header of a region.
    struct PostDominators {
        std::uint64_t generation{~std::uint64_t{0}};
        BasicBlock* owner{nullptr};
        std::vector<BasicBlock*> nodes;
        std::unordered_map<BasicBlock*, int> id;
        std::vector<int> ipdom;   // index into nodes, or -1 (virtual exit / none)
    };
    std::vector<PostDominators> pdom_cache_;

    const PostDominators& post_dominators(BasicBlock* owner) {
        for (auto& cached : pdom_cache_)
            if (cached.generation == generation_ && cached.owner == owner) return cached;
        if (pdom_cache_.size() >= 16) pdom_cache_.erase(pdom_cache_.begin());
        PostDominators p;
        p.generation = generation_;
        p.owner = owner;
        if (!owner) {
            p.nodes.assign(rpo_.rbegin(), rpo_.rend());
        } else {
            for (auto it = rpo_.rbegin(); it != rpo_.rend(); ++it)
                if (in_region(*it, owner)) p.nodes.push_back(*it);
        }
        const int n = static_cast<int>(p.nodes.size());
        p.id.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) p.id[p.nodes[static_cast<std::size_t>(i)]] = i;
        // Early returns do not decide merges: a conditional edge into a block
        // that ends the function (`if (c) return;`, discard) is left out when
        // the block has another way on, so the selection merges where the
        // paths that keep going rejoin. Otherwise every header would merge at
        // the shared return block and the rest of the function would be
        // duplicated per early return (the return block itself is duplicated
        // instead, which is cheap).
        std::vector<std::vector<int>> successors(static_cast<std::size_t>(n));
        std::vector<std::vector<int>> rev_succ(static_cast<std::size_t>(n + 1));
        for (int i = 0; i < n; ++i) {
            auto* b = p.nodes[static_cast<std::size_t>(i)];
            std::vector<BasicBlock*> list;
            for (auto* s : b->successors) if (!s->successors.empty()) list.push_back(s);
            if (list.empty()) list = b->successors;
            bool leaves = b->successors.empty();
            for (auto* s : list) {
                const auto found = p.id.find(s);
                if (found == p.id.end()) leaves = true;
                else {
                    successors[static_cast<std::size_t>(i)].push_back(found->second);
                    rev_succ[static_cast<std::size_t>(found->second)].push_back(i);
                }
            }
            if (leaves) {
                successors[static_cast<std::size_t>(i)].push_back(n);
                rev_succ[static_cast<std::size_t>(n)].push_back(i);
            }
        }
        // Iterative reverse-CFG RPO from virtual exit node `n`, then O(N)
        // Cooper-Harvey-Kennedy immediate post-dominators.
        std::vector<int> postorder;
        postorder.reserve(static_cast<std::size_t>(n + 1));
        std::vector<bool> seen(static_cast<std::size_t>(n + 1), false);
        std::vector<std::pair<int, std::size_t>> stack;
        seen[static_cast<std::size_t>(n)] = true;
        stack.push_back({n, 0});
        while (!stack.empty()) {
            auto& [u, idx] = stack.back();
            const auto& edges = rev_succ[static_cast<std::size_t>(u)];
            if (idx < edges.size()) {
                const int v = edges[idx++];
                if (!seen[static_cast<std::size_t>(v)]) {
                    seen[static_cast<std::size_t>(v)] = true;
                    stack.push_back({v, 0});
                }
            } else {
                postorder.push_back(u);
                stack.pop_back();
            }
        }
        std::reverse(postorder.begin(), postorder.end());
        const int m = static_cast<int>(postorder.size());
        std::vector<int> rev_idx(static_cast<std::size_t>(n + 1), -1);
        for (int r = 0; r < m; ++r) rev_idx[static_cast<std::size_t>(postorder[static_cast<std::size_t>(r)])] = r;
        std::vector<int> ripdom(static_cast<std::size_t>(m), -1);
        ripdom[0] = 0;
        auto r_intersect = [&](int a, int b) {
            while (a != b) {
                while (a > b) a = ripdom[static_cast<std::size_t>(a)];
                while (b > a) b = ripdom[static_cast<std::size_t>(b)];
            }
            return a;
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (int r = 1; r < m; ++r) {
                const int u = postorder[static_cast<std::size_t>(r)];
                int next = -1;
                for (const int s : successors[static_cast<std::size_t>(u)]) {
                    const int sr = rev_idx[static_cast<std::size_t>(s)];
                    if (sr < 0 || ripdom[static_cast<std::size_t>(sr)] < 0) continue;
                    next = next < 0 ? sr : r_intersect(sr, next);
                }
                if (next != ripdom[static_cast<std::size_t>(r)]) {
                    ripdom[static_cast<std::size_t>(r)] = next;
                    changed = true;
                }
            }
        }
        p.ipdom.assign(static_cast<std::size_t>(n), -1);
        for (int r = 1; r < m; ++r) {
            const int u = postorder[static_cast<std::size_t>(r)];
            const int d = ripdom[static_cast<std::size_t>(r)];
            if (d > 0) p.ipdom[static_cast<std::size_t>(u)] = postorder[static_cast<std::size_t>(d)];
        }
        pdom_cache_.push_back(std::move(p));
        return pdom_cache_.back();
    }

    // Immediate post-dominator of `block` in `owner`'s region (exits are virtual).
    BasicBlock* region_ipdom(BasicBlock* block, BasicBlock* owner) {
        const auto& p = post_dominators(owner);
        const auto found = p.id.find(block);
        if (found == p.id.end()) return nullptr;
        const int best = p.ipdom[static_cast<std::size_t>(found->second)];
        return best < 0 ? nullptr : p.nodes[static_cast<std::size_t>(best)];
    }

    // The merge of the selection headed by `block`: its immediate
    // post-dominator in the region, unless that is a block ending the
    // function (or none), as when one arm leaves through a chain of blocks
    // into the shared return block: then the first block reachable from the
    // header that the header does not dominate (where the arm that keeps
    // going rejoins code from outside) becomes the merge, through a join
    // block, instead of duplicating everything after it per early exit.
    // True when `merge` is the merge of a construct that contains `block`.
    bool encloses_with_merge(BasicBlock* merge, BasicBlock* block) {
        const auto found = merge_to_headers_.find(merge);
        if (found == merge_to_headers_.end()) return false;
        for (auto* header : found->second)
            if (header != block && dominates(header, block) && !dominates(merge, block))
                return true;
        return false;
    }

    BasicBlock* switch_loop_merge(BasicBlock* block, BasicBlock* loop_owner) const {
        if (!loop_owner) return nullptr;
        const auto lm = merges_.find(loop_owner);
        if (lm == merges_.end() || !lm->second.continue_target) return nullptr;
        auto* cont = lm->second.continue_target;
        // Restrict to the subgraph of `loop_owner`'s region dominated by `block`,
        // and treat only edges into `cont` as exits (ignoring `break`/`return`).
        std::vector<BasicBlock*> nodes;
        for (auto* b : rpo_)
            if (in_region(b, loop_owner) && dominates(block, b)) nodes.push_back(b);
        const int n = static_cast<int>(nodes.size());
        if (n <= 1) return nullptr;
        std::unordered_map<BasicBlock*, int> id;
        id.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) id[nodes[static_cast<std::size_t>(i)]] = i;
        const auto blk_it = id.find(block);
        if (blk_it == id.end()) return nullptr;
        std::vector<std::vector<int>> succs(static_cast<std::size_t>(n));
        std::vector<std::vector<int>> rev_succ(static_cast<std::size_t>(n + 1));
        for (int i = 0; i < n; ++i) {
            auto* b = nodes[static_cast<std::size_t>(i)];
            for (auto* s : b->successors) {
                if (s == cont) {
                    succs[static_cast<std::size_t>(i)].push_back(n);
                    rev_succ[static_cast<std::size_t>(n)].push_back(i);
                } else {
                    const auto found = id.find(s);
                    if (found != id.end()) {
                        succs[static_cast<std::size_t>(i)].push_back(found->second);
                        rev_succ[static_cast<std::size_t>(found->second)].push_back(i);
                    }
                }
            }
        }
        std::vector<int> postorder;
        postorder.reserve(static_cast<std::size_t>(n + 1));
        std::vector<bool> seen(static_cast<std::size_t>(n + 1), false);
        std::vector<std::pair<int, std::size_t>> stack;
        seen[static_cast<std::size_t>(n)] = true;
        stack.push_back({n, 0});
        while (!stack.empty()) {
            auto& [u, idx] = stack.back();
            const auto& edges = rev_succ[static_cast<std::size_t>(u)];
            if (idx < edges.size()) {
                const int v = edges[idx++];
                if (!seen[static_cast<std::size_t>(v)]) {
                    seen[static_cast<std::size_t>(v)] = true;
                    stack.push_back({v, 0});
                }
            } else {
                postorder.push_back(u);
                stack.pop_back();
            }
        }
        std::reverse(postorder.begin(), postorder.end());
        const int m = static_cast<int>(postorder.size());
        std::vector<int> rev_idx(static_cast<std::size_t>(n + 1), -1);
        for (int r = 0; r < m; ++r) rev_idx[static_cast<std::size_t>(postorder[static_cast<std::size_t>(r)])] = r;
        const int br = rev_idx[static_cast<std::size_t>(blk_it->second)];
        if (br <= 0) return nullptr;
        std::vector<int> ripdom(static_cast<std::size_t>(m), -1);
        ripdom[0] = 0;
        auto r_intersect = [&](int a, int b) {
            while (a != b) {
                while (a > b) a = ripdom[static_cast<std::size_t>(a)];
                while (b > a) b = ripdom[static_cast<std::size_t>(b)];
            }
            return a;
        };
        bool changed = true;
        while (changed) {
            changed = false;
            for (int r = 1; r < m; ++r) {
                const int u = postorder[static_cast<std::size_t>(r)];
                int next = -1;
                for (const int s : succs[static_cast<std::size_t>(u)]) {
                    const int sr = rev_idx[static_cast<std::size_t>(s)];
                    if (sr < 0 || ripdom[static_cast<std::size_t>(sr)] < 0) continue;
                    next = next < 0 ? sr : r_intersect(sr, next);
                }
                if (next != ripdom[static_cast<std::size_t>(r)]) {
                    ripdom[static_cast<std::size_t>(r)] = next;
                    changed = true;
                }
            }
        }
        const int d = ripdom[static_cast<std::size_t>(br)];
        if (d <= 0) return nullptr;
        auto* candidate = nodes[static_cast<std::size_t>(postorder[static_cast<std::size_t>(d)])];
        return candidate == block ? nullptr : candidate;
    }

    BasicBlock* selection_merge(BasicBlock* block, BasicBlock* owner) {
        auto* merge = region_ipdom(block, owner);
        if (!merge && owner && terminator(block)->op == Opcode::switch_) {
            merge = switch_loop_merge(block, owner);
        }
        // Inside a loop, a missing merge comes from breaks, which the loop handles.
        const bool function_level = owner == nullptr;
        if (!function_level || (merge && !merge->successors.empty())) return merge;
        BasicBlock* best = nullptr;
        std::unordered_set<BasicBlock*> seen;
        std::vector<BasicBlock*> work(block->successors.begin(), block->successors.end());
        while (!work.empty()) {
            auto* b = work.back();
            work.pop_back();
            if (b == merge || !in_region(b, owner) || !seen.insert(b).second) continue;
            // An enclosing construct's merge bounds this one (keeps nesting).
            if (!dominates(block, b) || encloses_with_merge(b, block)) {
                if (!b->successors.empty() && index_.count(b) &&
                    (!best || index_.at(b) < index_.at(best)))
                    best = b;
                continue;
            }
            for (auto* s : b->successors) work.push_back(s);
        }
        return best ? best : merge;
    }

    void structure_selections() {
        analyse();
        const auto order = rpo_;
        const auto [block_loop, _] = compute_block_loops();
        // Incremental join blocks inserted in front of an original merge `target`
        // by an enclosing selection `outer`: target -> [{outer, join}].
        std::unordered_map<BasicBlock*, std::vector<std::pair<BasicBlock*, BasicBlock*>>> redirects;
        bool any_join = false;
        for (auto* block : order) {
            if (merges_.count(block)) continue;
            auto* t = terminator(block);
            if (!is_selection_term(t)) continue;
            const auto bl_it = block_loop.find(block);
            auto* loop = bl_it != block_loop.end() ? bl_it->second : nullptr;
            auto special = [&](BasicBlock* target) {
                if (!loop) return false;
                const auto& merge = merges_.at(loop);
                return target == merge.merge || target == merge.continue_target;
            };
            if (t->op == Opcode::br && (special(t->targets[0]) || special(t->targets[1]))) continue;
            auto* merge = selection_merge(block, loop);
            // If an enclosing selection already inserted a join block in front
            // of `merge`, follow it inward so inner selections nest before it.
            while (merge) {
                const auto rit = redirects.find(merge);
                if (rit == redirects.end()) break;
                BasicBlock* next = nullptr;
                for (const auto& [outer, join] : rit->second) {
                    if (outer != block && dominates(outer, block) && !dominates(merge, block)) {
                        next = join;
                        break;
                    }
                }
                if (!next) break;
                merge = next;
            }
            if (!merge) {
                merge = new_block("unreachable");
                merge->instructions.push_back(new_instruction(merge, Opcode::unreachable, m_.primitive(ir::Type::Kind::void_)));
            } else if (claimed(merge) || !dominates(block, merge) || merges_.count(merge)) {
                auto* orig_merge = merge;
                std::vector<BasicBlock*> preds;
                // Not a back edge into the merge (a loop header right after
                // the selection: its continue block keeps branching to it).
                for (auto* p : orig_merge->predecessors)
                    if (dominates(block, p) && !dominates(orig_merge, p)) preds.push_back(p);
                merge = redirect(preds, orig_merge, "join", /*recompute_cfg=*/false);
                int join_idom = index_.at(block);
                if (!preds.empty()) {
                    join_idom = index_.at(preds[0]);
                    for (std::size_t i = 1; i < preds.size(); ++i)
                        join_idom = intersect(join_idom, index_.at(preds[i]));
                }
                const int join_idx = static_cast<int>(idom_.size());
                index_[merge] = join_idx;
                idom_.push_back(join_idom);
                rpo_.push_back(merge);
                redirects[orig_merge].push_back({block, merge});
                any_join = true;
            }
            record_merge(block, {Merge::Kind::selection, merge, nullptr});
        }
        if (any_join) cfg_changed();
    }

    // ---- tail duplication ----------------------------------------------------------------
    std::map<Value*, Value*> clone_of_;
    Value* original(Value* v) const {
        const auto found = clone_of_.find(v);
        return found == clone_of_.end() ? v : found->second;
    }

    // A selection's construct is every block reachable from its header
    // before its merge; structured control flow needs the header to
    // dominate all of them. A block entered from outside as well is copied
    // for the edges inside the construct, until no such block remains.
    // Headers before the one that changed last stay as they were (a copy is
    // made for edges inside a construct, so it stays inside every enclosing
    // construct): each round resumes there, and a final full pass checks.
    int duplicate_shared_tails() {
        BasicBlock* resume = nullptr;
        for (int round = 0; round < 8192; ++round) {
            analyse();
            const auto [block_loop, _] = compute_block_loops();
            bool changed = false;
            BasicBlock* first_changed = nullptr;
            std::unordered_set<BasicBlock*> dirty;
            bool skipping = resume != nullptr && index_.count(resume);
            for (auto* block : rpo_) {
                if (skipping && block != resume) continue;
                skipping = false;
                if (dirty.count(block) || merges_.count(block)) continue;
                auto* t = terminator(block);
                if (!is_selection_term(t)) continue;
                const auto bl_it = block_loop.find(block);
                auto* loop_owner = bl_it != block_loop.end() ? bl_it->second : nullptr;
                if (loop_owner) {
                    const auto& lm = merges_.at(loop_owner);
                    if (t->op == Opcode::br) {
                        bool special = false;
                        for (auto* target : t->targets)
                            if (target == lm.merge || target == lm.continue_target) special = true;
                        if (special) continue;
                    }
                }
                auto* merge = selection_merge(block, loop_owner);
                if (merge && dirty.count(merge)) continue;
                // For a native OpSwitch, SPIR-V requires case constructs before
                // `merge` to be disjoint. If two distinct switch targets reach
                // the same non-loop block before `merge`, duplicate that shared
                // block off the second case so the flat OpSwitch stays intact;
                // only fall back to lowering the switch if a loop header or
                // direct switch target overlaps.
                if (t->op == Opcode::switch_) {
                    // SPIR-V OpSwitch targets (including default) must either
                    // equal `merge` or be dominated by the switch header (cannot
                    // directly target an enclosing loop's merge/continue block).
                    BasicBlock* exit_target = nullptr;
                    for (auto* target : t->targets) {
                        if (target != merge && !in_region(target, loop_owner)) {
                            exit_target = target;
                            break;
                        }
                    }
                    if (exit_target) {
                        if (!dirty.empty()) continue;
                        redirect({block}, exit_target, "swexit");
                        changed = true;
                        first_changed = block;
                        break;
                    }
                    std::unordered_map<BasicBlock*, BasicBlock*> owner_case;
                    const std::unordered_set<BasicBlock*> sw_targets(block->successors.begin(), block->successors.end());
                    BasicBlock* overlap_block = nullptr;
                    std::vector<BasicBlock*> overlap_preds;
                    for (auto* target : block->successors) {
                        if (target == merge || !in_region(target, loop_owner)) continue;
                        std::unordered_set<BasicBlock*> seen_case;
                        std::vector<BasicBlock*> w = {target};
                        while (!w.empty()) {
                            auto* b = w.back();
                            w.pop_back();
                            if (b == merge || !in_region(b, loop_owner) || !seen_case.insert(b).second) continue;
                            auto [it, ins] = owner_case.emplace(b, target);
                            if (!ins && it->second != target) {
                                overlap_block = b;
                                break;
                            }
                            for (auto* s : b->successors) w.push_back(s);
                        }
                        if (overlap_block) {
                            for (auto* p : overlap_block->predecessors)
                                if (p != overlap_block && seen_case.count(p)) overlap_preds.push_back(p);
                            break;
                        }
                    }
                    if (overlap_block) {
                        if (!dirty.empty()) continue;
                        if (trace_) {
                            std::fprintf(stderr, "alchemy-msl structurize: switch %s (%zu succs, merge=%s) overlap %s (loop=%d sw_tgt=%d opreds=%zu/%zu)\n",
                                         block->name.c_str(), block->successors.size(), merge ? merge->name.c_str() : "null",
                                         overlap_block->name.c_str(), (int)merges_.count(overlap_block), (int)sw_targets.count(overlap_block),
                                         overlap_preds.size(), overlap_block->predecessors.size());
                        }
                        std::size_t overlap_tail = 0;
                        if (block->successors.size() > 8 && !merges_.count(overlap_block) &&
                            !sw_targets.count(overlap_block) && !overlap_preds.empty() &&
                            overlap_preds.size() < overlap_block->predecessors.size()) {
                            std::unordered_set<BasicBlock*> seen_tail;
                            std::vector<BasicBlock*> tw = {overlap_block};
                            while (!tw.empty() && overlap_tail <= 4) {
                                auto* tb = tw.back();
                                tw.pop_back();
                                if (tb == merge || !in_region(tb, loop_owner) || !seen_tail.insert(tb).second) continue;
                                ++overlap_tail;
                                for (auto* s : tb->successors) tw.push_back(s);
                            }
                        }
                        if (overlap_tail > 0 && overlap_tail <= 4) {
                            duplicate(overlap_block, overlap_preds);
                        } else {
                            lower_one_switch(block);
                        }
                        changed = true;
                        first_changed = block;
                        break;
                    }
                }
                // The construct: blocks reachable from the header before the
                // merge. A block in it entered from outside (not dominated by
                // the header, or with a predecessor outside the construct,
                // such as a return block the merge's side reaches too) is
                // shared.
                std::unordered_set<BasicBlock*> visited;
                std::vector<BasicBlock*> stack(block->successors.begin(), block->successors.end());
                std::vector<BasicBlock*> construct;
                bool touched_dirty = false;
                while (!stack.empty()) {
                    auto* b = stack.back();
                    stack.pop_back();
                    if (b == merge || !in_region(b, loop_owner) || !visited.insert(b).second) continue;
                    if (dirty.count(b)) { touched_dirty = true; break; }
                    construct.push_back(b);
                    for (auto* s : b->successors) stack.push_back(s);
                }
                if (touched_dirty) continue;
                BasicBlock* shared = nullptr;
                for (auto* b : construct) {
                    bool outside = !dominates(block, b);
                    for (auto* p : b->predecessors) outside = outside || (p != block && !visited.count(p));
                    if (outside && (!shared || index_.at(b) < index_.at(shared))) shared = b;
                }
                if (!shared) continue;
                for (auto* p : shared->predecessors) if (dirty.count(p)) { touched_dirty = true; break; }
                for (auto* s : shared->successors) if (dirty.count(s)) { touched_dirty = true; break; }
                if (touched_dirty) continue;
                std::vector<BasicBlock*> preds;
                for (auto* p : shared->predecessors)
                    if (p == block || (visited.count(p) && p != shared)) preds.push_back(p);
                const auto found = merges_.find(shared);
                if (trace_) std::fprintf(stderr, "alchemy-msl structurize: round %d header %s shared %s%s\n", round, block->name.c_str(), shared->name.c_str(), found != merges_.end() ? " (loop)" : "");
                // A loop cannot be copied, and copying a long tail per
                // construct multiplies code (switch chains whose cases share
                // code): those are funnelled instead.
                std::size_t tail = 0;
                {
                    std::unordered_set<BasicBlock*> seen;
                    std::vector<BasicBlock*> work = {shared};
                    while (!work.empty() && tail <= 6) {
                        auto* b = work.back();
                        work.pop_back();
                        if (!visited.count(b) || !seen.insert(b).second) continue;
                        ++tail;
                        for (auto* s : b->successors) work.push_back(s);
                    }
                }
                const bool loop = found != merges_.end() && found->second.kind == Merge::Kind::loop;
                if (loop || tail > 6) {
                    if (!dirty.empty()) continue;
                    if (!funnel_loop_entry(shared)) {
                        if (loop) throw std::runtime_error("unstructured entry into a loop (" + shared->name + ")");
                        duplicate(shared, preds);
                    }
                    changed = true;
                    first_changed = block;
                    break;
                }
                auto* copy = duplicate(shared, preds, /*recompute_cfg=*/false);
                dirty.insert(block);
                if (merge) dirty.insert(merge);
                dirty.insert(shared);
                dirty.insert(copy);
                for (auto* b : construct) dirty.insert(b);
                for (auto* p : shared->predecessors) dirty.insert(p);
                for (auto* p : preds) dirty.insert(p);
                for (auto* s : shared->successors) dirty.insert(s);
                if (!first_changed) first_changed = block;
                changed = true;
            }
            if (changed) {
                resume = first_changed;
            } else {
                if (!resume) return round;
                resume = nullptr;   // the final full pass
            }
        }
        throw std::runtime_error("control flow needs too much tail duplication to be structured");
    }

    BasicBlock* duplicate(BasicBlock* block, const std::vector<BasicBlock*>& preds, bool recompute_cfg = true) {
        if (merges_.count(block)) throw std::runtime_error("unstructured entry into a loop (" + block->name + ")");
        auto* copy = new_block("tail");
        std::unordered_map<Value*, Value*> map;
        for (auto* v : block->instructions) {
            if (v->op == Opcode::alloca) throw std::runtime_error("cannot duplicate a block holding an alloca");
            auto* c = m_.make<Value>();
            *c = *v;
            c->parent = copy;
            if (!c->name.empty()) c->name += ".tail" + std::to_string(counter_);
            map[v] = c;
            clone_of_[c] = original(v);
            copy->instructions.push_back(c);
        }
        auto from_preds = [&](BasicBlock* b) { return std::find(preds.begin(), preds.end(), b) != preds.end(); };
        auto remap = [&](std::vector<Value*>& operands) {
            for (auto*& operand : operands) {
                const auto found = map.find(operand);
                if (found != map.end()) operand = found->second;
            }
        };
        for (std::size_t i = 0; i < block->instructions.size(); ++i) {
            auto* v = block->instructions[i];
            auto* c = copy->instructions[i];
            if (is_phi(v)) {
                // The copy keeps the entries from `preds`, the original the rest.
                std::vector<Value*> keep_ops, copy_ops;
                std::vector<BasicBlock*> keep_targets, copy_targets;
                for (std::size_t k = 0; k < v->targets.size(); ++k) {
                    const bool mine = from_preds(v->targets[k]);
                    (mine ? copy_ops : keep_ops).push_back(v->operands[k]);
                    (mine ? copy_targets : keep_targets).push_back(v->targets[k]);
                }
                v->operands = keep_ops;
                v->targets = keep_targets;
                c->operands = copy_ops;
                c->targets = copy_targets;
            }
            remap(c->operands);
        }
        for (auto* pred : preds) replace_target(pred, block, copy);
        // Successor phis get an entry for the copy.
        const std::set<BasicBlock*> successors(block->successors.begin(), block->successors.end());
        for (auto* successor : successors) {
            for (auto* phi : successor->instructions) {
                if (!is_phi(phi)) break;
                const auto count = phi->targets.size();
                for (std::size_t k = 0; k < count; ++k) {
                    if (phi->targets[k] != block) continue;
                    auto* operand = phi->operands[k];
                    const auto found = map.find(operand);
                    phi->operands.push_back(found != map.end() ? found->second : operand);
                    phi->targets.push_back(copy);
                }
            }
        }
        if (recompute_cfg) {
            cfg_changed();
        } else {
            std::unordered_set<BasicBlock*> pred_set(preds.begin(), preds.end());
            copy->predecessors.clear();
            for (auto* pred : preds) {
                for (auto*& s : pred->successors) if (s == block) s = copy;
                if (std::find(copy->predecessors.begin(), copy->predecessors.end(), pred) == copy->predecessors.end())
                    copy->predecessors.push_back(pred);
            }
            copy->successors = block->successors;
            block->predecessors.erase(
                std::remove_if(block->predecessors.begin(), block->predecessors.end(),
                               [&](BasicBlock* p) { return pred_set.count(p) != 0; }),
                block->predecessors.end());
            for (auto* s : copy->successors) s->predecessors.push_back(copy);
        }
        return copy;
    }

    // ---- dominance repair ----------------------------------------------------------------
    // A tail-duplicated copy is demoted as its original (clone_of): every copy
    // stores into the one Function variable the lowering keys by the original.
    std::set<Value*> find_demotions() {
        analyse();
        std::set<Value*> demoted;
        auto check = [&](Value* def, BasicBlock* use_block) {
            if (!def || def->kind != Value::Kind::instruction || !def->parent) return;
            if (def->parent == use_block) return;
            if (!dominates(def->parent, use_block)) demoted.insert(original(def));
        };
        for (auto* block : rpo_) {
            for (auto* v : block->instructions) {
                if (is_phi(v)) {
                    for (std::size_t i = 0; i < v->operands.size(); ++i) check(v->operands[i], v->targets[i]);
                    continue;
                }
                for (auto* operand : v->operands) check(operand, block);
            }
        }
        return demoted;
    }
};

} // namespace

StructuredCfg structurize(ir::Module& module, ir::Function& function) {
    return Structurizer(module, function).run();
}

} // namespace alchemy::msl::detail
