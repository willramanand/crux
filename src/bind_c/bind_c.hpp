// `crux bind-c` (R6a.9, D984 / D985): C header -> Crux binding module through libclang.
#pragma once

namespace crux::bind_c {
// argv[0] is "bind-c". Returns the process exit code: 0 written, 1 refused / failed, 2 usage.
int run_bind_c(int argc, char** argv);
} // namespace crux::bind_c
