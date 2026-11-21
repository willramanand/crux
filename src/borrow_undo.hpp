#pragma once

// Memo undo journal (sp6h, sp6g3b review): work done off the meter (CROSSCHECK reruns, the dense
// oracle pass) must not leave memo / index fills behind, or the metered pass that follows gets
// them for free and its units, E0002 budget point and dovetail pick depend on a test hook.
// While a journal is open (`MemoUndoScope`), every memo / index writer records how to take its
// write back; the outermost scope's end replays the records newest first. No open scope -> one
// counter test per write.

#include <cstddef>
#include <functional>
#include <utility>
#include <vector>

namespace crux::borrow_undo {

using Journal = std::vector<std::function<void()>>;

// One journal per thread; `depth` counts the open scopes (records are kept only while > 0). The
// records live in the thread-local, never on a scope's stack, so no global points at a frame.
struct State {
    std::size_t depth = 0;
    Journal records;
};

inline State& state() {
    thread_local State active;
    return active;
}

// Records how to undo the next write of `map[key]` (map or set): erase a new key, put an old
// value back.
template <class Map, class Key> void note_fill(Map& map, const Key& key) {
    State& undo = state();
    if (undo.depth == 0) {
        return;
    }
    auto found = map.find(key);
    if (found == map.end()) {
        undo.records.push_back([&map, key] { map.erase(key); });
    } else if constexpr (requires { found->second; }) {
        undo.records.push_back(
            [&map, key, old = found->second] { map.insert_or_assign(key, old); });
    }
}

// Records the current value of `value` to put back.
template <class T> void note_value(T& value) {
    State& undo = state();
    if (undo.depth != 0) {
        undo.records.push_back([&value, old = value] { value = old; });
    }
}

// Opens the journal for its lifetime (nested scopes share it) and undoes every recorded write at
// the end of the outermost.
class MemoUndoScope {
  public:
    MemoUndoScope() {
        ++state().depth;
    }
    MemoUndoScope(const MemoUndoScope&) = delete;
    MemoUndoScope& operator=(const MemoUndoScope&) = delete;
    ~MemoUndoScope() {
        State& undo = state();
        if (--undo.depth != 0) {
            return;
        }
        Journal records = std::move(undo.records);
        undo.records.clear();
        for (auto record = records.rbegin(); record != records.rend(); ++record) {
            (*record)();
        }
    }
};

} // namespace crux::borrow_undo
