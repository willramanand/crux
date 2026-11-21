#pragma once

// Sparse shadow of the loan pass (borrow-sparse.md sp5, D173, slice 1). The dense forward pass
// still decides; the shadow keeps facts per version beside it and CRUX_INTERNAL_SPARSE_CROSSCHECK=1
// compares them with the dense State at every forward step (mismatch -> E9000).
//
// Versions (slice 1): a block's run defines one version per (out edge, symbol) it wrote, the
// symbols Dense's named mutators reported (`set_local` / `local_mut` / `erase_local`, sp4 seam,
// Traits::wrote). A block entry holds one phi version per symbol: the join of each reachable
// predecessor edge's reaching version (that edge's def, else the predecessor's entry phi), in
// predecessor order; a loop head first takes its previous phi (the dense `unite(entry, joined)`).
// Symbols a block never writes carry their entry phi through it, so a step's sparse view of a
// local is its in-block def (taken from the step's state) or the entry phi.
//
// Slice 2 (Steps sp5): Steensgaard may-defs (D174), def-use worklist with phi difference
// propagation (only the changed operand joins), loan regions; this slice computes each entry phi
// for every symbol of the dense entry (the dense per-run cost, test hook only).

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace crux::borrow_sparse {

struct Work {
    uint64_t runs = 0, edges = 0, updates = 0, may_defs = 0, checks = 0;
};

// The symbols Dense's mutators wrote during the current block's transfer (null: shadow off).
inline std::vector<int>*& writes() {
    thread_local std::vector<int>* log = nullptr;
    return log;
}
inline void wrote(int id) {
    if (auto* log = writes()) {
        log->push_back(id);
    }
}

// State = borrow_view::Dense<Traits>; Join(Local&, const Local&) = the dense local join.
template <class State, class Local, class Join> class Shadow {
  public:
    using Value = std::optional<Local>;

    explicit Shadow(size_t blocks) : entry_(blocks), defs_(blocks), ran_(blocks, false) {}

    void start(const State& initial) {
        initial.for_each_local([&](int id, const Local& local) { initial_[id] = local; });
    }

    // Block `at` runs with dense entry `entry`: build its phis from the predecessors' versions.
    // preds = (from, index) edges, outs(from, index) = the dense out state or null.
    template <class Edges, class Out>
    void enter(uint32_t at, bool loop_head, const Edges& preds, Out out, const State& entry) {
        ++work.runs;
        std::unordered_map<int, Value> phis;
        const bool again = ran_[at];
        entry.for_each_local([&](int id, const Local&) {
            Value acc;
            if (at == 0) {
                acc = lookup(initial_, id);
            }
            for (const auto& edge : preds) {
                const State* state = out(edge.from, edge.index);
                if (!state) {
                    continue;
                }
                ++work.edges;
                Value v = reaching(edge.from, edge.index, id);
                acc = join(std::move(acc), v);
            }
            if (loop_head && again) {
                acc = join(lookup(entry_[at], id), acc);
            }
            phis[id] = std::move(acc);
        });
        entry_[at] = std::move(phis);
        ran_[at] = true;
        defs_[at].clear();
        written.clear();
        in_block.clear();
    }

    // After a step: every local the block has not written equals its entry phi (live only).
    template <class Live> void check(uint32_t at, const State& state, Live live) {
        absorb();
        ++work.checks;
        state.for_each_local([&](int id, const Local& local) {
            if (in_block.contains(id) || !live(id)) {
                return;
            }
            auto found = entry_[at].find(id);
            if (found == entry_[at].end() || !found->second || !(*found->second == local)) {
                throw std::logic_error("internal error: sparse shadow differs from the dense "
                                       "state for symbol " +
                                       std::to_string(id));
            }
        });
    }

    // The block's run ended: its defs = the written symbols' values per out edge.
    template <class Outs> void finish(uint32_t at, const Outs& outs) {
        absorb();
        auto& defs = defs_[at];
        defs.assign(outs.size(), {});
        for (size_t i = 0; i < outs.size(); ++i) {
            if (!outs[i]) {
                continue;
            }
            for (const int id : in_block) {
                ++work.updates;
                const Local* local = outs[i]->local(id);
                defs[i][id] = local ? Value(*local) : Value();
            }
        }
    }

    std::vector<int> written; // the writes() log while the block runs
    Work work;

  private:
    static Value lookup(const std::unordered_map<int, Value>& map, int id) {
        auto found = map.find(id);
        return found == map.end() ? Value() : found->second;
    }
    static Value join(Value a, const Value& b) {
        if (!b) {
            return a;
        }
        if (!a) {
            return b;
        }
        if (!(*a == *b)) {
            Join{}(*a, *b);
        }
        return a;
    }
    Value reaching(uint32_t from, uint32_t index, int id) const {
        const auto& defs = defs_[from];
        if (index < defs.size()) {
            auto found = defs[index].find(id);
            if (found != defs[index].end()) {
                return found->second;
            }
        }
        return lookup(entry_[from], id);
    }
    void absorb() {
        for (const int id : written) {
            in_block.insert(id);
        }
        written.clear();
    }

    std::unordered_map<int, Value> initial_;
    std::vector<std::unordered_map<int, Value>> entry_;             // per block: phis
    std::vector<std::vector<std::unordered_map<int, Value>>> defs_; // per block, per out edge
    std::vector<bool> ran_;
    std::unordered_set<int> in_block;
};

} // namespace crux::borrow_sparse
