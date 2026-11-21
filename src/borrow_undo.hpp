#pragma once

// Memo undo journal (sp6h, sp6g3b review): work done off the meter (CROSSCHECK reruns, the dense
// oracle pass) must not leave memo / index fills behind, or the metered pass that follows gets
// them for free and its units, E0002 budget point and dovetail pick depend on a test hook.
// While a journal is installed (`MemoUndoScope`), every memo / index writer records how to take
// its write back; the scope's end replays the records newest first. No journal -> one pointer
// test per write.

#include <functional>
#include <utility>
#include <vector>

namespace crux::borrow_undo {

using Journal = std::vector<std::function<void()>>;

inline Journal*& journal() {
    thread_local Journal* active = nullptr;
    return active;
}

// Records how to undo the next write of `map[key]` (map or set): erase a new key, put an old
// value back.
template <class Map, class Key> void note_fill(Map& map, const Key& key) {
    Journal* undo = journal();
    if (!undo) {
        return;
    }
    auto found = map.find(key);
    if (found == map.end()) {
        undo->push_back([&map, key] { map.erase(key); });
    } else if constexpr (requires { found->second; }) {
        undo->push_back([&map, key, old = found->second] { map.insert_or_assign(key, old); });
    }
}

// Records the current value of `value` to put back.
template <class T> void note_value(T& value) {
    if (Journal* undo = journal()) {
        undo->push_back([&value, old = value] { value = old; });
    }
}

// Installs a journal for its lifetime (nested scopes share the outermost one) and undoes every
// recorded write at the end of the outermost.
class MemoUndoScope {
  public:
    MemoUndoScope() : outer_(journal() != nullptr) {
        if (!outer_) {
            journal() = &records_;
        }
    }
    MemoUndoScope(const MemoUndoScope&) = delete;
    MemoUndoScope& operator=(const MemoUndoScope&) = delete;
    ~MemoUndoScope() {
        if (outer_) {
            return;
        }
        journal() = nullptr;
        for (auto record = records_.rbegin(); record != records_.rend(); ++record) {
            (*record)();
        }
    }

  private:
    bool outer_;
    Journal records_;
};

} // namespace crux::borrow_undo
