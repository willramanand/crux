// Nested stage timers for --timings (fast-builds-p2.md a0): the frontend (loader, checker phases)
// adds to the stage map of the build that set `active_stages`; header-only, so the frontend
// library stays free of the noop / driver code. No active map (LSP, tests) = no clock read.
#pragma once

#include <chrono>
#include <map>
#include <string>
#include <utility>

namespace crux {
using StageMap = std::map<std::string, double>;
// The stage map of the build running on this thread; set by cruxc for the frontend only (the
// codegen pool reports through its own outcome fields).
inline thread_local StageMap* active_stages = nullptr;
// Adds the time from construction to stop() (or destruction) to `name` in the active map.
// Repeated scopes of one name sum (one per loaded module, say).
class StageScope {
  public:
    explicit StageScope(std::string name) : stages_(active_stages), name_(std::move(name)) {
        if (stages_) {
            start_ = std::chrono::steady_clock::now();
        }
    }
    StageScope(const StageScope&) = delete;
    StageScope& operator=(const StageScope&) = delete;
    ~StageScope() {
        try {
            stop();
        } catch (...) {
            stages_ = nullptr; // out of memory while timing: drop this sample, never throw here
        }
    }
    void stop() {
        if (stages_) {
            (*stages_)[name_] +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_)
                    .count();
            stages_ = nullptr;
        }
    }

  private:
    StageMap* stages_;
    std::string name_;
    std::chrono::steady_clock::time_point start_;
};
} // namespace crux
