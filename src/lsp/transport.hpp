#pragma once
// Transport: a reader thread frames stdin messages; the main thread owns all output.
#include "bounds.hpp"

namespace crux::lsp {
struct Frame {
    std::string body;
    bool eof = false;
    std::string fatal;
};
// What a frame counts against max_queued_bytes: its body plus a fixed per-message share, so a
// flood of empty frames is bounded too.
size_t frame_cost(const Frame& frame);
// Frames stay charged from arrival until the server has dispatched them (release), not merely
// taken them: the server's own pending queue counts against the same bound, so the reader stops
// reading stdin while dispatch lags behind.
class Inbox {
    std::mutex mutex;
    std::condition_variable ready, room;
    std::deque<Frame> frames;
    size_t bytes = 0;
    bool woken = false; // wake() since the last take

  public:
    void push(std::vector<Frame> batch) {
        std::unique_lock lock(mutex);
        room.wait(lock, [&] { return bytes < max_queued_bytes; });
        for (auto& frame : batch) {
            bytes += frame_cost(frame);
            frames.push_back(std::move(frame));
        }
        ready.notify_all();
    }
    // Moves every queued frame into `out`; with `wait`, first blocks until a frame is queued,
    // wake() was called or `deadline` (when set) passed.
    void take(std::deque<Frame>& out, bool wait,
              std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) {
        std::unique_lock lock(mutex);
        const auto arrived = [&] { return !frames.empty() || woken; };
        if (wait) {
            if (deadline) {
                ready.wait_until(lock, *deadline, arrived);
            } else {
                ready.wait(lock, arrived);
            }
            woken = false; // only a waiting take consumes it: a wake is never lost before a wait
        }
        while (!frames.empty()) {
            out.push_back(std::move(frames.front()));
            frames.pop_front();
        }
    }
    // Ends a waiting take without a frame (the analysis worker finished a job).
    void wake() {
        std::lock_guard lock(mutex);
        woken = true;
        ready.notify_all();
    }
    // Returns the charge of frames the server has finished with.
    void release(size_t cost) {
        std::lock_guard lock(mutex);
        bytes -= cost;
        room.notify_all();
    }
};
// Moves every complete frame at the front of `buffer` into `batch`; returns the protocol error
// that ends the stream (empty: need more bytes).
std::string take_frames(std::string& buffer, std::vector<Frame>& batch);
void read_messages(Inbox& inbox);
// Test seam (tests/fuzz/fuzz_lsp.cpp): when set, outgoing message bodies, log lines and the
// exceptions the dispatch loop turns into internal-error responses go here instead of stdout /
// stderr. The language server itself never sets them.
struct TransportHooks {
    void (*output)(const std::string& body) = nullptr;
    void (*log)(const std::string& line) = nullptr;
    void (*internal_error)(const std::string& what) = nullptr;
};
extern TransportHooks transport_hooks;
void send(const Json& message);
void log(const std::string& message);
} // namespace crux::lsp
