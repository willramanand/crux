#pragma once

// Sparse shadow of the loan pass (borrow-sparse.md sp5, D173). The dense forward pass still
// decides; the shadow keeps facts per version beside it and CRUX_INTERNAL_SPARSE_CROSSCHECK=1
// compares them with the dense State (mismatch -> E9000).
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
// (`Facts`, a path-copied 16-way trie keyed by symbol id, leaves shared between versions).
//
// Slice 3 (D159): a version's references are a loan region, not an explicit set. A region is
// either a base (an explicit set the dense step produced) or a phi node per (block, symbol)
// whose subset edges name its operands' regions; a whole-local copy `a = b` (Ops hint
// `copied`) makes a's version share b's region, so a loan chain's versions stop changing once
// the edges exist (the sets would grow one loan per round). Entry phis re-join only the
// symbols whose operand maps changed since the block's previous run (identity diff per
// operand). Regions are materialized only at queries: a step checks the non-reference facts,
// the fixpoint check (`verify`) every live local's references too.

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux::borrow_sparse {

struct Work {
    uint64_t runs = 0, edges = 0, updates = 0, may_defs = 0, checks = 0;
};

// The writes Dense's mutators made during the current block's transfer (null: shadow off):
// (symbol, -1) = a def, (symbol, source) = the def copied source's references whole.
using WriteLog = std::vector<std::pair<int, int>>;
inline WriteLog*& writes() {
    thread_local WriteLog* log = nullptr;
    return log;
}
inline void wrote(int id) {
    if (auto* log = writes()) {
        log->emplace_back(id, -1);
    }
}
// (source, -2): source's current version, taken before a step that may clear it copies it.
inline void snapshot(int source) {
    if (auto* log = writes()) {
        log->emplace_back(source, -2);
    }
}
// (symbol, -3): the symbol is dead here (its references dropped); no check reads it before a
// new def, so its version stays as it was (n breaks dropping n references: no n^2 defs).
inline void died(int id) {
    if (auto* log = writes()) {
        log->emplace_back(id, -3);
    }
}
inline void copied(int id, int source) {
    if (auto* log = writes()) {
        log->emplace_back(id, source);
    }
}

// Persistent map symbol id -> shared value; copies are O(1), a set path-copies 8 nodes.
template <class Local> class Facts {
  public:
    using Leaf = std::shared_ptr<const Local>;

    const Local* get(int id) const {
        const Node* node = find(id);
        return node ? node->leaf.get() : nullptr;
    }
    Leaf leaf(int id) const {
        const Node* node = find(id);
        return node ? node->leaf : Leaf();
    }
    void set(int id, Leaf leaf) {
        root_ = set(root_.get(), static_cast<uint32_t>(id), 0, std::move(leaf));
    }
    // f(id, mine, theirs) for every id whose leaf differs (by identity) between the maps.
    template <class F> void diff(const Facts& other, F f) const {
        diff(root_.get(), other.root_.get(), 0, 0, f);
    }
    bool same(const Facts& other) const {
        return root_ == other.root_;
    }

  private:
    static constexpr int depth = 8, bits = 4;
    struct Node {
        std::array<std::shared_ptr<const Node>, 1u << bits> kids;
        Leaf leaf;
    };
    const Node* find(int id) const {
        const Node* node = root_.get();
        const auto key = static_cast<uint32_t>(id);
        for (int level = 0; node && level < depth; ++level) {
            node = node->kids[digit(key, level)].get();
        }
        return node;
    }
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

// Ops: Local, Refs (the reference set), refs(Local&) -> Refs&, join(Local&, const Local&) (the
// dense local join), unite(Refs&, const Refs&). State = borrow_view::Dense<Traits>.
template <class State, class Ops> class Shadow {
  public:
    using Local = typename Ops::Local;
    using Refs = typename Ops::Refs;
    // A loan region: base = an explicit set; else the union of subs (subset edges).
    struct Region {
        std::optional<Refs> base;
        std::vector<const Region*> subs;
    };
    // A version: the local without its references + the references' region (null: none).
    struct Fact {
        Local rest;
        const Region* region = nullptr;
        bool operator==(const Fact&) const = default;
    };
    using Map = Facts<Fact>;
    using Leaf = typename Map::Leaf;

    explicit Shadow(size_t blocks)
        : entry_(blocks), outs_(blocks), operands_(blocks), ran_(blocks, false) {}

    void start(const State& initial) {
        initial.for_each_local([&](int id, const Local& local) {
            initial_.set(id, std::make_shared<const Fact>(split(local, base(Ops::refs(local)))));
        });
    }

    // Block `at` runs: its entry phis = the join of the reachable operands (initial state,
    // predecessor edges' reaching maps) in order, a loop head's previous phis first. A re-run
    // with the same reachable operands re-joins only the symbols some operand changed.
    // preds = (from, index) edges, out(from, index) = the dense out state or null.
    template <class Edges, class Out>
    void enter(uint32_t at, bool loop_head, const Edges& preds, Out out) {
        ++work.runs;
        std::vector<Operand> ops;
        if (at == 0) {
            ops.push_back({UINT32_MAX, 0, initial_});
        }
        for (const auto& edge : preds) {
            if (!out(edge.from, edge.index)) {
                continue;
            }
            ++work.edges;
            ops.push_back({edge.from, edge.index, reaching(edge.from, edge.index)});
        }
        auto& last = operands_[at];
        const bool again = ran_[at] && same_edges(last, ops);
        std::unordered_set<int> changed;
        auto note = [&](int id, const Leaf&, const Leaf&) {
            ++work.updates;
            changed.insert(id);
        };
        Map result;
        if (again) {
            for (size_t i = 0; i < ops.size(); ++i) {
                last[i].map.diff(ops[i].map, note);
            }
            result = entry_[at];
        } else if (loop_head && ran_[at]) {
            for (const auto& op : ops) {
                entry_[at].diff(op.map, note);
            }
            result = entry_[at];
        } else if (!ops.empty()) {
            for (size_t i = 1; i < ops.size(); ++i) {
                ops[0].map.diff(ops[i].map, note);
            }
            result = ops[0].map;
        }
        const Map previous = entry_[at];
        for (const int id : changed) {
            result.set(id, phi(at, id, ops, loop_head && ran_[at], previous));
        }
        entry_[at] = std::move(result);
        last = std::move(ops);
        ran_[at] = true;
        block_ = at;
        written.clear();
        in_block.clear();
        snapshots_.clear();
    }

    // After a step: every live local the block has not written has its entry phi's
    // non-reference facts (references grow per dense round; regions hold the fixpoint).
    template <class Live> void check(uint32_t at, const State& state, Live live) {
        absorb();
        ++work.checks;
        state.for_each_local([&](int id, const Local& local) {
            if (in_block.contains(id) || !live(id)) {
                return;
            }
            const Fact* mine = entry_[at].get(id);
            if (!mine || !(mine->rest == strip(local))) {
                fail(id);
            }
        });
    }

    // At the fixpoint: every live local of block `at`'s dense entry state == its entry phi,
    // references materialized from the region.
    template <class Live> void verify(uint32_t at, const State& entry, Live live) {
        if (!ran_[at]) {
            return;
        }
        ++work.checks;
        entry.for_each_local([&](int id, const Local& local) {
            if (!live(id)) {
                return;
            }
            const Fact* mine = entry_[at].get(id);
            if (!mine || !(mine->rest == strip(local))) {
                fail(id);
            }
            if (!(materialize(mine->region) == Ops::refs(local))) {
                fail(id);
            }
        });
    }

    // The block's run ended: each out edge's map = entry map + the written symbols' versions. A
    // copy shares its source's region; another def gets a base region of the dense set. A def
    // equal to its entry phi or to the edge's previous def keeps that leaf (same version).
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
            for (const auto& [id, def] : in_block) {
                const Local* local = outs[i]->local(id);
                const Leaf phi = map.leaf(id);
                if (!local || def.dead) {
                    // Erased (out of scope) or dead: no path from here reads it before a new
                    // def, so the stale version never reaches a check; keeping it leaves the
                    // maps shared (n breaks dropping n references would be n^2 defs).
                    continue;
                }
                const Leaf before = old ? old->leaf(id) : Leaf();
                const Refs& refs = Ops::refs(*local);
                Fact fact = split(*local, def.dense ? nullptr : def.region);
                if (def.dense) {
                    if (keeps(phi, fact, refs)) {
                        continue;
                    }
                    if (keeps(before, fact, refs)) {
                        map.set(id, before);
                        continue;
                    }
                    fact.region = base(refs);
                } else if (phi && *phi == fact) {
                    continue;
                } else if (before && *before == fact) {
                    map.set(id, before);
                    continue;
                }
                ++work.updates;
                map.set(id, std::make_shared<const Fact>(std::move(fact)));
            }
            maps[i] = std::move(map);
        }
    }

    WriteLog written; // the writes() log while the block runs
    Work work;

  private:
    struct Operand {
        uint32_t from, index;
        Map map;
    };
    struct Def {
        bool dense = true;              // take the dense set (base region)
        const Region* region = nullptr; // else: shares this region
        bool dead = false;              // dropped as dead: keep the version
    };

    static Local strip(const Local& local) {
        Local rest = local;
        Ops::refs(rest) = Refs();
        return rest;
    }
    static Fact split(const Local& local, const Region* region) {
        return {strip(local), region};
    }
    // `leaf` already holds `fact`'s facts with references == refs (a base region or none).
    static bool keeps(const Leaf& leaf, const Fact& fact, const Refs& refs) {
        if (!leaf || !(leaf->rest == fact.rest)) {
            return false;
        }
        if (!leaf->region) {
            return refs == Refs();
        }
        return leaf->region->base && *leaf->region->base == refs;
    }
    const Region* base(const Refs& refs) {
        if (refs == Refs()) {
            return nullptr;
        }
        regions_.push_back({refs, {}});
        return &regions_.back();
    }
    static bool same_edges(const std::vector<Operand>& a, const std::vector<Operand>& b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].from != b[i].from || a[i].index != b[i].index) {
                return false;
            }
        }
        return true;
    }
    // The entry phi of `id` at `at` from all operands (fold in order; a loop head's previous
    // phi joined first). Several distinct regions -> the (block, symbol) phi region: a loop
    // head's keeps every operand it ever had (dense keeps the previous entry), another block's
    // holds this run's operands.
    Leaf phi(uint32_t at, int id, const std::vector<Operand>& ops, bool keep, const Map& previous) {
        std::optional<Local> rest;
        std::vector<const Region*> regions;
        auto add = [&](const Region* region) {
            if (region && std::find(regions.begin(), regions.end(), region) == regions.end()) {
                regions.push_back(region);
            }
        };
        for (const auto& op : ops) {
            ++work.updates;
            const Fact* fact = op.map.get(id);
            if (!fact) {
                continue;
            }
            if (!rest) {
                rest = fact->rest;
            } else if (!(*rest == fact->rest)) {
                Ops::join(*rest, fact->rest);
            }
            add(fact->region);
        }
        Leaf old = previous.leaf(id);
        if (keep && old) {
            if (rest) {
                Local joined = old->rest;
                if (!(joined == *rest)) {
                    Ops::join(joined, *rest);
                }
                rest = std::move(joined);
            } else {
                rest = old->rest;
            }
            add(old->region);
        }
        if (!rest) {
            return Leaf();
        }
        const auto key = std::make_pair(at, id);
        auto node = phis_.find(key);
        const Region* region = nullptr;
        if (node != phis_.end()) {
            Region* own = node->second;
            // Rewriting a non-head phi's subs in place is safe for the versions earlier runs
            // handed downstream: dense is monotone, so this run's operands cover every earlier
            // run's, and regions are read only at the fixpoint (`verify`). The exception is
            // `own` among its own operands (it flowed back around a loop): own = own + the rest,
            // so its subs must grow, not be replaced (that would drop the old operands' loans).
            const bool self = std::erase(regions, own) > 0;
            if (keep || self) {
                for (const Region* sub : regions) {
                    if (std::find(own->subs.begin(), own->subs.end(), sub) == own->subs.end()) {
                        own->subs.push_back(sub);
                    }
                }
                region = own;
            } else if (regions.size() > 1) {
                own->subs = std::move(regions);
                region = own;
            } else {
                region = regions.empty() ? nullptr : regions[0];
            }
        } else if (regions.size() > 1) {
            regions_.push_back({std::nullopt, regions});
            phis_.emplace(key, &regions_.back());
            region = &regions_.back();
        } else {
            region = regions.empty() ? nullptr : regions[0];
        }
        Fact fact{std::move(*rest), region};
        if (old && *old == fact) {
            return old;
        }
        return std::make_shared<const Fact>(std::move(fact));
    }
    Refs materialize(const Region* region) const {
        Refs result;
        std::unordered_set<const Region*> seen;
        std::vector<const Region*> stack;
        if (region) {
            stack.push_back(region);
        }
        while (!stack.empty()) {
            const Region* at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second) {
                continue;
            }
            if (at->base) {
                Ops::unite(result, *at->base);
            }
            for (const Region* sub : at->subs) {
                stack.push_back(sub);
            }
        }
        return result;
    }
    const Map& reaching(uint32_t from, uint32_t index) const {
        const auto& maps = outs_[from];
        if (index < maps.size() && maps[index]) {
            return *maps[index];
        }
        return entry_[from];
    }
    // Folds the write log into the block's defs, in order: a copy shares its source's current
    // region (its in-block def, else its entry phi's).
    void absorb() {
        for (const auto& [id, source] : written) {
            if (source == -2) {
                snapshots_[id] = current(id);
                continue;
            }
            Def def;
            if (source == -3) {
                def.dead = true;
            } else if (source >= 0) {
                auto snap = snapshots_.find(source);
                def = snap != snapshots_.end() ? snap->second : current(source);
            }
            in_block[id] = def;
        }
        written.clear();
    }
    Def current(int id) const {
        if (auto found = in_block.find(id); found != in_block.end()) {
            return found->second;
        }
        if (const Fact* fact = entry_[block_].get(id)) {
            return {false, fact->region};
        }
        return {};
    }
    [[noreturn]] static void fail(int id) {
        throw std::logic_error("internal error: sparse shadow differs from the dense state for "
                               "symbol " +
                               std::to_string(id));
    }
    struct PairHash {
        size_t operator()(const std::pair<uint32_t, int>& key) const {
            return std::hash<uint64_t>{}((uint64_t(key.first) << 32) ^ uint32_t(key.second));
        }
    };

    Map initial_;
    std::vector<Map> entry_;                            // per block: phis
    std::vector<std::vector<std::optional<Map>>> outs_; // per block, per out edge (null: no defs)
    std::vector<std::vector<Operand>> operands_;        // per block: last run's operands
    std::vector<bool> ran_;
    std::deque<Region> regions_;
    std::unordered_map<std::pair<uint32_t, int>, Region*, PairHash> phis_;
    std::unordered_map<int, Def> in_block, snapshots_;
    uint32_t block_ = 0;
};

} // namespace crux::borrow_sparse
