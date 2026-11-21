#pragma once

// Sparse engine support (borrow-sparse.md sp5-sp6). The sp5 shadow (per-step compare beside the
// dense pass, D173) died at sp6j: the sparse engine decides, the dense pass is the test-only
// oracle (D176). Left here: the per-transfer write log the static-defs hook reads (sp6h) and the
// loan region table (`Regions`, sp6e1) the engine's RefSet holds.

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

// The writes Dense's mutators made during the current block's transfer (null: no static-defs
// hook): (symbol, -1) = a def, (symbol, -3) = a death.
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
// (symbol, -3): the symbol is dead here (its references dropped); no check reads it before a
// new def, so its version stays as it was (n breaks dropping n references: no n^2 defs).
inline void died(int id) {
    if (auto* log = writes()) {
        log->emplace_back(id, -3);
    }
}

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
        return fold<Refs>(
            region,
            [this](Handle at) -> const Refs* {
                const auto memo = memo_.find(at);
                return memo != memo_.end() && memo->second.first ? &memo->second.second : nullptr;
            },
            [this](Handle at, const Refs& loans) {
                borrow_undo::note_fill(memo_, at);
                memo_[at] = {true, loans};
            },
            [](const Refs& loans) { return loans; },
            [](Refs& into, const Refs& from) { Ops::unite(into, from); }, true);
    }
    // D411 / D432 (SCC fold): Tarjan over the regions under `region` with no valid memo entry
    // (`hit(handle)` -> the entry or null); every region of a finished strongly connected
    // component (one loop's phis: they hold each other) gets the component's value (`put`), so
    // each region is walked once until a change it reaches. A region's value = `leaf(base)`
    // joined with its subs' values. 1 unit per region visited and per memoized (or, with
    // `stop_fixed`, fixed) region it stops at. `stop_fixed` (materialize): a fixed sub
    // contributes `leaf(*fixed)` without a visit; else (summaries: escape, permits) a fixed
    // region is walked like any other (its subs, or its base at a leaf), memoized too (fixed
    // regions never change: their generation stays 0). Every non-fixed region visited is
    // marked seen (`unseen = false`), so a later change below it bumps the generations above:
    // a caller's memo keyed by (handle, generation) stays exact.
    template <class V, class Hit, class Put, class Leaf, class Join>
    V fold(Handle region, Hit&& hit, Put&& put, Leaf&& leaf, Join&& join,
           bool stop_fixed = false) const {
        struct Info {
            uint32_t index;
            uint32_t low;
            bool open;
            V value;
        };
        std::unordered_map<Handle, Info> info;
        std::vector<Handle> open;
        std::vector<std::pair<Handle, size_t>> frames;
        uint32_t next = 0;
        auto enter = [&](Handle at) {
            if (charge_) {
                charge_(1);
            }
            if (!at->fixed) {
                borrow_undo::note_value(at->unseen);
                at->unseen = false;
            }
            auto& mine = info.emplace(at, Info{next, next, true, V()}).first->second;
            if (at->base) {
                join(mine.value, leaf(*at->base));
            }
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
                if (stop_fixed && sub->fixed) {
                    if (charge_) {
                        charge_(1);
                    }
                    join(mine.value, leaf(*sub->fixed));
                    continue;
                }
                if (auto seen = info.find(sub); seen != info.end()) {
                    if (seen->second.open) {
                        mine.low = std::min(mine.low, seen->second.index);
                    } else {
                        join(mine.value, seen->second.value);
                    }
                    continue;
                }
                if (const auto* memo = hit(sub)) {
                    if (charge_) {
                        charge_(1);
                    }
                    join(mine.value, *memo);
                    continue;
                }
                enter(sub);
                continue;
            }
            const Handle done = at;
            frames.pop_back();
            if (mine.low == mine.index) {
                V value{};
                size_t from = open.size();
                while (open[from - 1] != done) {
                    --from;
                }
                --from;
                for (size_t i = from; i < open.size(); ++i) {
                    join(value, info.at(open[i]).value);
                }
                for (size_t i = from; i < open.size(); ++i) {
                    Info& member = info.at(open[i]);
                    member.open = false;
                    member.value = value;
                    put(open[i], value);
                }
                open.resize(from);
            }
            if (!frames.empty()) {
                Info& parent = info.at(frames.back().first);
                const Info& child = info.at(done);
                if (child.open) {
                    parent.low = std::min(parent.low, child.low);
                } else {
                    join(parent.value, child.value);
                }
            }
        }
        return info.at(region).value;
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

} // namespace crux::borrow_sparse
