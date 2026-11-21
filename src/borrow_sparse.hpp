#pragma once

// Sparse shadow of the loan pass (borrow-sparse.md sp5, D173). The dense forward pass still
// decides; the shadow keeps facts per version beside it and CRUX_INTERNAL_SPARSE_CROSSCHECK=1
// compares them with the dense State at every forward step (mismatch -> E9000).
//
// Versions: a block's run defines one version per (out edge, symbol) it wrote, the symbols
// Dense's named mutators reported (`set_local` / `local_mut` / `erase_local`, sp4 seam,
// Traits::wrote). A block entry holds one phi version per symbol: the join of each reachable
// predecessor edge's reaching version (that edge's def, else the predecessor's entry phi), in
// predecessor order; a loop head first takes its previous phi (the dense `unite(entry, joined)`).
// Symbols a block never writes carry their entry phi through it, so a step's sparse view of a
// local is its in-block def (taken from the step's state) or the entry phi.
//
// Slice 2 (D158): the reaching versions of a block entry / out edge form one persistent map
// (`Facts`, a path-copied 16-way trie keyed by symbol id, leaves shared between versions). An
// out edge = entry map + the block's defs (path copies, one per write); an entry phi starts
// from the first reachable predecessor's map and joins only the symbols where another
// operand's map differs (`diff` skips shared subtrees) -> phi work ~ changed operands, not
// every dense local per run. Steensgaard may-defs (D174) + static versions + loan regions stay
// open (sp5 slice 3).

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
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

// Persistent map symbol id -> shared value; copies are O(1), a set path-copies 8 nodes.
template <class Local> class Facts {
  public:
    using Leaf = std::shared_ptr<const Local>;

    const Local* get(int id) const {
        const Node* node = root_.get();
        const auto key = static_cast<uint32_t>(id);
        for (int level = 0; node && level < depth; ++level) {
            node = node->kids[digit(key, level)].get();
        }
        return node ? node->leaf.get() : nullptr;
    }
    Leaf leaf(int id) const {
        const Node* node = root_.get();
        const auto key = static_cast<uint32_t>(id);
        for (int level = 0; node && level < depth; ++level) {
            node = node->kids[digit(key, level)].get();
        }
        return node ? node->leaf : Leaf();
    }
    void set(int id, Leaf leaf) {
        root_ = set(root_.get(), static_cast<uint32_t>(id), 0, std::move(leaf));
    }
    // f(id, mine, theirs) for every id whose leaf differs (by identity) between the maps.
    template <class F> void diff(const Facts& other, F f) const {
        diff(root_.get(), other.root_.get(), 0, 0, f);
    }

  private:
    static constexpr int depth = 8, bits = 4;
    struct Node {
        std::array<std::shared_ptr<const Node>, 1u << bits> kids;
        Leaf leaf;
    };
    static uint32_t digit(uint32_t key, int level) {
        return (key >> ((depth - 1 - level) * bits)) & ((1u << bits) - 1);
    }
    static std::shared_ptr<const Node> set(const Node* node, uint32_t key, int level, Leaf leaf) {
        auto copy = node ? std::make_shared<Node>(*node) : std::make_shared<Node>();
        if (level == depth) {
            copy->leaf = std::move(leaf);
        } else {
            const auto at = digit(key, level);
            copy->kids[at] = set(copy->kids[at].get(), key, level + 1, std::move(leaf));
        }
        return copy;
    }
    template <class F>
    static void diff(const Node* a, const Node* b, int level, uint32_t key, F& f) {
        if (a == b) {
            return;
        }
        if (level == depth) {
            const Local* mine = a ? a->leaf.get() : nullptr;
            const Local* theirs = b ? b->leaf.get() : nullptr;
            if (mine != theirs) {
                f(static_cast<int>(key), a ? a->leaf : Leaf(), b ? b->leaf : Leaf());
            }
            return;
        }
        for (uint32_t i = 0; i < (1u << bits); ++i) {
            diff(a ? a->kids[i].get() : nullptr, b ? b->kids[i].get() : nullptr, level + 1,
                 (key << bits) | i, f);
        }
    }

    std::shared_ptr<const Node> root_;
};

