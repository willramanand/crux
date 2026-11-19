# Crux roadmap

Dependency order, not a promise of simultaneous work. Authority: `docs/Crux_Language_Spec_v0.md` + addenda +
`docs/design_extensions_manifest.json`. Status detail: `docs/IMPLEMENTATION.md`. Current step: `STATE.md`.
Checkbox = verified (build + tests + rejection tests; user-visible = live run). Sign-off lists name manual parts.
North star: simplicity of C + features/safety of Rust, balanced. Targets: libraries, games, graphics, native apps.
Every feature: does it keep the language small and readable? Does it build fast?
Manual rule (from M step 1): every user-visible language / tool feature updates its `docs/manual/` chapter; examples
are doc-tested (compile + run + expected output), so the manual cannot rot.
Std quality bar (every std module): `docs/architecture/std-standards.md` - RFC/standard compliance with
conformance vectors, safe API (untrusted input -> errors, bounded), fuzzing, perf parity vs best C/Rust, gated.

## R0 Baseline (done before 2026-11-16)

- [x] Frontend, modules/imports/`pub`, structs, owners, loans, returned borrows (`from`), cleanup/defer, enums,
      optionals, results/`try` (subset; see IMPLEMENTATION.md "Not implemented")
- [x] `crux` project CLI (local packages, locks), `crux fmt`, `@target` selection, compiler UTF-8 codec (0.3.7)

## R1 Fixed arrays + borrowed slices (compiler) — design: `docs/architecture/arrays-slices.md`

