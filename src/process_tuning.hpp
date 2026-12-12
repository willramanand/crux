#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux {

enum class ProcessPriority { BelowNormal, Normal, High };

bool valid_process_priority(std::string_view value);
std::optional<ProcessPriority> parse_process_priority(std::string_view value);
std::string_view process_priority_name(ProcessPriority priority);

// Resolves priority from an explicit CLI value, else CLYNX_PRIORITY / CRUX_PRIORITY, else
// BelowNormal when hardware concurrency > 2 (so builds yield immediately to interactive foreground
// apps while saturating idle CPUs), else Normal.
ProcessPriority resolve_process_priority(std::string_view flag_value);

// Process-wide runtime settings for the compiler binaries (crux, cruxc), called first in main
// (P2 a5, fast-builds-p2.md Notes `### a5`). glibc: a 64 MiB malloc top pad (D-P2.33).
void tune_process();

// Applies the resolved OS priority / EcoQoS policy to this process. Called after CLI options are
// parsed so --priority=normal|high is never preempted by an irreversible nice() raise on Linux.
void set_process_priority(ProcessPriority priority);
ProcessPriority current_process_priority();

// Applies the active priority policy to the calling worker thread (called by persistent pool
// workers whenever process_priority_generation() advances).
void tune_worker_thread();
uint64_t process_priority_generation();

// Applies the active priority / EcoQoS policy to a child tool this process waits on (lld).
// On Windows `process` is the child's process HANDLE; on POSIX called in the forked child before
// execv (with `process == nullptr`). Best effort.
void tune_child(void* process);

// Capture a priority-tuned linker. A nonzero Windows CPU budget limits only the suspended
// child before it starts, keeping worker counts out of recorded PDB command lines.
struct ProcessOutput;
ProcessOutput capture_linker(const std::vector<std::string>& arguments, std::size_t cpu_budget);

// Runs `spawn` (a fork + exec) so the child keeps this process's own priority. Linux nice is per
// thread and a forked child inherits the forking thread's, so on a pool worker lowered by
// tune_worker_thread the fork runs on a helper thread started at set_process_priority (at the
// process's priority) instead; elsewhere `spawn` runs on the calling thread. Only for the user's
// programs (capture_process `user_program`: `crux run` / `test` / `bench` / `fuzz`), never for
// toolchain children, which keep the lowered nice.
void run_at_process_priority(const std::function<void()>& spawn);

} // namespace crux
