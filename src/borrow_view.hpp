#pragma once

// The borrow rules' only window on a flow state (borrow-sparse.md sp4, D156). Rule code in
// borrowing.cpp reads and writes a state through the methods below, never its members, so a
// hook (sp6h static defs; the sp5 sparse shadow until sp6j) can observe every def behind the
// same calls. Dense impl = `Dense<Traits>`: borrowing.cpp's State, a CoW trie of locals plus the
// per-path lists (holder / pending indexes, held temporaries, defers, prune candidates).
//
// Whole-state uses (sp4 inventory, Notes `### sp4`): `for_each_local` (borrower debug scan, exit
// pending scan), `borrowers()` (loan checks, prune, close), `pending()` (exit checks), `held()`
// (active loans, statement temporaries), `deferred()` (active loans), `touched()` (prune).
//
// Traits supplies the element types, the work meter and the joins of the parts this header does
// not interpret: Locals (find / at / set / erase / for_each / merge / ==), Local, Ids (IdSet),
// Held, Deferred, charge(units), facts(Deferred), join_local(int symbol, Local&, const Local&),
// join_deferred(std::vector<Deferred>&, const std::vector<Deferred>&), wrote(id) (each local def
// the mutators make: the static-defs hook's write log), masked() / has_refs(Local) /
// drop_refs(Local&) (D186 stale-reference mask, on under the sparse engine), revived() (a write
// that cleared a stale local's references first: the forward-work `revives` counter).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace crux::borrow_view {

