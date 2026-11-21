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

#include "borrow_undo.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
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

// Ops: Local, Refs (the reference set), refs(const Local&) -> Refs, clear_refs(Local&),
// join(Local&, const Local&) (the dense local join), unite(Refs&, const Refs&).
// State = borrow_view::Dense<Traits>.
// sp6e1 (borrow-sparse.md sp6 §1): a body's loan regions, out of the shadow so the engine's
// RefSet can hold one (slice e2). A region is a base (an explicit set, hash-consed by
// `Ops::key`, so equal sets are one region), a pair union (memo per unordered pair) or a keyed
// phi (one mutable region per key: (join block | share owner, slot)). null = no loans. Regions
// only grow and live until the body's checker drops the table (deque: stable addresses).
// sp6e2: every node and sub edge is charged to the body's meter when made (`footprint` = their
// count <= units charged, the forward-work `tables` term), materialize 1 unit per region visited.
template <class Refs, class Ops> class Regions {
  public:
    using Charge = void (*)(uint64_t);
    explicit Regions(Charge charge = nullptr) : charge_(charge) {}
    struct Region {
        std::optional<Refs> base;
        std::vector<const Region*> subs;
        // D407: the loans of a phi-free region (a base, or a union of phi-free regions), which
        // never change once made; materialize stops here. Null under a phi (mutable).
        std::optional<Refs> fixed;
        // D411: the regions with this one among their subs (stale ones after a replace are
        // harmless: they only over-invalidate). Not kept on fixed regions (never change).
        mutable std::vector<const Region*> supers;
        // D411: no memo entry above has been made through this region since its last
        // invalidation (a walk clears it), so a further change stops here.
        mutable bool unseen = true;
        // sp6f (D414): bumped with each invalidation that marks this region, so a caller's
        // memo keyed by handle (the H side's permit unions) is valid while it is unchanged.
        mutable uint64_t generation = 0;
        // D411: n-ary join of a non-head phi: the block join (run) that last set its operands
        // and the operands gathered so far in that run (committed by end_join).
        uint64_t run = 0;
        std::vector<const Region*> pending;
        // sp6g (C side): every region that ever had this one among its subs, fixed or not (a
        // replaced phi's old edges stay: the reverse walk over-approximates, its caller filters
        // exactly). One entry per (super, sub) edge made, so <= the charged edges.
        mutable std::vector<const Region*> ups;
        // sp6g2b (C side): the holders ever given this region (`note_holder`: a local symbol
        // >= 0, kDeferred, kHeld), one entry per (region, holder) pair; over-approximates (a
        // holder that moved on stays listed, the query checks its current handle).
        mutable std::vector<int> holders;
    };
    using Handle = const Region*;
    static constexpr int kDeferred = -1; // a deferred call's argument (`note_holder` key)
    static constexpr int kHeld = -2;     // a held value of the statement being checked
    using Key = std::pair<uint32_t, int>;

    // The base region of `refs` (null when empty): one per distinct set.
    Handle base(const Refs& refs) {
        if (refs == Refs()) {
            return nullptr;
        }
        auto [found, fresh] = bases_.try_emplace(Ops::key(refs), nullptr);
        if (fresh) {
            spend(1, 0);
            regions_.push_back({refs, {}, refs, {}, true, 0, 0, {}, {}, {}});
            found->second = &regions_.back();
            made_bases_.push_back(found->second);
        }
        return found->second;
    }
    // sp6g: the base regions in creation order (the C side indexes them by loan as they come).
    const std::vector<Handle>& made_bases() const {
        return made_bases_;
    }
    // a + b: null and a == b are identities; else one union region per unordered pair.
    Handle unite(Handle a, Handle b) {
        if (!a || a == b) {
            return b;
        }
        if (!b) {
            return a;
        }
        if (std::less<Handle>{}(b, a)) {
            std::swap(a, b);
        }
        auto [found, fresh] = unions_.try_emplace(std::make_pair(a, b), nullptr);
        if (fresh) {
            std::optional<Refs> fixed;
            if (a->fixed && b->fixed) {
                fixed = *a->fixed;
                Ops::unite(*fixed, *b->fixed);
                // D407: a phi-free side that already holds the other's loans is the union (the
                // memo maps the pair to it): loop-head joins of unchanged sets make no region.
                if (*fixed == *a->fixed || *fixed == *b->fixed) {
                    if (charge_) {
                        charge_(1);
                    }
                    ++aliases_;
                    found->second = *fixed == *a->fixed ? a : b;
                    return found->second;
                }
            }
            spend(1, 2);
            regions_.push_back(
                {std::nullopt, {a, b}, std::move(fixed), {}, true, 0, 0, {}, {}, {}});
            found->second = &regions_.back();
            link(&regions_.back(), a);
            link(&regions_.back(), b);
        }
        return found->second;
    }
    // D411: one block's entry join (forward, sparse): between begin_join and end_join a non-head
    // phi gathers every predecessor pair's operands and takes them once at end_join (one
    // replace per block run instead of a replace + grow per pairwise unite).
    void begin_join() {
        ++run_;
    }
    void end_join() {
        for (Region* own : touched_) {
            if (own->subs != own->pending) {
                spend(0, own->pending.size());
                edges_ -= own->subs.size();
                for (Handle sub : own->pending) {
                    if (std::find(own->subs.begin(), own->subs.end(), sub) == own->subs.end()) {
                        link(own, sub);
                    }
                }
                own->subs = own->pending;
                changed(own);
            }
            own->pending.clear();
        }
        touched_.clear();
    }
    // A join cut short by a throw (budget, stop): its gathered operands are dropped.
    void abandon_join() noexcept {
        for (Region* own : touched_) {
            own->pending.clear();
        }
        touched_.clear();
    }
    // The phi of `key` over `operands` (distinct, non-null, in order). One operand and no phi
    // yet -> that operand (no region). The key's phi already made: a loop head (`keep`) or a
    // phi among its own operands (it flowed back around a loop: own = own + the rest) grows its
    // subs; any other block's phi takes this run's operands (dense is monotone, so they cover
    // every earlier run's, and the regions are read only at the fixpoint).
    // sp6i (D422): the anticipated phi of an owner head's first run: `key`'s phi over
    // `operand` alone (a region even with one operand, so the handle never changes as the
    // loop's back edges add subs). Already made -> grows (loop-head keep).
    Handle anticipate(Key key, Handle operand) {
        if (phis_.contains(key)) {
            return phi(key, {operand}, true);
        }
        spend(1, 1);
        regions_.push_back({std::nullopt, {operand}, std::nullopt, {}, true, 0, 0, {}, {}, {}});
        Region* own = &regions_.back();
        link(own, operand);
        phis_.emplace(key, own);
        return own;
    }
    // The phi made for `key` so far (null: none yet). sp6i: a shared head's guard reads it.
    Handle find_phi(Key key) const {
        const auto node = phis_.find(key);
        return node == phis_.end() ? nullptr : node->second;
    }
    Handle phi(Key key, std::vector<Handle> operands, bool keep) {
        auto node = phis_.find(key);
        if (node != phis_.end()) {
            Region* own = node->second;
            const bool self = std::erase(operands, own) > 0;
            if (!keep && run_ != 0 && own->run == run_) {
                // D411: a later predecessor pair of this block run: gather, end_join takes them
                for (Handle sub : operands) {
                    if (std::find(own->pending.begin(), own->pending.end(), sub) ==
                        own->pending.end()) {
                        own->pending.push_back(sub);
                    }
                }
                return own;
            }
            if (keep || self) {
                bool grew = false;
                for (Handle sub : operands) {
                    if (std::find(own->subs.begin(), own->subs.end(), sub) == own->subs.end()) {
                        spend(0, 1);
                        own->subs.push_back(sub);
                        link(own, sub);
                        grew = true;
                    }
                }
                if (grew) {
                    changed(own);
                }
                return own;
            }
            if (operands.size() > 1) {
                if (run_ != 0) { // D411: this run's first pair; end_join compares and takes them
                    own->run = run_;
                    own->pending = std::move(operands);
                    touched_.push_back(own);
                    return own;
                }
                if (own->subs == operands) { // this run's operands = the last run's
                    return own;
                }
                spend(0, operands.size());
                edges_ -= own->subs.size();
                for (Handle sub : operands) {
                    link(own, sub);
                }
                own->subs = std::move(operands);
                changed(own);
                return own;
            }
            return operands.empty() ? nullptr : operands[0];
        }
        if (operands.size() > 1) {
            spend(1, operands.size());
            regions_.push_back({std::nullopt, operands, std::nullopt, {}, true, 0, 0, {}, {}, {}});
            Region* own = &regions_.back();
            for (Handle sub : operands) {
                link(own, sub);
            }
            if (!keep && run_ != 0) {
                own->run = run_;
                own->pending = std::move(operands);
                touched_.push_back(own);
            }
            phis_.emplace(key, own);
            return own;
        }
        return operands.empty() ? nullptr : operands[0];
    }
    // The loans of `region`: the union of every reachable base (a region DAG with cycles
    // through phis; each region visited once). A phi-free region's loans are kept (D407), so
    // the walk ends there: a union chain built by joins materializes in O(1).
    // A region under a phi is memoized (D408; 1 unit per hit; entries <= regions, in
    // `footprint`). D411: an entry is dropped only when a phi it reaches changes (the change
    // walks the super edges up, stopping at regions no memo entry was made through since).
    Refs materialize(Handle region) const {
        if (!region || region->fixed) {
            return walk(region, true);
        }
        borrow_undo::note_fill(memo_, region);
        auto [found, fresh] = memo_.try_emplace(region);
        if (!fresh && found->second.first) {
            return found->second.second; // D411: a valid entry is a fixed set (D407): uncharged
        }
        closure(region);
        return memo_.at(region).second;
    }
    // materialize off the meter: consistency checks (CROSSCHECK) only.
    Refs peek(Handle region) const {
        return walk(region, false);
    }
    // Off the meter (CROSSCHECK invariant): some region under `region` holds a loan; stops at
    // the first one (a full `peek` per RefSet == made SPARSE + CROSSCHECK superlinear, D410).
    bool holds_loans(Handle region) const {
        if (holding_.contains(region)) {
            return true;
        }
        std::unordered_set<Handle> seen;
        std::vector<Handle> stack;
        if (region) {
            stack.push_back(region);
        }
        while (!stack.empty()) {
            Handle at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second) {
                continue;
            }
            if (holding_.contains(at) ||
                (at->fixed ? !(*at->fixed == Refs()) : at->base && !(*at->base == Refs()))) {
                holding_.insert(region);
                return true;
            }
            for (Handle sub : at->subs) {
                stack.push_back(sub);
            }
        }
        return false;
    }
    size_t size() const {
        return regions_.size();
    }
    // Regions + sub edges held (each charged once when made): the forward-work `tables` term.
    uint64_t footprint() const {
        return regions_.size() + edges_ + aliases_ + memo_.size() + holder_edges_.size();
    }
    // sp6g2b: the region -> holders index (`Region::holders`), filled at each write that gives
    // a holder a region. D416: off the meter, as the holder index (add_borrower / touch) the
    // same writes feed: O(1) per write the meter already charges; the pairs (<= writes) are in
    // `footprint`, so the tables bound still sees them.
    void note_holder(Handle region, int key) const {
        if (region && holder_edges_.insert({region, key}).second) {
            region->holders.push_back(key);
        }
    }
    // Off the meter (CROSSCHECK): whether `key` is listed under `region`.
    bool lists_holder(Handle region, int key) const {
        return holder_edges_.contains({region, key});
    }

  private:
    // D411 (SCC memo): Tarjan over the regions under `region` not memoized yet; every region of a
    // finished strongly connected component (one loop's phis: they hold each other) gets the
    // component's loans memoized, so each region is walked once until a change it reaches.
    // 1 unit per region visited and per memoized or fixed region it stops at (as walk + hit).
    void closure(Handle region) const {
        struct Info {
            uint32_t index;
            uint32_t low;
            bool open;
            Refs loans;
        };
        std::unordered_map<Handle, Info> info;
        std::vector<Handle> open;
        std::vector<std::pair<Handle, size_t>> frames;
        uint32_t next = 0;
        auto enter = [&](Handle at) {
            if (charge_) {
                charge_(1);
            }
            borrow_undo::note_value(at->unseen);
            at->unseen = false;
            info.emplace(at, Info{next, next, true, Refs()});
            ++next;
            open.push_back(at);
            frames.emplace_back(at, 0);
        };
        enter(region);
        while (!frames.empty()) {
            auto& [at, sub_at] = frames.back();
            Info& mine = info.at(at);
            if (sub_at < at->subs.size()) {
                Handle sub = at->subs[sub_at++];
                if (!sub) {
                    continue;
                }
                if (sub->fixed) {
                    if (charge_) {
                        charge_(1);
                    }
                    Ops::unite(mine.loans, *sub->fixed);
                    continue;
                }
                if (auto seen = info.find(sub); seen != info.end()) {
                    if (seen->second.open) {
                        mine.low = std::min(mine.low, seen->second.index);
                    } else {
                        Ops::unite(mine.loans, memo_.at(sub).second);
                    }
                    continue;
                }
                if (auto memo = memo_.find(sub); memo != memo_.end() && memo->second.first) {
                    if (charge_) {
                        charge_(1);
                    }
                    Ops::unite(mine.loans, memo->second.second);
                    continue;
                }
                enter(sub);
                continue;
            }
            const Handle done = at;
            frames.pop_back();
            if (mine.low == mine.index) {
                Refs loans;
                size_t from = open.size();
                while (open[from - 1] != done) {
                    --from;
                }
                --from;
                for (size_t i = from; i < open.size(); ++i) {
                    Ops::unite(loans, info.at(open[i]).loans);
                }
                for (size_t i = from; i < open.size(); ++i) {
                    info.at(open[i]).open = false;
                    borrow_undo::note_fill(memo_, open[i]);
                    memo_[open[i]] = {true, loans};
                }
                open.resize(from);
            }
            if (!frames.empty()) {
                Info& parent = info.at(frames.back().first);
                const Info& child = info.at(done);
                if (child.open) {
                    parent.low = std::min(parent.low, child.low);
                } else {
                    Ops::unite(parent.loans, memo_.at(done).second);
                }
            }
        }
    }
    Refs walk(Handle region, bool charged) const {
        if (region && region->fixed) { // O(1), like an eager set copy: uncharged
            return *region->fixed;
        }
        Refs result;
        std::unordered_set<Handle> seen;
        std::vector<Handle> stack;
        if (region) {
            stack.push_back(region);
        }
        while (!stack.empty()) {
            Handle at = stack.back();
            stack.pop_back();
            if (!seen.insert(at).second) {
                continue;
            }
            if (charge_ && charged) {
                charge_(1);
            }
            if (at->fixed) {
                Ops::unite(result, *at->fixed);
                continue;
            }
            // `unseen` untouched: a walk makes no memo entry (peek is off the meter, D411)
            for (Handle sub : at->subs) {
                stack.push_back(sub);
            }
        }
        return result;
    }
    // D411: `super` gains `sub` (super edge kept only under a mutable sub). D412: one entry per
    // (super, sub) pair, each paired with a sub edge charged when it was made (`spend`).
    void link(const Region* super, Handle sub) {
        if (sub && linked_.emplace(super, sub).second) {
            sub->ups.push_back(super);
            if (!sub->fixed) {
                sub->supers.push_back(super);
            }
        }
    }
    // D411: `region`'s loans changed: drop the memo entries made through it (1 unit per region
    // marked); a region still unseen since its last mark has none above it. D412: the whole
    // walk invalidates before the charge, so a budget throw leaves no valid stale entry.
    void changed(const Region* region) {
        std::vector<const Region*> stack{region};
        uint64_t marked = 0;
        while (!stack.empty()) {
            const Region* at = stack.back();
            stack.pop_back();
            if (at->unseen) {
                continue;
            }
            if (auto found = memo_.find(at); found != memo_.end()) {
                found->second.first = false;
            }
            at->unseen = true;
            ++at->generation;
            ++marked;
            for (const Region* super : at->supers) {
                stack.push_back(super);
            }
        }
        if (charge_ && marked) {
            charge_(marked);
        }
    }
    // Charged growth: `nodes` new regions + `edges` new sub edges, 1 unit each.
    void spend(uint64_t nodes, uint64_t edges) {
        if (charge_) {
            charge_(nodes + edges);
        }
        edges_ += edges;
    }
    // boost::hash_combine mix (the 64-bit golden-ratio constant), so pointer pairs spread.
    static size_t combine(size_t seed, size_t value) {
        return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
    }
    struct PairHash {
        size_t operator()(const std::pair<Handle, Handle>& key) const {
            return combine(std::hash<Handle>{}(key.first), std::hash<Handle>{}(key.second));
        }
        size_t operator()(const Key& key) const {
            return combine(std::hash<uint32_t>{}(key.first), std::hash<int>{}(key.second));
        }
    };
    Charge charge_;
    uint64_t edges_ = 0;
    uint64_t aliases_ = 0;         // union memo entries naming one side (D407)
    uint64_t run_ = 0;             // D411: block joins begun (0 = none: replace at once)
    std::vector<Region*> touched_; // D411: phis gathering this run's operands
    mutable std::unordered_map<Handle, std::pair<bool, Refs>> memo_; // valid, loans (D408 / D411)
    mutable std::unordered_set<Handle> holding_; // holds_loans() == true (regions only grow)
    std::deque<Region> regions_;
    std::unordered_map<uint64_t, Handle> bases_;
    std::unordered_map<std::pair<Handle, Handle>, Handle, PairHash> unions_;
    std::unordered_map<Key, Region*, PairHash> phis_;
    std::unordered_set<std::pair<Handle, Handle>, PairHash> linked_; // D412: (super, sub) kept
    std::vector<Handle> made_bases_; // sp6g: base regions in creation order
    struct HolderHash {
        size_t operator()(const std::pair<Handle, int>& key) const {
            return combine(std::hash<Handle>{}(key.first), std::hash<int>{}(key.second));
        }
    };
    mutable std::unordered_set<std::pair<Handle, int>, HolderHash> holder_edges_; // sp6g2b
};

template <class State, class Ops> class Shadow {
  public:
    using Local = typename Ops::Local;
    using Refs = typename Ops::Refs;
    // A loan region (`Regions`): base = an explicit set; else the union of subs (subset edges).
    using Region = typename Regions<Refs, Ops>::Region;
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
        Ops::clear_refs(rest);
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
        return regions_.base(refs);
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
        const Region* region = regions_.phi({at, id}, std::move(regions), keep);
        Fact fact{std::move(*rest), region};
        if (old && *old == fact) {
            return old;
        }
        return std::make_shared<const Fact>(std::move(fact));
    }
    Refs materialize(const Region* region) const {
        return regions_.materialize(region);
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
    Map initial_;
    std::vector<Map> entry_;                            // per block: phis
    std::vector<std::vector<std::optional<Map>>> outs_; // per block, per out edge (null: no defs)
    std::vector<std::vector<Operand>> operands_;        // per block: last run's operands
    std::vector<bool> ran_;
    Regions<Refs, Ops> regions_;
    std::unordered_map<int, Def> in_block, snapshots_;
    uint32_t block_ = 0;
};

} // namespace crux::borrow_sparse
