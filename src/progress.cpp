#include "progress.hpp"

#include "crux.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace crux::progress {
namespace {
using Clock = std::chrono::steady_clock;
// The terminal line is redrawn at most this often (and only when its text changed).
constexpr auto tick = std::chrono::milliseconds(100);

struct Renderer {
    std::mutex mutex;
    std::condition_variable wake;
    std::thread ticker;
    bool stopping = false;
    Mode mode = Mode::off;
    int holds = 0;
    size_t drawn = 0;  // width of the text on the terminal line now (0 = clear)
    std::string shown; // that text (an unchanged line is not rewritten)
    Clock::time_point stage_start;
#ifdef _WIN32
    HANDLE console = INVALID_HANDLE_VALUE; // CONOUT$ when drawing on the process's console
#else
    int console = -1; // /dev/tty
#endif
};
// Mirrors for clear_after_fault, which runs in a crash handler (no lock, no allocation): the
// width on the terminal line now, and where the line is drawn (null / -1 = stderr). `faulted`
// stops every later draw once the crash report owns the terminal.
std::atomic<size_t> fault_width{0};
std::atomic<bool> faulted{false};
std::atomic<bool> eager_draw{false};
std::atomic<bool> capture_stderr_mode{false};
#ifdef _WIN32
std::atomic<HANDLE> fault_console{nullptr};
#else
std::atomic<int> fault_console{-1};
#endif

Renderer& renderer() {
    static Renderer instance;
    return instance;
}

const char* verb(Stage stage) {
    switch (stage) {
    case Stage::load:
        return "loading";
    case Stage::check:
        return "checking";
    case Stage::borrow:
        return "borrow-checking";
    case Stage::codegen:
        return "codegen";
    case Stage::link:
        return "linking";
    case Stage::tests:
        return "testing";
    case Stage::none:
        break;
    }
    return "";
}
const char* key(Stage stage) {
    switch (stage) {
    case Stage::load:
        return "load";
    case Stage::check:
        return "check";
    case Stage::borrow:
        return "borrow";
    case Stage::codegen:
        return "codegen";
    case Stage::link:
        return "link";
    case Stage::tests:
        return "tests";
    case Stage::none:
        break;
    }
    return "";
}
// A source path shows as its file stem; a module name as itself.
std::string display_item(const std::string& item) {
    const auto slash = item.find_last_of("/\\");
    if (slash == std::string::npos) {
        return item;
    }
    auto name = item.substr(slash + 1);
    if (name.ends_with(".cx")) {
        name.resize(name.size() - 3);
    }
    return name;
}
std::string seconds_text(Clock::duration spent) {
    const auto tenths = std::chrono::duration_cast<std::chrono::milliseconds>(spent).count() / 100;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + "s";
}
std::string extras(Stage stage) {
    std::string text;
    const auto cached = state.cached.load(std::memory_order_relaxed);
    const auto failed = state.failed.load(std::memory_order_relaxed);
    const auto skipped = state.skipped.load(std::memory_order_relaxed);
    if (stage == Stage::codegen && cached) {
        text += " (" + std::to_string(cached) + " cached)";
    }
    if (failed) {
        text += "  " + std::to_string(failed) + " failed";
    }
    if (skipped) {
        text += "  " + std::to_string(skipped) + " skipped";
    }
    return text;
}
// The terminal line for the current stage (empty = nothing to show). Render lock held.
std::string line_locked(const Renderer& r) {
    const auto stage = static_cast<Stage>(state.stage.load(std::memory_order_relaxed));
    if (stage == Stage::none) {
        return {};
    }
    const auto total = state.total.load(std::memory_order_relaxed);
    auto done = state.done.load(std::memory_order_relaxed);
    std::string counter;
    if (total) {
        done = std::min(done, total);
        const auto width = std::to_string(total).size();
        auto count = std::to_string(done);
        counter = "[" + std::string(width - std::min(width, count.size()), ' ') + count + "/" +
                  std::to_string(total) + "] ";
    } else {
        counter = "[" + std::to_string(done) + "] ";
    }
    std::string text = counter + verb(stage);
    if (const auto* item = state.item.load(std::memory_order_relaxed)) {
        text += " " + display_item(*item);
    } else if (const auto* name = state.phase.load(std::memory_order_relaxed)) {
        text += std::string(" (") + name + ")";
    }
    text += extras(stage);
    if (stage == Stage::tests) {
        text += "  " + seconds_text(Clock::now() - r.stage_start);
    }
    return text;
}
#ifdef _WIN32
HANDLE target_handle(const Renderer& r) {
    if (r.console != INVALID_HANDLE_VALUE) {
        return r.console;
    }
    return reinterpret_cast<HANDLE>(_get_osfhandle(2)); // NOLINT(performance-no-int-to-ptr)
}
#endif
size_t terminal_width(const Renderer& r) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (GetConsoleScreenBufferInfo(target_handle(r), &info)) {
        const int width = info.srWindow.Right - info.srWindow.Left + 1;
        if (width > 1) {
            return static_cast<size_t>(width);
        }
    }
#else
    winsize size{};
    if (ioctl(r.console >= 0 ? r.console : 2, TIOCGWINSZ, &size) == 0 && size.ws_col > 1) {
        return size.ws_col;
    }
#endif
    return 80;
}
void write_terminal(const Renderer& r, const std::string& text) {
#ifdef _WIN32
    if (r.console != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(r.console, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
        return;
    }
#else
    if (r.console >= 0) {
        for (size_t at = 0; at < text.size();) {
            const auto wrote = ::write(r.console, text.data() + at, text.size() - at);
            if (wrote <= 0) {
                return;
            }
            at += static_cast<size_t>(wrote);
        }
        return;
    }
#endif
    if (capture_stderr_mode.load(std::memory_order_acquire)) {
        std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
        std::cerr.flush();
        return;
    }
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}
// No escape sequences: `\r`, the text, blanks over what was longer. Works on any console.
void clear_locked(Renderer& r) {
    if (r.mode != Mode::tty || r.drawn == 0) {
        return;
    }
    write_terminal(r, "\r" + std::string(r.drawn, ' ') + "\r");
    r.drawn = 0;
    fault_width.store(0, std::memory_order_relaxed);
    r.shown.clear();
}
void draw_locked(Renderer& r) {
    if (r.mode != Mode::tty || r.holds || faulted.load(std::memory_order_relaxed)) {
        return;
    }
    auto text = line_locked(r);
    if (text.empty() || text == r.shown) {
        return;
    }
    // Never wrap: a wrapped line cannot be redrawn in place.
    const auto width = terminal_width(r) - 1;
    if (text.size() > width) {
        text.resize(width);
    }
    std::string out = "\r" + text;
    if (r.drawn > text.size()) {
        out += std::string(r.drawn - text.size(), ' ');
    }
    write_terminal(r, out);
    r.drawn = std::max(r.drawn, text.size());
    fault_width.store(r.drawn, std::memory_order_relaxed);
    r.shown = std::move(text);
}
// The plain line for the stage that just ended. Render lock held.
void finish_locked(Renderer& r) {
    const auto stage = static_cast<Stage>(state.stage.load(std::memory_order_relaxed));
    if (stage == Stage::none) {
        return;
    }
    if (r.mode == Mode::plain) {
        const auto done = state.done.load(std::memory_order_relaxed);
        auto total = state.total.load(std::memory_order_relaxed);
        total = total ? total : done;
        const auto spent =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - r.stage_start);
        const auto text = std::string("progress: ") + key(stage) + " " +
                          std::to_string(std::min(done, total)) + "/" + std::to_string(total) +
                          " " + std::to_string(spent.count()) + " ms" + extras(stage) + "\n";
        if (capture_stderr_mode.load(std::memory_order_acquire)) {
            std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
            std::cerr.flush();
        } else {
            std::fwrite(text.data(), 1, text.size(), stderr);
            std::fflush(stderr);
        }
    }
    state.stage.store(static_cast<uint8_t>(Stage::none), std::memory_order_relaxed);
    state.item.store(nullptr, std::memory_order_relaxed);
    state.phase.store(nullptr, std::memory_order_relaxed);
}
void run_ticker() {
    auto& r = renderer();
    std::unique_lock lock(r.mutex);
    while (!r.stopping) {
        r.wake.wait_for(lock, tick);
        if (!r.stopping) {
            draw_locked(r);
        }
    }
}
bool truthy_environment(const char* name) {
    const auto value = environment_value(name);
    return value && !value->empty() && *value != "0" && *value != "false";
}
void stop_progress();
} // namespace

