// The C++ side of the Crux frontend seam (P3, docs/architecture/frontend-crux.md "C ABI seam").
// cruxc links host.cpp + the cxfront library (compiler/, built by cruxc0); cruxc0 and a
// CRUX_FRONTEND_CX=OFF cruxc link absent.cpp instead, so the driver code is the same objects in
// both executables.
#pragma once

#include <string>

namespace crux {
struct Source;
namespace frontend_cx {
// False in cruxc0 and in a CRUX_FRONTEND_CX=OFF build: `--frontend=crux` is then E0005.
bool linked();
// The ABI handshake at the start of a --frontend=crux run: opens a session (CxfAbiVersion and
// CxfHost size must match), runs the selftest once and closes it. A refused handshake or a wrong
// selftest value is E9000 on `source`. `crash_report` is the preformatted report a Crux panic
// writes (D-P3.18; under a CrashGuard for the call), to stdout when `json`, else stderr. Test-only
// modes from CRUX_INTERNAL_FRONTEND_SELFTEST (tests/test_frontend_cx.py): `threads` (8 pool
// threads, one session each), `panic`, `abi-mismatch`, `forged-handle`; each prints `cxfront
// selftest <mode>: ok` on stderr when it passes.
void start(Source& source, const std::string& crash_report, bool json);
} // namespace frontend_cx
} // namespace crux
