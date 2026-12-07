// The C++ side of the Crux frontend seam (P3, docs/architecture/frontend-crux.md "C ABI seam").
// cruxc links host.cpp + the cxfront library (compiler/, built by cruxc0); cruxc0 and a
// CRUX_FRONTEND_CX=OFF cruxc link absent.cpp instead, so the driver code is the same objects in
// both executables.
#pragma once

#include <string>

namespace crux {
struct Program;
struct Source;
namespace frontend_cx {
// False in cruxc0 and in a CRUX_FRONTEND_CX=OFF build: `--frontend=crux` is then E0005.
bool linked();
// The ABI handshake at the start of a --frontend=crux run: opens a session (CxfAbiVersion and
// CxfHost size must match), runs the selftest once and closes it. A refused handshake or a wrong
// selftest value is E9000 on `source`. `crash_report` is the preformatted report a Crux panic
// writes (D-P3.18; under a CrashGuard for the call), to stdout when `json`, else stderr. Test-only
// modes from CRUX_INTERNAL_FRONTEND_SELFTEST (tests/test_frontend_cx.py): `threads` (8 pool
// threads, one session each), `panic`, `abi-mismatch`, `forged-handle`, `lex` (cxf_lex ids,
// bounds and refusals), `lex-bench` (C++ vs Crux lexer over the files CRUX_INTERNAL_LEX_BENCH
// lists: token parity + MB/s); each prints `cxfront selftest <mode>: ok` on stderr when it
// passes. Runs before install_lexer, so `lex` is still the C++ lexer here.
void start(Source& source, const std::string& crash_report, bool json);
// P3.1: routes the file lexes (crux.hpp set_lex_hook) through the Crux lexer, one session per
// thread. No-op without the library.
void install_lexer();
// P3.2: routes parse() / parse_lazy_body (crux.hpp set_parse_hook) through the Crux parser;
// `unsupported` falls back to the C++ parser. No-op without the library.
void install_parser();
// P3.3: the resolve dump (crux.hpp set_resolve_hook) comes from the Crux resolver over the loaded
// program's facts (shadow mode, D-P3.32). No-op without the library.
void install_resolver();
// P3.4a: the types dump (crux.hpp set_check_hook) comes from the Crux checker over the
// program's exported arenas (shadow mode, D-P3.33). No-op without the library.
void install_checker();
// P3.5 B0: the borrow dump (crux.hpp set_borrow_hook) comes from the Crux borrow checker over
// the fns the C++ borrow pass checked (shadow mode). No-op without the library.
void install_borrow_checker();
// P3.7 (D-P3.14): registers the Crux incremental recheck hook (crux.hpp set_recheck_hook) for
// LSP root rechecks when CRUX_FRONTEND != "cxx". Inlined via install_checker() so absent.cpp stays
// untouched for cruxc0 and CRUX_FRONTEND_CX=OFF builds.
inline void install_recheck() {
    install_checker();
}
// Fast structural pre-check before invoking cxf_check_tables / cx.import: returns false whenever
// the already-loaded AST modules contain constructs that can_rehydrate_standalone() is guaranteed
// to reject (interfaces, conformances, type aliases, associated definitions, try/await, etc.).
bool can_potentially_rehydrate_standalone(const Program& program);
// Phase 4A: registers the `ast::Arena` serialize/deserialize codec for the daemon's in-memory
// parsed-module AST cache (no-op in cruxc0 / CRUX_FRONTEND_CX=OFF builds).
void install_ast_cache_codec();
} // namespace frontend_cx
} // namespace crux
