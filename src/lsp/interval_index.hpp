#pragma once
// Static stabbing index over byte intervals: which intervals contain an offset, in O(k log n)
// worst case (k = hits) instead of a scan of every resolution-index entry per hover /
// definition (R3b.5).
#include <cstddef>
#include <vector>

namespace crux::lsp {
class IntervalIndex {
  public:
    struct Entry {
        size_t start = 0, end = 0; // both inclusive, like resolve_at's matching
        size_t id = 0;             // the caller's position of the interval
    };
    IntervalIndex() = default;
    explicit IntervalIndex(std::vector<Entry> entries);
    // Ids of every interval with start <= offset <= end, ascending.
    std::vector<size_t> containing(size_t offset) const;
    size_t size() const {
        return sorted.size();
    }

  private:
    void collect(size_t node, size_t low, size_t high, size_t limit, size_t offset,
                 std::vector<size_t>& out) const;
    std::vector<Entry> sorted;   // by start, then id
    std::vector<size_t> max_end; // segment tree (1-based) of the largest end per sorted range
    size_t leaves = 0;
};
// The hit to report when several intervals contain an offset: the lowest `rank(id)` (e.g. LSP
// severity, error 1 over warning 2), ties to the lowest id. `ids` must be non-empty.
template <class Rank> size_t lowest_rank(const std::vector<size_t>& ids, Rank rank) {
    size_t best = ids.front();
    for (const size_t id : ids) {
        const auto value = rank(id), best_value = rank(best);
        if (value < best_value || (value == best_value && id < best)) {
            best = id;
        }
    }
    return best;
}
} // namespace crux::lsp
