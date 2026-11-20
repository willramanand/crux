// Static stabbing index: intervals sorted by start plus a max-end segment tree. A query takes
// the prefix whose start <= offset and descends only into ranges whose largest end reaches it.
#include "interval_index.hpp"

#include <algorithm>

namespace crux::lsp {
IntervalIndex::IntervalIndex(std::vector<Entry> entries) : sorted(std::move(entries)) {
    std::sort(sorted.begin(), sorted.end(), [](const Entry& a, const Entry& b) {
        return a.start != b.start ? a.start < b.start : a.id < b.id;
    });
    leaves = 1;
    while (leaves < sorted.size()) {
        leaves *= 2;
    }
    max_end.assign(2 * leaves, 0);
    for (size_t i = 0; i < sorted.size(); ++i) {
        max_end[leaves + i] = sorted[i].end;
    }
    for (size_t node = leaves - 1; node >= 1; --node) {
        max_end[node] = std::max(max_end[2 * node], max_end[2 * node + 1]);
    }
}
void IntervalIndex::collect(size_t node, size_t low, size_t high, size_t limit, size_t offset,
                            std::vector<size_t>& out) const {
    // Node covers sorted[low, high); only [0, limit) can start at or before the offset.
    if (low >= limit || max_end[node] < offset) {
        return;
    }
    if (high - low == 1) {
        out.push_back(sorted[low].id);
        return;
    }
    const size_t middle = low + (high - low) / 2;
    collect(2 * node, low, middle, limit, offset, out);
    collect(2 * node + 1, middle, high, limit, offset, out);
}
std::vector<size_t> IntervalIndex::containing(size_t offset) const {
    std::vector<size_t> out;
    if (sorted.empty()) {
        return out;
    }
    const auto limit = static_cast<size_t>(
        std::upper_bound(sorted.begin(), sorted.end(), offset,
                         [](size_t value, const Entry& entry) { return value < entry.start; }) -
        sorted.begin());
    collect(1, 0, leaves, limit, offset, out);
    std::sort(out.begin(), out.end());
    return out;
}
} // namespace crux::lsp
