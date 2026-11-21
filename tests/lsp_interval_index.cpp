// IntervalIndex (src/lsp/interval_index.*) against a brute-force scan: random nested, overlapping,
// duplicate and empty intervals, every offset in range plus the edges.
#include "lsp/interval_index.hpp"

#include <cstdio>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
using crux::lsp::IntervalIndex;
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
std::vector<size_t> brute(const std::vector<IntervalIndex::Entry>& entries, size_t offset) {
    std::vector<size_t> out;
    for (const auto& entry : entries) {
        if (entry.start <= offset && offset <= entry.end) {
            out.push_back(entry.id);
        }
    }
    return out;
}
void run() {
    require(IntervalIndex().containing(0).empty(), "empty index finds nothing");
    require(IntervalIndex({{5, 5, 0}}).containing(5) == std::vector<size_t>{0}, "point interval");
    require(IntervalIndex({{5, 5, 0}}).containing(4).empty(), "before a point interval");
    require(IntervalIndex({{5, 5, 0}}).containing(6).empty(), "after a point interval");
    // A fixed seed on purpose: a failure must replay exactly.
    // NOLINTNEXTLINE(bugprone-random-generator-seed)
    std::mt19937_64 random(20261120);
    size_t checked = 0;
    for (int round = 0; round < 400; ++round) {
        const size_t text = 1 + random() % 300;
        const size_t count = random() % 200;
        std::vector<IntervalIndex::Entry> entries;
        for (size_t id = 0; id < count; ++id) {
            const size_t start = random() % text;
            const size_t length = random() % 4 == 0 ? random() % text : random() % 8;
            entries.push_back({start, start + length, id});
        }
        const IntervalIndex index(entries);
        require(index.size() == count, "size");
        for (size_t offset = 0; offset <= text + 10; ++offset) {
            require(index.containing(offset) == brute(entries, offset), "differs from brute force");
            ++checked;
        }
    }
    std::printf("interval index: %zu queries match brute force\n", checked);
    // D353: overlapping hits pick by rank, not id order: ids 0, 1, 2 all contain offset 5.
    // First: id 0 ranks 2 (warning), ids 1 / 2 rank 1 (errors) and tie, so the lower id 1
    // wins. Second: only id 2 ranks 1, so it beats the lower ids.
    const IntervalIndex overlap({{0, 10, 0}, {4, 6, 1}, {5, 5, 2}});
    const auto hits = overlap.containing(5);
    require(hits.size() == 3 && hits.front() == 0, "overlap hits");
    require(crux::lsp::lowest_rank(hits, [](size_t id) { return id == 0 ? 2 : 1; }) == 1,
            "error over warning");
    require(crux::lsp::lowest_rank(hits, [](size_t id) { return id == 2 ? 1 : 2; }) == 2,
            "rank beats id");
}
} // namespace

int main() {
    try {
        run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
    return 0;
}
