// R6a-5 panic reachability gate (`--deny-panic-from`, docs/architecture/r6a-os-interop.md
// "R6a-5 panic gate"): proves the named `export C fn`s reach no panic, so a C host calling a
// Crux library never sees the process end. Runs only when the flag is given (no cost otherwise).
#pragma once

#include <string>
#include <vector>

namespace crux {
struct Program;
struct Source;

struct PanicGateOptions {
    // The `export C fn` symbols to prove panic-free (in command-line order, no duplicates).
    std::vector<std::string> entries;
    // `--panic-allowlist=FILE`: `name: reason` lines; empty = none.
    std::string allowlist_path;
    // The build's settings that change which checks lowering emits.
    bool release = false;
    bool unsafe_checks = false;
};

// Lowers the program to text IR (the build's own partition and checks), builds the call graph
// of every CGU and walks it from each entry. A reachable `crux_panic` (checked-op trap,
// bounds / unwrap failure, `panic`), `crux_allocate` (allocation failure, P0005) or call
// through a function pointer (assumed to panic) is an E0613 on the entry naming the shortest
// call chain; all entries are reported, then Stop. Allowlisted functions are not entered.
// A bad entry or allowlist is E0005.
void check_panic_reachability(const Program& program, Source& report,
                              const PanicGateOptions& options);
} // namespace crux
