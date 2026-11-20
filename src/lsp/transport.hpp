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
    // Moves every queued frame into `out`; with `wait`, blocks until at least one is queued.
    void take(std::deque<Frame>& out, bool wait) {
        std::unique_lock lock(mutex);
        if (wait) {
            ready.wait(lock, [&] { return !frames.empty(); });
        }
        while (!frames.empty()) {
            out.push_back(std::move(frames.front()));
            frames.pop_front();
        }
    }
    // Returns the charge of frames the server has finished with.
    void release(size_t cost) {
        std::lock_guard lock(mutex);
        bytes -= cost;
        room.notify_all();
    }
};
void read_messages(Inbox& inbox);
void send(const Json& message);
void log(const std::string& message);
} // namespace crux::lsp
