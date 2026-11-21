// R4a+ sp6e1 (borrow-sparse.md Notes `### sp6e slices`): the per-body loan region table
// (`borrow_sparse::Regions`) on its own: base hash-consing, pair union memo, keyed phi
// keep / replace / self-grow, materialize through cycles. Prints "ok" and exits 0, or prints
// the failed check and exits 1.
#include "borrow_sparse.hpp"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <initializer_list>
#include <stdexcept>

namespace {
// A loan set over loans 0..63 as a bitmask (its own interned id).
struct Refs {
    uint64_t bits = 0;
    Refs() = default;
    Refs(std::initializer_list<int> loans) {
        for (const int loan : loans) {
            bits |= uint64_t{1} << loan;
        }
    }
    bool operator==(const Refs&) const = default;
};
struct Ops {
    static void unite(Refs& mine, const Refs& theirs) {
        mine.bits |= theirs.bits;
    }
    static uint64_t key(const Refs& refs) {
        return refs.bits;
    }
};
using Table = crux::borrow_sparse::Regions<Refs, Ops>;

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}
} // namespace

static void charged_check();
static void nary_check();
static void nits_check();

static void run() {
    Table table;
    // Bases: empty -> null; equal sets -> one region.
    check(table.base({}) == nullptr, "empty base is null");
    const auto a = table.base({1, 2});
    const auto b = table.base({3});
    check(a && a == table.base({2, 1}), "equal sets share one base");
    check(a != b && table.size() == 2, "distinct sets, two regions");
    // Unions: identities, one region per unordered pair.
    check(table.unite(nullptr, a) == a && table.unite(a, nullptr) == a, "null is the identity");
    check(table.unite(a, a) == a, "a + a == a");
    const auto ab = table.unite(a, b);
    check(ab == table.unite(b, a) && table.size() == 3, "pair union memoized, unordered");
    check(table.materialize(ab) == Refs({1, 2, 3}), "union materializes both");
    check(table.unite(ab, a) == ab, "phi-free superset absorbs its subset (D407)");
    const auto c4 = table.base({4});
    check(table.unite(ab, c4) != ab && table.unite(ab, c4) != c4, "a new loan makes a union");
    // Phis: one operand and no phi -> the operand; several -> the key's region.
    check(table.phi({1, 7}, {a}, false) == a, "single operand, no phi");
    check(table.phi({1, 7}, {}, false) == nullptr, "no operand, no phi");
    const auto c = table.base({4});
    const auto p = table.phi({1, 7}, {a, b}, false);
    check(p && table.materialize(p) == Refs({1, 2, 3}), "phi = its operands");
    // Non-head re-run: this run's operands replace the subs (same region).
    check(table.phi({1, 7}, {a, c}, false) == p, "non-head phi keeps its region");
    check(table.materialize(p) == Refs({1, 2, 4}), "non-head phi takes this run's operands");
    // Loop head (keep): grows, never drops an operand.
    const auto h = table.phi({2, 7}, {a, b}, true);
    check(table.phi({2, 7}, {c}, true) == h, "head phi keeps its region");
    check(table.materialize(h) == Refs({1, 2, 3, 4}), "head phi grows");
    // Self operand (flowed back around a loop): grows like a head.
    const auto q = table.phi({3, 7}, {a, b}, false);
    check(table.phi({3, 7}, {q, c}, false) == q, "self phi keeps its region");
    check(table.materialize(q) == Refs({1, 2, 3, 4}), "self phi grows, keeps old operands");
    // A different symbol at the same block is a different key.
    check(table.phi({3, 8}, {a, b}, false) != q, "phi keyed by (block, slot)");
    // Materialize through a cycle (h is its own sub's sub).
    const auto loop = table.phi({4, 1}, {h, c}, false);
    table.phi({2, 7}, {loop}, true);
    check(table.materialize(loop) == Refs({1, 2, 3, 4}), "cycle materializes once");
    charged_check();
}

// sp6e2: growth is charged (a region 1, a sub edge 1) and footprint == units charged for it;
// a repeat base / union / identity charges nothing; materialize 1 per region visited.
uint64_t spent = 0;
void meter(uint64_t units) {
    spent += units;
}
static void charged_check() {
    Table table(meter);
    const auto a = table.base({1});
    const auto b = table.base({2});
    check(spent == 2 && table.footprint() == 2, "two bases, two units");
    const auto ab = table.unite(a, b);
    check(spent == 5 && table.footprint() == 5, "union: region + 2 edges");
    table.base({1});
    table.unite(b, a);
    table.unite(a, nullptr);
    check(spent == 5, "repeats and identities charge nothing");
    const auto c = table.base({3});
    const auto p = table.phi({1, 1}, {a, b, c}, true);
    check(spent == 10 && table.footprint() == 10, "phi: region + 3 edges");
    check(table.phi({1, 1}, {ab}, true) == p, "head phi keeps its region");
    check(spent == 11 && table.footprint() == 11, "head grows one edge");
    const auto q = table.phi({2, 1}, {a, b}, false);
    table.phi({2, 1}, {a, c}, false);
    check(table.footprint() == 14 && spent == 16, "non-head replace keeps footprint = edges held");
    const uint64_t before = spent;
    table.materialize(q);
    check(spent == before + 3, "materialize charges per region visited");
    table.materialize(q);
    check(spent == before + 3, "D411: a valid memo entry is uncharged");
    nary_check();
}