- [x] `T[N]` types, `[a, b, c]` literals with expected type, bounds-checked `a[i]` read/write, `.len()`
- [x] `Slice<T>` shared view (internal `&T[]`): from `&array` at expected `Slice<T>`, index, `.len()`, loans
- [x] Rejections: OOB constant index, count mismatch, slice escape of local, mutation during live slice
- [x] Windows + Linux, O0 + O2 execution; formatter + grammars accept syntax
- [x] Fix-up (audit #1, #14): bound `[N]` suffix depth (E0002), lazy type display names; doc wording

## R1b Aggregate values in memory (backend) — design: `docs/architecture/aggregate-memory.md`

- [x] Structs/enums/results/arrays live in stack memory: alloca + memcpy copies, pointer params, sret returns,
      instead of LLVM SSA aggregates (measured: 16 KiB copies 18 s, 64 KiB crashes clang) (0.3.8)
- [x] Lift R1's 4096-byte limit on array-bearing values; 64 KiB copy test passes O0 + O2 within compile budget
      (1 MiB cap; every shape < 0.5 s at 1 MiB, O0 + O2)
- [x] Typed IR-builder layer; IR rejected by clang = internal compiler error + IR dump (audit #6) (0.3.9,
      `docs/architecture/typed-ir-builder.md`)
- [x] Compile-time A/B vs baseline: conformance wall time + 9 compile shapes (Windows), shapes + frames (Linux);
      Windows runtime kernels inside the R1 band (`docs/PERFORMANCE.md` R1b)
- [ ] Open from the A/B: Linux runtime kernels not run; design target "-O2 frames <= baseline" not met (64 KiB:
      1-2x vs 0-1x; recorded, not tuned, see aggregate-memory.md deviations)
- [x] Milestone review: reviewer PASS 2026-11-17, findings fixed; verifier PASS, merged d742482 + 697bfb5

## Q Quality infrastructure — findings: `docs/audits/2026-11-16-project-audit.md` (before R1b A/B)

- [x] Read-only audit of all components (2026-11-16)
- [x] Fast suite: embedded compiler identity (no self-hash), shared runtime object cache, parallel tests (#5)
- [x] Linux ASan+UBSan config; libFuzzer harness lexer/parser/checker/borrow/formatter seeded from `examples/` (#5)
- [x] Fast ctest subset in `.githooks/pre-push` (#5)
- [x] Atomic + locked compiler cache (per-run temp dir, rename, key last, stream checks) (#2)
- [x] Bounded file reads (stat, read <= limit + 1, regular files only) (#8); fixed-width fingerprint (#15)

## R1c Array/view completion — spec: `docs/Crux_Arrays_Text_Amendment.md`

- [x] `[value; N]` repeat literal (copyable value, evaluated once)
- [x] Constant lengths: `const` names + `+ - * /` (compile-time overflow/div0 errors); `const fn` later
- [x] `SliceMut<T>` from `&mut` array place, coerce to `Slice<T>`; `x.slice(start, end)` on arrays + views (P0006)
- [x] Transparent `type Name = Type;` aliases (`pub`, imports, collisions, cycle error; non-generic)
- [x] Per-code panic messages, one global per category, module-relative paths (audit #9)
- [x] Spec clarifications: float casts truncate then check; `while (true)` w/o `break` diverges
- [x] Formatter accepts new syntax (grammars + LSP: R3, `r1c-array-view.md` R3 merge checklist)
- [x] Phase-end review (high: borrow/security) + merge (0.3.10): reviewer PASS, verifier PASS, merged 9efb6c0

## P1 Fast builds I (core project goal: edit-build far faster than C++/Rust) — design doc first

Baseline 2026-11-17 Win: `lowering_mix` (271 KB src) llvm_ir 441 ms, obj 565 ms O0 / 3.6 s O2; link ~70 ms
every build; frontend fast (52 ms). Data: `docs/PERFORMANCE.md`, `benchmarks/performance/2026-11-17/`.

Plan: `docs/architecture/fast-builds.md` (22 steps). Sub-phases (detail + checks in doc "Steps"):

- [x] P1a measure + cheap wins (0.3.11; phase end 2026-11-18: gates green Win + Linux, A/B + security review in
      `docs/PERFORMANCE.md` "P1a phase end", `docs/audits/2026-11-18-p1a-security.md`): generator + twins, `benchmark_builds.py`, counter gate in pre-push,
      `struct_step` sanity, direct lld + embedded runtime, O0 IR shape for FastISel (steps 1-6);
      1b remove program-size caps; 1c remaining language/tool caps + large-stack frontend thread (no arbitrary
      limits: list in doc "Step 1b" notes) + `crux fmt` project-scale input (no args = manifest sources, dir arg,
      `@file`; today files-only -> Windows command-line limit ~270 abs paths)
- [x] P1b in-process LLVM via C API (0.3.12; phase end 2026-11-18: gates green Win + Linux, A/B vs 0.3.11 O0
      0.69-0.80x, O2 0.89-0.94x, D23 met, in `docs/PERFORMANCE.md` "P1b phase end", audit
      `docs/audits/2026-11-18-p1b-security.md`): `llvm_ir` profile, LLVM supply, `TextSink` / `LlvmSink`, driver
      switch + ICE rework, security review (steps 7-11)
      - [x] 7 llvm_ir profile; [x] 8a vendor headers + manifest; [x] 8b loader; [x] 8d timings; [x] 8c emit/link;
        [x] 9a no text reads outside builder.cpp; [x] 9b structured inits; [x] 9c `Ref` + TextSink; [x] 10a-1 D26 flat Direct results; [x] 10a-2 LlvmSink; [x] 10b sink hook; [x] 11a switch; [x] 11b fatal + crash; [x] 11c audit (`docs/audits/2026-11-18-p1b-security.md`); [x] 11d phase end (`fast-builds-p1b-plan.md`)
- [ ] P1c parallel + incremental codegen (0.3.13): CGUs, parallel codegen, per-CGU cache (keyed BLAKE3, deep
      interface hash, security review), no-op manifest, differential fuzz (steps 12-16)
      - [x] 12a per-module CGUs + link response file; [x] 12b buckets (D36); [x] 13 parallel (D37, D38, D56; G9 -jN wall 976 ms <= 1000, margin 24 ms); [ ] 14a BLAKE3;
        [ ] 14b per-CGU cache; [ ] 14c security review; [ ] 15 no-op manifest; [ ] 16 phase end
- [ ] Stopgap (after P1c, user 2026-11-18): bounded borrow-check work per body -> clear error, no hang on the
      pathological cases below (real fix = R4 CFG worklist)
- [ ] Sign-off: user edits a 100k-line generated project; one-body edit rebuild codegen + link part <= 150 ms
      (frontend time reported, its target moves to P2)
- Moved out (user 2026-11-18 reorder): old P1d borrow-checker scaling -> R4 CFG worklist; old P1d frontend
  throughput + parallel frontend and P1e O2 / link -> P2 (after generics, real workloads). fast-builds.md steps
  17-22 keep their text; P2 picks them up.
- [ ] Hardening debt (P1a phase end, `docs/audits/2026-11-18-p1a-security.md` #6, #9, #10): `--timings` / `-o`
      may overwrite an unloaded `.cx` (protection covers loaded units only, `src/main.cpp` `protects_input`);
      Windows case variant of an absent legacy manifest name created -> PKG0003 later (`same_path` fallback,
      `src/source.cpp`); WSL 1M `benchmark_builds.py` row still deferred (P1a end ran 10k / 100k only); #6 link
      argv: paths with spaces tested (output: `test_cache_invalidation`; cache root + objects:
      `test_embedded_runtime`), output / cache paths
      with a leading `-` / `@` still untested -> add; rlimit subtest (`sh -c 'ulimit -s'`) not yet run under
      `build-linux.sh --sanitize`; P1b audit #8: Windows stack overflow inside the `CrashGuard` untested
      (SEH filter on the overflowed thread, no `SetThreadStackGuarantee`) -> add a fault + test; P1b D31
      Windows `abort()` / OOM inside `LLVM-C.dll` uncontained (static CRT); P1b D32 `test_type_aliases`
      alias-uses bound still fails under sustained > ~1.6x CPU inflation (Linux ratio ~4.9x, user call)
- [ ] Per-target `Backend::direct_result_leaves` (today 3 = x86-64 integer case; AArch64 returns up to 8 leaves in
      x0-x7, float leaves in XMM / v registers) before arm64 codegen (fast-builds.md step 6 notes)

## R1d 128-bit integers (user 2026-11-18, after P1, before R2) — spec §5

- [ ] `i128` / `u128` end to end: lexer/literals (full u128 range), checker, constant folding (today
      `Wide = __int128` in `src/crux.hpp:463` cannot hold u128 max or detect i128 overflow -> overflow builtins
      or wider type), lowering incl. checked ops (`llvm.*.with.overflow.i128`), wrapping ops, shifts, `as` casts
      both ways incl. floats, optionals / results / arrays / struct fields, formatter + grammars
- [ ] Layout + ABI: 16-byte alignment (x86-64 + AArch64 datalayout), `extern C` params / returns match clang
      `__int128` (C twin call test both ways), Direct-passing leaf rules (`direct_result_leaves`)
- [ ] Runtime helpers: 128-bit div / rem / mul-overflow / float conversion (`__divti3`, `__udivti3`, `__muloti4`,
      `__floattidf`, ...) link on Windows (no libgcc: ship or embed compiler-rt builtins) + Linux; test each
- [ ] Tests: boundary values (min / max / -1 / 2^64 edges) O0 + O2, Win + Linux; traps P0001-class per op;
      constant-fold errors; perf gate untouched for programs without 128-bit types

## R2 Bounded text slice (allocation-free)

- [ ] String literal -> static `StringView` (no allocation), `.bytes(): Slice<u8>`, `.byte_len()`
- [ ] `stdlib/` package (`std`), `std::string::utf8` in Crux: validate, decode-next, encode, scalar count
- [ ] Shared oracle vectors -> generated Crux fixtures, O0/O2, Windows + Linux
- [ ] Minimal `unsafe fn` + one reviewed retype primitive -> `std::string::utf8::view(Slice<u8>): StringView fails Utf8Error`
- [ ] `StringView`/`String` names need explicit import; literals typed without import
- [ ] Owned `String` + lossy replacement NOT in R2 (allocator, R5)

## R3 Editor tooling E0/E1 (LSP + Zed + VS Code) — main focus after R2

Bar (user 2026-11-18): best editor experience possible (rust-analyzer / clangd class). Step 0 doc plans E2/E3 as R3
sub-phases (completion, signature help, references, rename, semantic tokens, inlay hints, code actions, hierarchy,
workspace symbols), incremental frontend for per-keystroke latency, measured latency budgets.

- [ ] E1a grammars: Tree-sitter + Zed extension, TextMate + VS Code extension
- [ ] R1c syntax in grammars + LSP (`r1c-array-view.md` R3 merge checklist)
- [ ] Source-provider/overlay boundary in frontend (unsaved buffers, no disk reads for open docs)
- [ ] `crux lsp`: bounded framing/JSON, lifecycle, versions, cancellation, UTF-16/UTF-8 position mapping
- [ ] Diagnostics, document symbols, hover, go-to-definition, formatting (shared formatter)
- [ ] Step 0: multi-diagnostic recovery (collector, error type, per-decl recovery, parser resync, cap) (audit #3)
- [ ] Formatter CRLF line endings + `newline` setting (audit #11)
- [ ] Sign-off: user edits a representative `stdlib/` module comfortably in Zed and VS Code
- [ ] E2 completion/signature help; E3 references/rename/semantic tokens (later, incremental)

## M Programmer's manual (user 2026-11-18) — living, starts beside R3; design doc first

- [ ] Step 0 design doc `docs/architecture/manual.md`: audience (C/C++/Rust programmers), chapter map, tone, source
      format (`docs/manual/*.md`), doc-test harness (` ```crux ` blocks: compile / run / expect-output / expect-error
      code), site build (static HTML, offline), versioning vs spec
- [ ] Doc-test ctest (`manual-doctest`): extracts blocks, runs with private `cruxc`, fails on drift; fail-on-old shown
- [ ] M1 chapters for what exists: tour, toolchain + `crux` project/fmt, types + numeric checks, structs/methods,
      ownership + moves, borrowing + `from`, cleanup/`defer`/destructors, optionals + enums + `match`, `fails`/`try`,
      modules + `pub` + imports, arrays/views, `@target`, diagnostics guide
- [ ] Manual rule active (header): later phases (R2 text, R4 generics/closures/`=>`, R5+) each ship their chapter
- [ ] `crux doc` (user 2026-11-18: Javadoc / C# docs style), own design doc `docs/architecture/crux-doc.md`:
      - Source: `///` comments (spec §2), Markdown text + Javadoc-style tags: `@param`, `@returns`, `@fails`
        (per error case, like `@throws` / `<exception>`), `@panics`, `@example` (doc-tested), `@see`, `@since`,
        `@deprecated`; `{@link path::Item}` cross-links resolved by the compiler (broken link = error)
      - Checks: tag/param names match signature, missing docs on `pub` items = warning (std: error)
      - HTML site, offline, no JS framework: overview -> module pages -> type pages; member summary tables
        (fields, methods, interface impls) + detail sections; full signatures with linked types; index of all
        items; search; source links; `@target` availability badges
      - JSON output (versioned schema) feeds LSP hover / completion docs -> same text in editor and site
- [ ] Sign-off: user reads tour + ownership chapters, writes a small program from the manual alone

## R4 Compiler foundations for library growth

- [ ] R4 step 0 (before any generics code; user 2026-11-18): design doc `docs/architecture/generics-borrowing.md`:
      default meaning of plain `T` (owned, maybe non-copyable, not `ref`, not `linear`; opt-in bounds `Copy`,
      `Linear`, later `ref`), closure + associated-type borrow rules (`from` defaults); guarantee "checked generic
      body -> no instantiation adds a borrow error or hole"; executable reference model of core borrow rules
      (differential vs compiler on generated programs); adversarial catalogue (Rust soundness bugs, Polonius
      cases); paper code first (std iterators, Map, sort, Rhift-style GPU API, Ptah-style handlers); restrictions
      liftable without breakage
- [ ] General generics (monomorphized structs/functions), needed by `Array<T>`, `Map`, `Slice<T>` APIs
- [ ] Remaining M2: optional matching, partial moves, result obligations through owners/refs
- [ ] `ref struct` borrowed structs (spec §6, user 2026-11-18): one scope, `from self.field`, storage limits;
      before R5 collections/iterators. Design pass done: generics+operators + closures specified (§11); implement with R4 generics
- [ ] Expression bodies `=> expr` (spec §4, user 2026-11-18): named functions first (parser, formatter, LSP/editor
      grammars, `fails` + void cases, tests); closure `=>` bodies land with closure stage 1. No implicit block returns.
- [ ] Error wrapping `name wraps E` (spec §8, user 2026-11-18): enum variant with `cause: E`, one-step wrap in `try` /
      `return call()`; duplicate-wrap + chain rejection tests, traces, `match .v { cause }`; update fallible examples
- [ ] Destruction redesign (spec §9, user 2026-11-18): `drop T { }` with owned `self` (fields may move out),
      field defaults (const), `errdefer`, `linear struct` must-finish types; replace `drop fn` (no compat)
- [ ] CFG worklist borrow/liveness (linear in loop nesting) + E0202/E0902 split (audit #4, #7). Absorbs old P1d
      borrow scaling (fast-builds.md "Step 1c"): sequential loops / many live borrows quadratic, nested loops with
      locals ~d^4, joins x live result positions (40 empty `while` over `L16` param 31 s Debug), just-under-floor
      result budget ~20 s Debug / 2 s Release per 1-2 KB, long `::` type path quadratic (400k segments 15-28 s);
      gate: each case linear-time test; remove the P1 stopgap bound if no longer needed
- [ ] Reject private types in `pub` interfaces (audit #10, spec clarified); iterative operator chains (#12)
- [ ] `unsafe` boundary + raw pointers `T*` (spec section on unsafe), needed for audited primitives

## P2 Fast builds II (after generics)

- [ ] Generic instantiation cost: dedupe identical instantiations, cache across modules, budget per gate
- [ ] Fast debug backend for O0 (own x86-64/ARM64 codegen, LLVM only for release), A/B vs P1 numbers first
- [ ] Function-level incremental (query-based frontend, per-function objects, hot relink)
- [ ] Frontend scale (old P1d, fast-builds.md steps 17-19): throughput >= 20 MB/s/thread, parallel frontend, body
      skip only on budget miss; measured on real generic-heavy code
- [ ] O2 + link (old P1e, fast-builds.md steps 20-22): O2 strategy A/B (cold <= clang -O2 on C twin), O1-class
      fast-dev profile (step 20b), link scaling / in-process lld decision
- [ ] Sign-off: full one-body edit rebuild (frontend included) <= 150 ms on a 100k-line project

## R5 Allocation + collections + owned text

- [ ] Allocator interface, `Array<T>` growable, owned `String` (`String.from`), checked `from_utf8`
- [ ] Map/Set, formatting into writers, binary primitives

## R6 OS layer (C interop M3a-c first)

- [ ] Embeddable libraries (design `docs/architecture/embeddable-libraries.md` + spec amendment first; lesson from
      Rhift + C3 stdlib: load-time dbghelp, process-wide crash hooks, two stdlib copies in one host):
      std layered internally per spec §16 (one public `std` root; allocation-free parts pull in no
      allocator/OS); no global side effects in library code (no static ctors,
      no handlers); panic/alloc/log as host hooks; static/dynamic lib for C hosts with hidden std symbols (no
      clashes between two Crux libs + Crux host); Crux-to-Crux = one std copy at final link; gate links 2 libs +
      host into C and Crux programs, checks imports, symbols, handlers untouched
- [ ] Vendored C library pipeline (for wrapped std engines, `docs/architecture/std-standards.md`): pinned
      sources, prebuilt static libs per target shipped in toolchain (users never compile C); symbol prefix/rename
      for ELF + COFF (AWS-LC native prefix; own rename step for curl/nghttp2/...); gate links 2 Crux libs + host
      with its own OpenSSL/curl, no clashes; C over C++ deps (no C++ runtime/exceptions in std)
- [ ] `P0007 stack overflow` runtime handler (Windows vectored handler, Linux sigaltstack), best-effort location;
      executables only, opt-in; never installed by a library
- [ ] Error-return traces (spec §8): per-thread buffer on try/err paths, on in debug/fast-dev, printed by
      `crux test` + `std::debug::error_trace()`
- [ ] Lock entries validated (reachable) before loading (audit #13)
- [ ] extern C bool round-trip tests C->Crux and Crux->C, both triples (Crux args `i8 zeroext` / results
      `zeroext i1`, step 6b; MSVC dirty-upper-bit exposure)
- [ ] C ABI imports/exports (M3), `std::io` errors, `std::fs::file_size_utf8` + conformance + fault injection
- [ ] Path/PathView, files, buffered I/O, env, args, time

- [ ] C header import tool (SDL3, Vulkan, OpenGL, platform APIs), C callbacks, explicit struct layout/alignment

## S Self-hosting (formatter first, then compiler; parallel lane to G; design doc first)

Needs R4 generics, R5 collections + owned text, R6 files/args/process + C interop. Bootstrap seed = C++ compiler
(stage0), kept building the Crux compiler until stage2 == stage3; then decide seed policy (frozen C++ stage0 vs
committed bootstrap artifact) in design doc.
Friction log: every S (and G) step records design pain points in `docs/friction-log.md` (what hurt, workaround,
proposed language/std change); reviewed per phase end -> spec amendments or std additions, never silent hacks.
- [ ] S1 `crux fmt` in Crux: byte-identical output vs C++ formatter on whole corpus + fuzz differential; perf >= C++
- [ ] S2 Compiler frontend in Crux (lexer, parser, resolver, checker, borrow): diagnostics JSON identical vs C++
- [ ] S3 Lowering in Crux via LLVM C API (P1 in-process design carried over): `ir_snapshot` byte-identical vs C++
- [ ] S4 Bootstrap: stage0 (C++) -> stage1 -> stage2 -> stage3; stage2 == stage3 bytes; Win + Linux
- [ ] S5 Perf: self-hosted compiler meets P1 budgets, faster than C++ compiler on the large-project generator
- [ ] S6 LSP + project CLI in Crux; C++ tree retired to bootstrap-only (or removed per seed policy)

## G Games + graphics track: Rhift flagship (after R6 C interop; design doc first)

Rhift (`C:/repos/rhift`, C3 GPU layer D3D12 + Vulkan, C ABI, hosts Ptah + ProjectVortex) stays C3 until ported.
Ships as standalone first-party Crux package, not in std.
Paused (user 2026-11-18): Rhift + Ptah (UI toolkit, GPUI fork, future bundled first-party package on Rhift)
development frozen until Crux is ready: R4 generics/unsafe, R5 allocators, R6 C interop, R8 concurrency, closures.
Decided: native Crux rewrite, C3 code = reference only, use Crux features to improve the libraries.
Readiness check at every milestone end -> tell user when met:
- Rhift: R4 generics + `unsafe`/raw ptrs, R6 C interop + header import (D3D12/Vulkan), SIMD + atomics, R5 allocators.
- Ptah (after Rhift usable): + closures/callbacks, traits, R8 concurrency, text/Unicode std, owned String.
- [ ] SIMD vector types (`f32x4` etc.), math lib (vec/mat/quat), float semantics + fast-math stance per spec
- [ ] G1 Crux uses C3 Rhift via `rhift.h` + header import tool: window + triangle sample, Windows + Linux
- [ ] G2 Rhift generators (bindings D3D12/DXGI/Vulkan, shader-tool host code) gain Crux output
- [ ] G3 Port Rhift module by module behind same C ABI (needs R4 unsafe/generics + atomics); Rhift tests run vs
      both builds; perf vs C3 build; Ptah/Vortex unchanged
- [ ] G4 Publish Rhift Crux package + native Crux API next to C ABI
- [ ] Small game loop demo on Rhift (input, timing, arena/frame allocators); perf vs C on game-like workload
- [ ] Hot reload of game module (shared library swap) for fast iteration

## R7 Applications

- [ ] JSON, hashing, compression; Vortex asset packer with independent archive verification
- [ ] More collections, native integration

## R8 Concurrency I: threads + jobs (spec §12 staging, user 2026-11-18)

- [ ] Memory model gate + atomics with explicit ordering (needed by Rhift rewrite)
- [ ] OS threads, scoped worker jobs (structured join, borrows into scoped jobs), mutex, channels, transfer/share
- [ ] Globals (spec §4): `static` share-safe const-init, `Once<T>`, `MainThread<T>`, `thread_local static`

## R9 Concurrency II: async + networking (own design gate)

- [ ] Async I/O design BEFORE any network API: event loop (IOCP / epoll / io_uring) + integration of wrapped C
      engines' loops (curl multi, c-ares, nghttp2); cancellation; blocking + async API shapes
- [ ] Then networking: sockets, DNS (c-ares), TLS (AWS-LC, OS cert store glue = own design step), HTTP client
      (libcurl) + server (llhttp/nghttp2), per std-standards wrapper rules

## Open design questions (do not invent; ask user / amend spec)

- None open. Resolved 2026-11-16 -> `docs/Crux_Arrays_Text_Amendment.md`.
