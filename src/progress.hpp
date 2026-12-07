// Live build / test progress (`--progress=auto|always|never`, CRUX_PROGRESS): one updating
// stderr line on a terminal (`[ 37/412] checking std.hash`), one plain line per finished stage
// otherwise (`progress: check 412/412 31 ms`). Off (the default off a terminal) = every hook is
// one relaxed atomic load; no thread, no clock, no output. Workers only bump atomics; one ticker
// thread renders at most 10 times a second. Off-terminal output stays byte-identical.
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace crux::progress {
enum class Stage : uint8_t { none, load, check, borrow, codegen, link, tests };
enum class Mode : uint8_t { off, tty, plain };

struct State {
    std::atomic<bool> on{false};
    std::atomic<uint8_t> stage{0};
    std::atomic<uint64_t> done{0}, total{0}, failed{0}, skipped{0}, cached{0};
    // What a worker is on now: a unit's module name or source path (shown as its file stem).
    // Points into a Program that outlives the stage; a Scope nulls it under the render lock.
    std::atomic<const std::string*> item{nullptr};
    std::atomic<const char*> phase{nullptr}; // a checker phase name (static text)
};
inline State state;

inline bool enabled() {
    return state.on.load(std::memory_order_relaxed);
}
// One unit of the current stage done (`item` = what it was, when known).
inline void advance(const std::string* item = nullptr) {
    if (!enabled()) {
        return;
    }
    if (item) {
        state.item.store(item, std::memory_order_relaxed);
    }
    state.done.fetch_add(1, std::memory_order_relaxed);
}
// The item a worker starts on (without counting it).
inline void working_on(const std::string* item) {
    if (enabled()) {
        state.item.store(item, std::memory_order_relaxed);
    }
}
// RAII: shows `item` now and counts it done when the scope ends (any exit).
class Step {
  public:
    explicit Step(const std::string* item) {
        working_on(item);
    }
    Step(const Step&) = delete;
    Step& operator=(const Step&) = delete;
    ~Step() {
        advance();
    }
};
inline void phase(const char* name) {
    if (enabled()) {
        state.phase.store(name, std::memory_order_relaxed);
    }
}
inline void add(std::atomic<uint64_t>& counter, uint64_t count = 1) {
    if (enabled()) {
        counter.fetch_add(count, std::memory_order_relaxed);
    }
}

// Starts `stage` (the previous one ends first: its plain line prints). `total` 0 = unknown.
void begin(Stage stage, uint64_t total);
// Ends `stage` when it is still the current one (plain mode prints its line); drops its item.
void end(Stage stage) noexcept;
// RAII stage: begin on construction, end on destruction (exceptions included), so no item
// pointer outlives the units it points into.
class Scope {
  public:
    Scope(Stage stage, uint64_t total)
        : stage_(stage), active_(enabled() && state.stage.load(std::memory_order_relaxed) !=
                                                  static_cast<uint8_t>(stage)) {
        if (active_) {
            begin(stage, total);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    ~Scope() {
        if (active_) {
            end(stage_);
        }
    }

  private:
    Stage stage_;
    bool active_;
};
// Re-sets the current stage's total and done count (a serial rerun after a parallel attempt).
void reset_counts(uint64_t total, uint64_t done = 0);

// `flag` (--progress=VALUE, empty = not given) else CRUX_PROGRESS else auto. auto = a terminal
// stderr, no CI, TERM not dumb, not JSON output. always = a terminal line on a terminal, plain
// lines elsewhere. nullopt = a value that is none of auto / always / never.
std::optional<Mode> resolve(std::string_view flag, bool json);
// Whether VALUE is a --progress / CRUX_PROGRESS spelling.
bool valid_value(std::string_view value);
// Whether this process's stderr is an interactive terminal (a Windows console, a POSIX tty).
bool stderr_terminal();
// Turns progress on. `console` (tty mode only): draw on the process's terminal device
// (CONOUT$ / /dev/tty) instead of stderr: cruxc under `crux`, whose stderr is captured. False
// when that device cannot be opened (progress stays off).
bool start(Mode mode, bool console = false);
// Clears the line, ends the stage, stops the ticker; progress is off afterwards. Idempotent.
void stop() noexcept;
Mode mode();
// Whether the terminal line is drawn on this process's stderr (children inherit it).
bool draws_on_stderr();
// RAII: clears the terminal line and holds the renderer while the caller prints to stdout /
// stderr (or another process owns the terminal); the line redraws after.
class Hold {
  public:
    Hold();
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    ~Hold();

  private:
    bool active_;
};
// Crash handlers (crash.cpp): blanks the terminal line before the report and stops every later
// draw. Async-signal safe: atomics and WriteFile / write only; no lock, no allocation.
void clear_after_fault() noexcept;
// Test-only (CRUX_INTERNAL_PROGRESS_CONSOLE=stderr): draws the line at every stage start too,
// not only on the ticker, so a short build shows it.
void draw_at_begin(bool on);
// Daemon mode: route plain progress output through `std::cerr` (for capture) and suppress tty
// ticker draws that would overwrite buffered output.
void set_capture_stderr(bool on);
// Prints one whole line to stderr (cleared terminal line first): a final summary.
void print_line(const std::string& line);
// RAII for a compiler run: stops progress on every exit path.
class Session {
  public:
    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() {
        stop();
    }
};
} // namespace crux::progress
