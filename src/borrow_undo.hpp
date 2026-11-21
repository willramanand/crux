#pragma once

// Memo undo journal (sp6h, sp6g3b review): work done off the meter (CROSSCHECK reruns, the dense
// oracle pass) must not leave memo / index fills behind, or the metered pass that follows gets
// them for free and its units, E0002 budget point and dovetail pick depend on a test hook.
// While a journal is open (`MemoUndoScope`), every memo / index writer records how to take its
// write back; the outermost scope's end replays the records newest first. No open scope -> one
// counter test per write.

#include <cstddef>
#include <functional>
#include <type_traits>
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

// Lifetime: a record holds a reference to the map / value it restores, so every noted object must
// outlive the outermost open scope. All callers note members of the body's checker (or of its
// pools / region table), and every scope is opened inside a checker method (`MeterPause`, the
// oracle pass), so the objects live at least until the scope ends.
//
// Replay runs in a destructor (noexcept): it must not allocate. Every record captures what it
// restores at note time (allocations happen there) and replays with erase / truncate / move
// assignment only. The one fallback that can allocate, re-inserting a key a non-journaled write
// erased in between, does not happen today (memos and indexes are only filled while a scope is
// open); a bad_alloc there terminates, as for any exhausted checker.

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
        static_assert(std::is_nothrow_move_assignable_v<typename Map::mapped_type>);
        undo.records.push_back([&map, key, old = found->second]() mutable {
            if (auto at = map.find(key); at != map.end()) {
                at->second = std::move(old);
            } else {
                map.insert_or_assign(key, std::move(old));
            }
        });
    }
}

// Records how to undo appends to the vector `map[key]`: erase a new key, else truncate back to
// today's length. O(1) per note (no copy of the vector), so a loop that appends to one key many
// times under a scope stays linear. Unlike note_fill, a key erased before the replay stays erased
// (the old prefix was not copied, so it cannot be put back): same precondition as above, no
// erase of a noted key while a scope is open.
template <class Map, class Key> void note_append(Map& map, const Key& key) {
    State& undo = state();
    if (undo.depth == 0) {
        return;
    }
    auto found = map.find(key);
    if (found == map.end()) {
        undo.records.push_back([&map, key] { map.erase(key); });
    } else {
        undo.records.push_back([&map, key, size = found->second.size()] {
            if (auto at = map.find(key); at != map.end() && at->second.size() > size) {
                at->second.erase(at->second.begin() + static_cast<std::ptrdiff_t>(size),
                                 at->second.end());
            }
        });
    }
}

// Records the current value of `value` to put back.
template <class T> void note_value(T& value) {
    static_assert(std::is_nothrow_move_assignable_v<T>);
    State& undo = state();
    if (undo.depth != 0) {
        undo.records.push_back([&value, old = value]() mutable { value = std::move(old); });
    }
}

// Opens the journal for its lifetime (nested scopes share it) and undoes every recorded write at
// the end of the outermost (non-allocating replay, see above).
class MemoUndoScope {
  public:
    MemoUndoScope() {
        ++state().depth;
    }
    MemoUndoScope(const MemoUndoScope&) = delete;
    MemoUndoScope& operator=(const MemoUndoScope&) = delete;
    ~MemoUndoScope() noexcept {
        State& undo = state();
        if (--undo.depth != 0) {
            return;
        }
        Journal records = std::move(undo.records); // a move: no allocation
        undo.records.clear();
        for (auto record = records.rbegin(); record != records.rend(); ++record) {
            (*record)();
        }
    }
};

} // namespace crux::borrow_undo