// D411: a non-head phi's block join gathers every pair's operands and takes them once at
// end_join; memo entries drop only when a phi under them changes (SCC memo).
static void nary_check() {
    Table table(meter);
    const auto a = table.base({1});
    const auto b = table.base({2});
    const auto c = table.base({3});
    table.begin_join();
    const auto p = table.phi({5, 1}, {a, b}, false);
    check(table.phi({5, 1}, {p, c}, false) == p, "later pair keeps the phi");
    table.end_join();
    check(table.materialize(p) == Refs({1, 2, 3}), "three preds, one phi");
    const uint64_t before = spent;
    const uint64_t held = table.footprint();
    table.begin_join();
    table.phi({5, 1}, {a, b}, false);
    table.phi({5, 1}, {p, c}, false);
    table.end_join();
    check(spent == before && table.footprint() == held, "same operands: no replace, no charge");
    check(table.materialize(p) == Refs({1, 2, 3}), "memo kept");
    // a loop: head h over {a, inner}, inner over {h, b}; one SCC
    const auto d = table.base({4});
    const auto h = table.phi({6, 1}, {a, d}, true);
    table.begin_join();
    const auto inner = table.phi({7, 1}, {h, b}, false);
    table.end_join();
    table.phi({6, 1}, {inner}, true);
    check(table.materialize(h) == Refs({1, 2, 4}) && table.materialize(inner) == Refs({1, 2, 4}),
          "SCC members share loans");
    table.phi({6, 1}, {c}, true); // the head grows: both members' entries drop
    check(table.materialize(inner) == Refs({1, 2, 3, 4}), "growth reaches the member's memo");
    // p (unrelated) keeps its entry: materialize uncharged
    const uint64_t kept = spent;
    table.materialize(p);
    check(spent == kept, "an unrelated phi's memo survives");
    nits_check();
}

// D412 (sp6e3 slice 3 review): peek leaves the change marks alone; a budget throw inside a
// change's charge leaves no valid stale memo entry; super edges are kept once per pair.
uint64_t limit = UINT64_MAX;
void limited(uint64_t units) {
    spent += units;
    if (spent > limit) {
        throw std::runtime_error("budget");
    }
}
// A loop h <-> inner, memoized, then the head grows twice; `peek` between the growths.
static uint64_t growth_units(bool peek) {
    Table table(meter);
    const auto a = table.base({1});
    const auto b = table.base({2});
    const auto h = table.phi({6, 1}, {a, table.base({4})}, true);
    table.begin_join();
    const auto inner = table.phi({7, 1}, {h, b}, false);
    table.end_join();
    table.phi({6, 1}, {inner}, true);
    table.materialize(inner);
    const uint64_t before = spent;
    table.phi({6, 1}, {table.base({3})}, true);
    if (peek) {
        check(table.peek(inner) == Refs({1, 2, 3, 4}), "peek sees the growth");
    }
    table.phi({6, 1}, {table.base({5})}, true);
    return spent - before;
}
static void nits_check() {
    check(growth_units(false) == growth_units(true),
          "D412: peek (CROSSCHECK) charges nothing later");
    Table table(limited);
    const auto a = table.base({1});
    const auto h = table.phi({6, 1}, {a, table.base({4})}, true);
    table.begin_join();
    const auto inner = table.phi({7, 1}, {h, table.base({2})}, false);
    table.end_join();
    table.phi({6, 1}, {inner}, true);
    check(table.materialize(h) == Refs({1, 2, 4}), "memoized loop");
    const auto c = table.base({3});
    limit = spent + 1; // the new edge fits, the change's marks do not
    bool threw = false;
    try {
        table.phi({6, 1}, {c}, true);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    limit = UINT64_MAX;
    check(threw, "D412: the change's charge refuses");
    check(table.materialize(h) == Refs({1, 2, 3, 4}), "D412: no stale memo after a refused change");
    // p and q (replaced outside a block join) alternate over the same mutable operand m: one
    // super entry per pair
    Table plain(meter);
    const auto x = plain.base({1});
    const auto y = plain.base({2});
    const auto m = plain.phi({1, 1}, {x, plain.base({4})}, true);
    const auto p0 = plain.phi({8, 1}, {m, x}, false);
    const auto q0 = plain.phi({9, 1}, {m, y}, false);
    for (int i = 0; i < 4; ++i) {
        plain.phi({8, 1}, {m, i % 2 ? x : y}, false);
        plain.phi({9, 1}, {m, i % 2 ? y : x}, false);
    }
    size_t to_p = 0;
    for (const auto* super : m->supers) {
        to_p += super == p0;
    }
    check(q0 != p0 && to_p == 1, "D412: a super edge is kept once");
}

int main() {
    try {
        run();
    } catch (const std::exception& error) {
        std::printf("FAIL %s\n", error.what());
        return 1;
    }
    if (failures) {
        return 1;
    }
    std::printf("ok borrow regions\n");
    return 0;
}