// State = borrow_view::Dense<Traits>; Join(Local&, const Local&) = the dense local join.
template <class State, class Local, class Join> class Shadow {
  public:
    using Map = Facts<Local>;
    using Leaf = typename Map::Leaf;

    explicit Shadow(size_t blocks) : entry_(blocks), outs_(blocks), ran_(blocks, false) {}

    void start(const State& initial) {
        initial.for_each_local([&](int id, const Local& local) {
            initial_.set(id, std::make_shared<const Local>(local));
        });
    }

    // Block `at` runs: its entry phis = the first reachable predecessor's map, then each other
    // operand joined only where its versions differ (identity diff), in predecessor order -> the
    // dense fold; a loop head re-run joins its previous phis the same way.
    // preds = (from, index) edges, out(from, index) = the dense out state or null.
    template <class Edges, class Out>
    void enter(uint32_t at, bool loop_head, const Edges& preds, Out out, const State&) {
        ++work.runs;
        std::optional<Map> acc;
        if (at == 0) {
            acc = initial_;
        }
        for (const auto& edge : preds) {
            if (!out(edge.from, edge.index)) {
                continue;
            }
            ++work.edges;
            const Map& theirs = reaching(edge.from, edge.index);
            if (!acc) {
                acc = theirs;
            } else {
                merge(*acc, theirs);
            }
        }
        if (loop_head && ran_[at]) {
            Map joined = acc ? *acc : Map();
            acc = entry_[at];
            merge(*acc, joined);
        }
        entry_[at] = acc ? std::move(*acc) : Map();
        ran_[at] = true;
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
            const Local* mine = entry_[at].get(id);
            if (!mine || !(*mine == local)) {
                throw std::logic_error("internal error: sparse shadow differs from the dense "
                                       "state for symbol " +
                                       std::to_string(id));
            }
        });
    }

    // The block's run ended: each out edge's map = entry map + the written symbols' values. A
    // written value equal to its entry phi or to the edge's previous def keeps that leaf (same
    // version), so only changed versions count and later diffs skip the rest.
    template <class Outs> void finish(uint32_t at, const Outs& outs) {
        absorb();
        auto previous = std::move(outs_[at]);
        auto& maps = outs_[at];
        maps.assign(outs.size(), std::nullopt);
        for (size_t i = 0; i < outs.size(); ++i) {
            if (!outs[i] || in_block.empty()) {
                continue;
            }
            const Map* old = i < previous.size() && previous[i] ? &*previous[i] : nullptr;
            Map map = entry_[at];
            for (const int id : in_block) {
                const Local* local = outs[i]->local(id);
                const Local* phi = map.get(id);
                if (local ? phi && *phi == *local : !phi) {
                    continue;
                }
                if (old) {
                    if (auto leaf = old->leaf(id); local ? leaf && *leaf == *local : !leaf) {
                        map.set(id, std::move(leaf));
                        continue;
                    }
                }
                ++work.updates;
                map.set(id, local ? std::make_shared<const Local>(*local) : Leaf());
            }
            maps[i] = std::move(map);
        }
    }

    std::vector<int> written; // the writes() log while the block runs
    Work work;

  private:
    // acc[id] = join(acc[id], theirs[id]) for the ids whose versions differ.
    void merge(Map& acc, const Map& theirs) {
        std::vector<std::pair<int, Leaf>> changed;
        acc.diff(theirs, [&](int id, const Leaf& mine, const Leaf& other) {
            ++work.updates;
            if (!other) {
                return;
            }
            if (!mine) {
                changed.emplace_back(id, other);
            } else if (!(*mine == *other)) {
                Local joined = *mine;
                Join{}(joined, *other);
                if (!(joined == *mine)) {
                    changed.emplace_back(id, std::make_shared<const Local>(std::move(joined)));
                }
            }
        });
        for (auto& [id, leaf] : changed) {
            acc.set(id, std::move(leaf));
        }
    }
    const Map& reaching(uint32_t from, uint32_t index) const {
        const auto& maps = outs_[from];
        if (index < maps.size() && maps[index]) {
            return *maps[index];
        }
        return entry_[from];
    }
    void absorb() {
        for (const int id : written) {
            in_block.insert(id);
        }
        written.clear();
    }

    Map initial_;
    std::vector<Map> entry_;                            // per block: phis
    std::vector<std::vector<std::optional<Map>>> outs_; // per block, per out edge (null: no defs)
    std::vector<bool> ran_;
    std::unordered_set<int> in_block;
};

} // namespace crux::borrow_sparse
