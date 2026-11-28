#pragma once

namespace crux {

// Process-wide runtime settings for the compiler binaries (crux, cruxc), called first in main
// (P2 a5, fast-builds-p2.md Notes `### a5`). glibc: a 64 MiB malloc top pad (D-P2.33);
// Windows: EcoQoS opted out = high QoS (D-P2.34).
void tune_process();

} // namespace crux
