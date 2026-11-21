#pragma once

// Interned borrow-analysis facts (borrow-sparse.md sp2, D172): hash-consed sets of loans / permits
// and the per-body place index. Every table here belongs to one body's analysis (BorrowChecker owns
// it, so it is freed with the body) and grows only through metered operations: each node built,
// each memo probe and each place-trie step charges the work meter, so a table's size is bounded by
// the body's units (budget O(source), D107).

#include "borrow_undo.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace crux::borrow_place {

using Charge = void (*)(uint64_t);

inline size_t mix(size_t seed, size_t value) {
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

// Placeholder item of a plain key set: one per key.
struct NoItem {
    bool operator==(const NoItem&) const = default;
    bool operator<(const NoItem&) const {
        return false;
    }
};
struct NoItemTraits {
    static size_t hash(const NoItem&) {
        return 0;
    }
    static uint64_t words(const NoItem&) {
        return 0;
    }
};

// Hash-consed big-endian Patricia trees over non-negative int keys (Okasaki & Gill 1998). A key
// carries a sorted bucket of items (one NoItem for a plain set), so in-order traversal yields (key,
// item) ascending: the order of a sorted vector of the same elements. Equal sets are the same node
// id (canonical shape + hash-consing), so copy and == are O(1); union and difference memoize per
// node pair, so re-joining states that share structure costs what differs. Id 0 is the empty set.
template <class Item, class Traits> class SetPool {
  public:
    using Id = uint32_t;
    struct Node {
        uint32_t prefix = 0; // leaf: the key; branch: the bits above `mask`
        uint32_t mask = 0;   // 0 = leaf; else the branching bit
        Id left = 0, right = 0;
        uint64_t size = 0;
        size_t hash = 0;
        std::vector<Item> bucket; // leaf only, sorted, non-empty
    };

    explicit SetPool(Charge charge) : charge(charge), interned(16, Hasher{this}, Equal{this}) {
        nodes.emplace_back(); // id 0: empty
    }
    SetPool(const SetPool&) = delete;
    SetPool& operator=(const SetPool&) = delete;

    const Node& node(Id id) const {
        return nodes[id];
    }
    uint64_t size(Id id) const {
        return nodes[id].size;
    }
    Id leaf(int key, std::vector<Item> bucket) {
        if (key < 0) {
            throw std::logic_error("internal error: negative key in an interned borrow set");
        }
        Node candidate;
        candidate.prefix = static_cast<uint32_t>(key);
        candidate.size = bucket.size();
        candidate.bucket = std::move(bucket);
        size_t hash = mix(0x51ed27, candidate.prefix);
        uint64_t words = 1;
        for (const auto& item : candidate.bucket) {
            hash = mix(hash, Traits::hash(item));
            words += 1 + Traits::words(item);
        }
        candidate.hash = hash;
        charge(words);
        return intern(std::move(candidate));
    }
    Id insert(Id set, int key, Item item) {
        std::vector<Item> bucket;
        bucket.push_back(std::move(item));
        return unite(set, leaf(key, std::move(bucket)));
    }
    bool contains(Id set, int key) const {
        const auto k = static_cast<uint32_t>(key);
        while (set != 0) {
            const auto& n = nodes[set];
            if (n.mask == 0) {
                return n.prefix == k;
            }
            if (!match(k, n.prefix, n.mask)) {
                return false;
            }
            set = (k & n.mask) == 0 ? n.left : n.right;
        }
        return false;
    }
    Id unite(Id a, Id b) {
        if (a == b || b == 0) {
            return a;
        }
        if (a == 0) {
            return b;
        }
        const auto key = a < b ? std::pair{a, b} : std::pair{b, a};
        // A memo hit is O(1) and only reached from a charged miss (at most two each) or a
        // charged caller: a unit per miss bounds the whole walk.
        if (auto found = unions.find(key); found != unions.end()) {
            return found->second;
        }
        charge(1);
        const Id result = merge(a, b);
        borrow_undo::note_fill(unions, key);
        unions.emplace(key, result);
        return result;
    }
    // a minus the keys of b (b's items are ignored: whole keys leave). One pool only: the memo key
    // is the id pair, so both sides must be ids of this pool.
    Id minus(Id a, Id b) {
        if (a == 0 || b == 0) {
            return a;
        }
        if (a == b) {
            return 0;
        }
        const uint64_t key = (static_cast<uint64_t>(a) << 32) | b;
        if (auto found = differences.find(key); found != differences.end()) {
            return found->second;
        }
        charge(1);
        const Id result = subtract(a, b);
        borrow_undo::note_fill(differences, key);
        differences.emplace(key, result);
        return result;
    }
    // Calls f(key, item) in ascending order; iterative (the depth is at most 33 nodes).
    template <class F> void for_each(Id set, F&& f) const {
        if (set == 0) {
            return;
        }
        std::vector<Id> stack{set};
        while (!stack.empty()) {
            const auto& n = nodes[stack.back()];
            stack.pop_back();
            if (n.mask == 0) {
                for (const auto& item : n.bucket) {
                    f(static_cast<int>(n.prefix), item);
                }
            } else {
                stack.push_back(n.right);
                stack.push_back(n.left);
            }
        }
    }
    // Ascending (key, item) iterator: a stack of at most 33 node ids.
    class Iterator {
        const SetPool* pool = nullptr;
        std::vector<Id> stack;
        Id leaf_id = 0;
        size_t index = 0;
        void descend() {
            while (!stack.empty()) {
                const Id id = stack.back();
                stack.pop_back();
                const auto& n = pool->nodes[id];
                if (n.mask == 0) {
                    leaf_id = id;
                    index = 0;
                    return;
                }
                stack.push_back(n.right);
                stack.push_back(n.left);
            }
            leaf_id = 0;
        }

      public:
        using value_type = Item;
        using difference_type = std::ptrdiff_t;
        using reference = const Item&;
        using pointer = const Item*;
        using iterator_category = std::forward_iterator_tag;
        Iterator() = default;
        Iterator(const SetPool* pool, Id set) : pool(pool) {
            if (set != 0) {
                stack.push_back(set);
                descend();
            }
        }
        const Item& operator*() const {
            return pool->nodes[leaf_id].bucket[index];
        }
        const Item* operator->() const {
            return &**this;
        }
        int key() const {
            return static_cast<int>(pool->nodes[leaf_id].prefix);
        }
        Iterator& operator++() {
            if (++index == pool->nodes[leaf_id].bucket.size()) {
                descend();
            }
            return *this;
        }
        Iterator operator++(int) {
            auto old = *this;
            ++*this;
            return old;
        }
        bool operator==(const Iterator& other) const {
            return leaf_id == other.leaf_id && (leaf_id == 0 || index == other.index);
        }
    };
    // Security test hook: interned nodes + memo entries (all freed with the pool).
    size_t footprint() const {
        return nodes.size() + unions.size() + differences.size();
    }

  private:
    struct Hasher {
        const SetPool* pool;
        size_t operator()(Id id) const {
            return pool->nodes[id].hash;
        }
    };
    struct Equal {
        const SetPool* pool;
        bool operator()(Id a, Id b) const {
            const auto& x = pool->nodes[a];
            const auto& y = pool->nodes[b];
            return x.hash == y.hash && x.prefix == y.prefix && x.mask == y.mask &&
                   x.left == y.left && x.right == y.right && x.bucket == y.bucket;
        }
    };
    struct PairHash {
        size_t operator()(const std::pair<Id, Id>& key) const {
            return mix(key.first, key.second);
        }
    };

    static bool match(uint32_t key, uint32_t prefix, uint32_t mask) {
        const uint64_t high = ~((static_cast<uint64_t>(mask) << 1) - 1);
        return (key & high) == prefix;
    }
    static uint32_t prefix_above(uint32_t key, uint32_t mask) {
        const uint64_t high = ~((static_cast<uint64_t>(mask) << 1) - 1);
        return static_cast<uint32_t>(key & high);
    }
    Id intern(Node candidate) {
        if (nodes.size() >= UINT32_MAX) {
            throw std::length_error("internal error: interned borrow set ids exhausted");
        }
        nodes.push_back(std::move(candidate));
        const Id id = static_cast<Id>(nodes.size() - 1);
        auto [found, inserted] = interned.insert(id);
        if (!inserted) {
            nodes.pop_back();
            return *found;
        }
        return id;
    }
    Id branch(uint32_t prefix, uint32_t mask, Id left, Id right) {
        if (left == 0) {
            return right;
        }
        if (right == 0) {
            return left;
        }
        // Uncharged: only merge / subtract call it, once per charged memo miss.
        Node candidate;
        candidate.prefix = prefix;
        candidate.mask = mask;
        candidate.left = left;
        candidate.right = right;
        candidate.size = nodes[left].size + nodes[right].size;
        candidate.hash = mix(mix(mix(mix(0x7a3c, prefix), mask), left), right);
        return intern(std::move(candidate));
    }
    Id join(uint32_t pa, Id a, uint32_t pb, Id b) {
        const uint32_t mask = std::bit_floor(pa ^ pb);
        const uint32_t prefix = prefix_above(pa, mask);
        return (pa & mask) == 0 ? branch(prefix, mask, a, b) : branch(prefix, mask, b, a);
    }
    Id merge(Id a, Id b) {
        // Recursive calls append nodes (the vector may move): read the fields first.
        const auto& na = nodes[a];
        const auto& nb = nodes[b];
        if (na.mask == 0 && nb.mask == 0) {
            if (na.prefix != nb.prefix) {
                return join(na.prefix, a, nb.prefix, b);
            }
            // The bucket union reads every item of both sides: |A| + |B| (+ their words), not 1.
            uint64_t words = 0;
            for (const auto* side : {&na.bucket, &nb.bucket}) {
                for (const auto& item : *side) {
                    words += 1 + Traits::words(item);
                }
            }
            charge(words);
            std::vector<Item> bucket;
            bucket.reserve(na.bucket.size() + nb.bucket.size());
            std::set_union(na.bucket.begin(), na.bucket.end(), nb.bucket.begin(), nb.bucket.end(),
                           std::back_inserter(bucket));
            if (bucket.size() == na.bucket.size()) {
                return a;
            }
            if (bucket.size() == nb.bucket.size()) {
                return b;
            }
            return leaf(static_cast<int>(na.prefix), std::move(bucket));
        }
        const uint32_t pa = na.prefix, ma = na.mask, pb = nb.prefix, mb = nb.mask;
        const Id al = na.left, ar = na.right, bl = nb.left, br = nb.right;
        // A leaf's mask 0 ranks below every branch bit.
        if (ma == mb && pa == pb) {
            const Id left = unite(al, bl);
            return branch(pa, ma, left, unite(ar, br));
        }
        if (ma > mb && match(pb, pa, ma)) {
            return (pb & ma) == 0 ? branch(pa, ma, unite(al, b), ar)
                                  : branch(pa, ma, al, unite(ar, b));
        }
        if (mb > ma && match(pa, pb, mb)) {
            return (pa & mb) == 0 ? branch(pb, mb, unite(a, bl), br)
                                  : branch(pb, mb, bl, unite(a, br));
        }
        return join(pa, a, pb, b);
    }
    Id subtract(Id a, Id b) {
        // Copy the fields before recursion appends nodes.
        const auto& na = nodes[a];
        const auto& nb = nodes[b];
        const uint32_t pa = na.prefix, ma = na.mask, pb = nb.prefix, mb = nb.mask;
        const Id al = na.left, ar = na.right;
        const Id bl = nb.left, br = nb.right;
        if (ma == 0) {
            return contains(b, static_cast<int>(pa)) ? 0 : a;
        }
        if (mb == 0) {
            if (!match(pb, pa, ma)) {
                return a;
            }
            return (pb & ma) == 0 ? branch(pa, ma, minus(al, b), ar)
                                  : branch(pa, ma, al, minus(ar, b));
        }
        if (ma == mb && pa == pb) {
            const Id left = minus(al, bl);
            return branch(pa, ma, left, minus(ar, br));
        }
        if (ma > mb && match(pb, pa, ma)) {
            return (pb & ma) == 0 ? branch(pa, ma, minus(al, b), ar)
                                  : branch(pa, ma, al, minus(ar, b));
        }
        if (mb > ma && match(pa, pb, mb)) {
            return minus(a, (pa & mb) == 0 ? bl : br);
        }
        return a;
    }

    Charge charge;
    // A deque: an iterator hands out references to bucket items while the loop body interns more.
    std::deque<Node> nodes;
    std::unordered_set<Id, Hasher, Equal> interned;
    std::unordered_map<std::pair<Id, Id>, Id, PairHash> unions;
    std::unordered_map<uint64_t, Id> differences;
};

using IdPool = SetPool<NoItem, NoItemTraits>;

// Root of a place: a local's storage, the referent of a reference parameter or a global (its link
// name interned per body), as one int key (kind in the low two bits), so root tables are id-keyed
// instead of keyed by "local:N" / "parameter:N" / "global:name" strings.
struct Root {
    uint64_t key = 0;
    static Root local(int symbol) {
        return make(symbol, 0);
    }
    static Root parameter(int symbol) {
        return make(symbol, 1);
    }
    static Root global(int index) {
        return make(index, 2);
    }
    bool is_local() const {
        return (key & 3) == 0;
    }
    bool is_parameter() const {
        return (key & 3) == 1;
    }
    int symbol() const {
        return static_cast<int>(static_cast<uint32_t>(key >> 2));
    }
    static Root make(int symbol, uint64_t kind) {
        return {(static_cast<uint64_t>(static_cast<uint32_t>(symbol)) << 2) | kind};
    }
    bool operator==(const Root&) const = default;
    bool operator<(const Root& other) const {
        return key < other.key;
    }
};
struct RootHash {
    size_t operator()(const Root& root) const {
        return std::hash<uint64_t>{}(root.key);
    }
};

// Per-body place trie (D172): one node per (root, field path) a loan was taken on. Each node counts
// the loans {all, exclusive} at it and in its subtree, and the subtree loans below its
// returned-origin children, so "may any loan of this kind overlap the place?" (the rule of
// `overlaps` in borrowing.cpp: prefixes, extensions and differing returned origins) is O(path
// length), not a scan of the root's loans.
class PlaceIndex {
  public:
    using IsOrigin = bool (*)(size_t);
    PlaceIndex(Charge charge, IsOrigin origin) : charge(charge), origin(origin) {}
    // Returns the node of (root, fields), creating the missing path (one unit per field).
    uint32_t add_loan(Root root, const std::vector<size_t>& fields, bool exclusive);
    // Loans of the kind (all, or exclusive only) that overlap (root, fields).
    uint64_t overlapping(Root root, const std::vector<size_t>& fields, bool exclusive_only) const;
    // Any loan ever taken on this root.
    bool loaned(Root root) const {
        return roots.contains(root);
    }
    size_t footprint() const {
        return nodes.size() + edges.size();
    }

  private:
    struct Count {
        uint64_t all = 0, exclusive = 0;
        uint64_t of(bool exclusive_only) const {
            return exclusive_only ? exclusive : all;
        }
        void add(bool is_exclusive) {
            ++all;
            exclusive += is_exclusive ? 1 : 0;
        }
    };
    struct Node {
        uint32_t parent = UINT32_MAX;
        size_t label = 0;
        bool origin_label = false;
        Count at, subtree, origin_children;
    };
    // (parent node, label) -> child node: one map for the trie, so a node stays a plain value.
    struct Edge {
        uint32_t parent;
        size_t label;
        bool operator==(const Edge&) const = default;
    };
    struct EdgeHash {
        size_t operator()(const Edge& edge) const noexcept {
            return mix(edge.parent, edge.label);
        }
    };
    uint32_t child(uint32_t parent, size_t label) const {
        const auto found = edges.find({parent, label});
        return found == edges.end() ? UINT32_MAX : found->second;
    }
    Charge charge;
    IsOrigin origin;
    std::vector<Node> nodes;
    std::unordered_map<Root, uint32_t, RootHash> roots;
    std::unordered_map<Edge, uint32_t, EdgeHash> edges;
};

} // namespace crux::borrow_place