bool valid_value(std::string_view value) {
    return value == "auto" || value == "always" || value == "never";
}
bool stderr_terminal() {
    return crux::stderr_is_terminal();
}
std::optional<Mode> resolve(std::string_view flag, bool json) {
    std::string value(flag);
    if (value.empty()) {
        value = clynx_env("PROGRESS").value_or("");
        if (!valid_value(value)) {
            value = "auto"; // a stray environment value never fails a build
        }
    }
    if (!valid_value(value)) {
        return std::nullopt;
    }
    if (value == "never") {
        return Mode::off;
    }
    const bool terminal = stderr_terminal();
    if (value == "always") {
        return terminal ? Mode::tty : Mode::plain;
    }
    const auto term = environment_value("TERM");
    const bool dumb = term && *term == "dumb";
    return terminal && !json && !dumb && !truthy_environment("CI") ? Mode::tty : Mode::off;
}
bool start(Mode mode, bool console) {
    stop();
    if (mode == Mode::off) {
        return true;
    }
    if (capture_stderr_mode.load(std::memory_order_acquire) && mode == Mode::tty) {
        return true;
    }
    auto& r = renderer();
    if (mode == Mode::tty && console) {
#ifdef _WIN32
        r.console =
            CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD console_mode = 0;
        if (r.console != INVALID_HANDLE_VALUE && !GetConsoleMode(r.console, &console_mode)) {
            CloseHandle(r.console);
            r.console = INVALID_HANDLE_VALUE;
        }
        if (r.console == INVALID_HANDLE_VALUE) {
            return false;
        }
#else
        r.console = ::open("/dev/tty", O_WRONLY | O_NOCTTY | O_CLOEXEC);
        if (r.console < 0) {
            return false;
        }
#endif
    }
    {
        const std::lock_guard lock(r.mutex);
        r.mode = mode;
        r.stopping = false;
        r.holds = 0;
        r.drawn = 0;
        r.shown.clear();
        fault_width.store(0, std::memory_order_relaxed);
#ifdef _WIN32
        fault_console.store(r.console == INVALID_HANDLE_VALUE ? nullptr : r.console);
#else
        fault_console.store(r.console);
#endif
        state.stage.store(static_cast<uint8_t>(Stage::none), std::memory_order_relaxed);
        state.on.store(true, std::memory_order_relaxed);
    }
    if (mode == Mode::tty) {
        r.ticker = std::thread(run_ticker);
    }
    return true;
}
// Destructors call stop() / end(): a lock or join failure there only loses the last redraw.
void stop() noexcept {
    try {
        stop_progress();
    } catch (...) {
        state.on.store(false, std::memory_order_relaxed);
    }
}
namespace {
void stop_progress() {
    if (!enabled()) {
        return;
    }
    auto& r = renderer();
    {
        const std::lock_guard lock(r.mutex);
        finish_locked(r);
        clear_locked(r);
        state.on.store(false, std::memory_order_relaxed);
        r.stopping = true;
    }
    r.wake.notify_all();
    if (r.ticker.joinable()) {
        r.ticker.join();
    }
    const std::lock_guard lock(r.mutex);
    r.mode = Mode::off;
    fault_width.store(0, std::memory_order_relaxed);
#ifdef _WIN32
    fault_console.store(nullptr);
#else
    fault_console.store(-1);
#endif
#ifdef _WIN32
    if (r.console != INVALID_HANDLE_VALUE) {
        CloseHandle(r.console);
        r.console = INVALID_HANDLE_VALUE;
    }
#else
    if (r.console >= 0) {
        ::close(r.console);
        r.console = -1;
    }
#endif
}
} // namespace
Mode mode() {
    auto& r = renderer();
    const std::lock_guard lock(r.mutex);
    return r.mode;
}
void begin(Stage stage, uint64_t total) {
    if (!enabled()) {
        return;
    }
    auto& r = renderer();
    const std::lock_guard lock(r.mutex);
    finish_locked(r);
    state.done.store(0, std::memory_order_relaxed);
    state.total.store(total, std::memory_order_relaxed);
    state.failed.store(0, std::memory_order_relaxed);
    state.skipped.store(0, std::memory_order_relaxed);
    state.cached.store(0, std::memory_order_relaxed);
    r.stage_start = Clock::now();
    state.stage.store(static_cast<uint8_t>(stage), std::memory_order_relaxed);
    if (eager_draw.load(std::memory_order_relaxed)) {
        draw_locked(r);
    }
}
void draw_at_begin(bool on) {
    eager_draw.store(on, std::memory_order_relaxed);
}
void set_capture_stderr(bool on) {
    capture_stderr_mode.store(on, std::memory_order_release);
}
void clear_after_fault() noexcept {
    faulted.store(true);
    auto width = fault_width.exchange(0);
    if (width == 0) {
        return;
    }
    static constexpr char blanks[] =
        "\r                                                               ";
    static constexpr size_t chunk = sizeof blanks - 2; // the blanks after the leading `\r`
#ifdef _WIN32
    auto* target = fault_console.load();
    if (target == nullptr) {
        target = GetStdHandle(STD_ERROR_HANDLE);
    }
    const auto put = [target](const char* data, size_t size) {
        DWORD written = 0;
        if (target != nullptr && target != INVALID_HANDLE_VALUE) {
            WriteFile(target, data, static_cast<DWORD>(size), &written, nullptr);
        }
    };
#else
    auto target = fault_console.load();
    if (target < 0) {
        target = 2;
    }
    const auto put = [target](const char* data, size_t size) {
        while (size > 0) {
            const auto wrote = ::write(target, data, size);
            if (wrote <= 0) {
                return;
            }
            data += wrote;
            size -= static_cast<size_t>(wrote);
        }
    };
#endif
    put(blanks, 1);
    while (width > 0) {
        const auto count = width < chunk ? width : chunk;
        put(blanks + 1, count);
        width -= count;
    }
    put(blanks, 1);
}
void end(Stage stage) noexcept {
    if (!enabled()) {
        return;
    }
    try {
        auto& r = renderer();
        const std::lock_guard lock(r.mutex);
        if (state.stage.load(std::memory_order_relaxed) == static_cast<uint8_t>(stage)) {
            finish_locked(r);
        }
    } catch (...) {
        state.stage.store(static_cast<uint8_t>(Stage::none), std::memory_order_relaxed);
        state.item.store(nullptr, std::memory_order_relaxed);
    }
}
bool draws_on_stderr() {
    if (!enabled()) {
        return false;
    }
    auto& r = renderer();
    const std::lock_guard lock(r.mutex);
#ifdef _WIN32
    return r.mode == Mode::tty && r.console == INVALID_HANDLE_VALUE;
#else
    return r.mode == Mode::tty && r.console < 0;
#endif
}
void reset_counts(uint64_t total, uint64_t done) {
    if (!enabled()) {
        return;
    }
    state.total.store(total, std::memory_order_relaxed);
    state.done.store(done, std::memory_order_relaxed);
}
Hold::Hold() : active_(enabled()) {
    if (!active_) {
        return;
    }
    auto& r = renderer();
    const std::lock_guard lock(r.mutex);
    clear_locked(r);
    ++r.holds;
}
Hold::~Hold() {
    if (!active_) {
        return;
    }
    try {
        auto& r = renderer();
        const std::lock_guard lock(r.mutex);
        r.holds = std::max(0, r.holds - 1);
    } catch (...) { // NOLINT(bugprone-empty-catch): a failed unlock only stops redraws
    }
}
void print_line(const std::string& line) {
    auto& r = renderer();
    const std::lock_guard lock(r.mutex);
    clear_locked(r);
    const auto text = line + "\n";
    if (capture_stderr_mode.load(std::memory_order_acquire)) {
        std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
        std::cerr.flush();
        return;
    }
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
}
} // namespace crux::progress