template <class Traits> class Dense {
  public:
    using Locals = typename Traits::Locals;
    using Local = typename Traits::Local;
    using Ids = typename Traits::Ids;
    using Held = typename Traits::Held;
    using Deferred = typename Traits::Deferred;

    Dense() = default;
    // Copy-on-write (D105): the locals are shared, so a copy costs the lists it duplicates.
    Dense(const Dense& other)
        : storage((Traits::charge(copy_units(other)), other.storage)), borrowers_(other.borrowers_),
          pending_(other.pending_), held_(other.held_), deferred_(other.deferred_),
          touched_((Traits::charge(other.touched_.size()), other.touched_)),
          held_results_(other.held_results_), reachable_(other.reachable_) {}
    Dense(Dense&&) noexcept = default;
    Dense& operator=(const Dense& other) {
        Dense replacement(other);
        *this = std::move(replacement);
        return *this;
    }
    Dense& operator=(Dense&&) noexcept = default;

    // Locals. Reads never unshare the CoW trie; local_mut copies the shared path and leaf.
    const Local* local(int id) const {
        return storage.find(id);
    }
    bool has_local(int id) const {
        return storage.contains(id);
    }
    const Local& local_at(int id) const {
        return storage.at(id);
    }
    // D186 revive: under the mask a local the holder index dropped has no references; writing
    // it clears the stale ones first (dense had cleared them at the prune).
    Local& local_mut(int id) {
        Traits::wrote(id);
        if (Traits::masked()) {
            const Local* now = storage.find(id);
            if (now && Traits::has_refs(*now) && !borrowers_.contains(id)) {
                Local& local = storage.at(id);
                Traits::drop_refs(local);
                Traits::revived();
                return local;
            }
        }
        return storage.at(id);
    }
    void set_local(int id, Local local) {
        Traits::wrote(id);
        storage.set(id, std::move(local));
    }
    void erase_local(int id) {
        Traits::wrote(id);
        storage.erase(id);
    }
    // Whole-state: f(symbol, local) in symbol order.
    template <class F> void for_each_local(F f) const {
        storage.for_each(std::move(f));
    }

    // Holder index: a superset of the locals that may hold references.
    const Ids& borrowers() const {
        return borrowers_;
    }
    void add_borrower(int id) {
        borrowers_.insert(id);
    }
    void drop_borrowers(const Ids& ids) {
        borrowers_ = borrowers_.minus(ids);
    }
    // Pending index: a superset of the locals whose pending_results may be non-empty.
    const Ids& pending() const {
        return pending_;
    }
    void add_pending(int id) {
        pending_.insert(id);
    }
    void drop_pending(const Ids& ids) {
        pending_ = pending_.minus(ids);
    }

    // Held temporaries of the statement being checked (a stack).
    const std::vector<Held>& held() const {
        return held_;
    }
    void hold(Held held) {
        held_.push_back(std::move(held));
    }
    template <class It> void append_held(It first, It last) {
        held_.insert(held_.end(), std::move(first), std::move(last));
    }
    void truncate_held(size_t size) {
        held_.resize(size);
    }
    void clear_held() {
        held_.clear();
    }
    void set_held(std::vector<Held> held) {
        held_ = std::move(held);
    }
    // Earlier arguments must survive a later `try`. The interned slot set
    // keeps checkpoints constant-size, like the pending-local index.
    struct HeldResults {
        bool definite = false;
        Ids slots;
        bool operator==(const HeldResults&) const = default;
    };
    HeldResults held_results() const {
        return held_results_;
    }
    void set_held_results(HeldResults results) {
        held_results_ = results;
    }

    // Registered defers (site-unique).
    const std::vector<Deferred>& deferred() const {
        return deferred_;
    }
    void defer(Deferred action) {
        deferred_.push_back(std::move(action));
    }
    template <class P> void drop_deferred_if(P predicate) {
        std::erase_if(deferred_, predicate);
    }

    // Prune candidates besides the point's death list (sp3, D155); not part of the fixpoint.
    const std::vector<int>& touched() const {
        return touched_;
    }
    void touch(int id) {
        touched_.push_back(id);
    }
    template <class It> void touch_all(It first, It last) {
        touched_.insert(touched_.end(), std::move(first), std::move(last));
    }
    void clear_touched() {
        touched_.clear();
    }

    bool reachable() const {
        return reachable_;
    }
    void set_reachable(bool reachable) {
        reachable_ = reachable;
    }

    // D189: under the mask the raw storage (stale references included) plus the holder index
    // (interned: one id compare); stricter than the masked view, so it can only cost extra runs.
    bool operator==(const Dense& other) const {
        Traits::charge(1 + other.held_.size() + other.deferred_.size());
        return held_results_ == other.held_results_ && reachable_ == other.reachable_ &&
               held_ == other.held_ && deferred_ == other.deferred_ &&
               (!Traits::masked() || borrowers_ == other.borrowers_) && storage == other.storage;
    }

    // Joins b into a (D105): locals both share are skipped; join_local charges each pair (and
    // gets the symbol: the sparse engine's keyed join slot, sp6e3). Under
    // the mask (D186) a side that does not index a local adds none of its stale references.
    static Dense unite(Dense a, const Dense& b) {
        if (!a.reachable_) {
            return b;
        }
        if (!b.reachable_) {
            return a;
        }
        Traits::charge(1 + b.held_.size() + a.held_.size() + b.deferred_.size());
        a.held_results_.definite |= b.held_results_.definite;
        if (!b.held_results_.slots.empty()) {
            a.held_results_.slots.merge(b.held_results_.slots);
        }
        if (!a.deferred_.empty() || !b.deferred_.empty()) {
            Traits::join_deferred(a.deferred_, b.deferred_);
        }
        if (!Traits::masked()) {
            a.storage.merge(b.storage, [](int id, Local& mine, const Local& theirs) {
                Traits::join_local(id, mine, theirs);
            });
        } else {
            a.storage.merge(b.storage, [&](int id, Local& mine, const Local& theirs) {
                if (Traits::has_refs(mine) && !a.borrowers_.contains(id)) {
                    Traits::drop_refs(mine);
                }
                if (Traits::has_refs(theirs) && !b.borrowers_.contains(id)) {
                    Local unindexed = theirs;
                    Traits::drop_refs(unindexed);
                    Traits::join_local(id, mine, unindexed);
                    return;
                }
                Traits::join_local(id, mine, theirs);
            });
        }
        a.borrowers_.merge(b.borrowers_);
        a.pending_.merge(b.pending_);
        Traits::charge(b.touched_.size());
        a.touched_.insert(a.touched_.end(), b.touched_.begin(), b.touched_.end());
        for (const auto& held : b.held_) {
            if (std::find(a.held_.begin(), a.held_.end(), held) == a.held_.end()) {
                a.held_.push_back(held);
            }
        }
        return a;
    }

  private:
    static uint64_t copy_units(const Dense& state) {
        uint64_t total = 1 + state.held_.size();
        for (const auto& action : state.deferred_) {
            total += Traits::facts(action);
        }
        return total;
    }

    Locals storage;
    // Ids of the locals that may hold references (a superset: references only come from store,
    // a field assignment and unite): the only locals prune() can change, so it visits these
    // instead of every local after each expression (O(nodes x locals) otherwise). prune drops
    // an id once it cleared the local, close drops the ids it erases, unite unions the sets.
    // The visits that cost per-holder work are on the work meter: prune charges one unit per
    // holder, a join the set it takes in, a close that erases a holder the set (a copy is one
    // vector copy and stays at 1 + held + deferred; the copy of locals no longer costs, D105).
    // Holder index (sp2): interned, so a copy is O(1) and a join a memoized union (metered).
    Ids borrowers_;
    // Pending index (sp2): a superset of the locals whose pending_results may be non-empty (store,
    // reinstate, a field write and unite add; close drops), so exit checks visit these, not every
    // local.
    Ids pending_;
    std::vector<Held> held_;
    std::vector<Deferred> deferred_;
    // The locals read (place_paths) or given references (store, field write) since the last
    // prune, as a holder can die at its last read or hold references it is never live with. A
    // prune checks and clears them; operator== ignores it.
    std::vector<int> touched_;
    HeldResults held_results_;
    bool reachable_ = true;
};

} // namespace crux::borrow_view
