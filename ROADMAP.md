# Crux roadmap

Dependency order, not a promise of simultaneous work. Authority: `docs/Crux_Language_Spec.md` (one folded spec) +
`docs/design_extensions_manifest.json`. Status detail: `docs/IMPLEMENTATION.md`. Current step: `STATE.md`.
Checkbox = verified (build + tests + rejection tests; user-visible = live run). Sign-off lists name manual parts.
North star: simplicity of C + features/safety of Rust, balanced. Targets: libraries, games, graphics, native apps.
Every feature: does it keep the language small and readable? Does it build fast?
Manual rule (ACTIVE, M step 3): every user-visible language / tool feature updates its `docs/manual/` chapter in the
same commit; examples are doc-tested (`manual-doctest`: compile + run + expected exit / error / panic), so the manual
cannot rot. Each phase ships its chapter (R2 text, R4 generics / closures / `=>`, R5+). Site: `scripts/build_manual.py`.
Std quality bar (every std module): `docs/architecture/std-standards.md` - RFC/standard compliance with
conformance vectors, safe API (untrusted input -> errors, bounded), fuzzing, perf parity vs best C/Rust, gated.
Systems/hardware rules: folded into `docs/Crux_Language_Spec.md` (phases H1-H9; calls SH1-SH36 = spec Appendix A).
Debug-info rule (from H1): every new lowering feature emits debug info + a scripted debugger test.

**Order now (user 2026-11-27, supersedes the notes below where they conflict):** self-hosting S2-S6 -> backlog.
Finish Crux features (L-7, H7 + H7m, R9 async, H9.3d COM slice 2, every open RF2.d friction row) -> Rhift + Ptah
adoption prompts -> **P2 compile speed phase** -> only when compile speed is satisfactory (user call): Vortex go
(checklist in `## V` `### Vortex go`). Vortex runs as its own agent in its own repo; this repo then keeps one lane on
friction standby. **P3 = S2 frontend in Crux, data-oriented** (user 2026-11-27) starts after P2 b3 + b4 merge and
runs in parallel with Vortex; S3-S6 stay backlog.

**Order (user 2026-11-19, critical path to self-hosting + Rhift; supersedes older order notes):**
- Lane A: stopgap S1 -> T1 -> stopgap S2 -> R4 (R4a -> R4a+ -> R4b ..) -> **L** core ergonomics -> R5 -> R6a -> **HX1** ->
  H9 Win/Linux part (H9.0-H9.3 + H9.6; done h9-6 2026-11-25, H9.3d carried to after H6.1; H2 + H3 done by lane B meanwhile, see Split 2) -> **HX2** (light: soundness + net / save / untrusted-input lines
  only; rest of debt -> HX3 after G2) -> G1 Rhift rewrite (direct Vulkan / D3D12 triangle) -> G2 -> G3 -> G4 full Rhift
  (user 2026-11-21: milestone = full Rhift, not the triangle) -> S2.. -> rest. G0 design doc moved to lane C now (below).
- **Split 2 (user 2026-11-21, "do 1-3"):** shrink lane A's serial path further.
  (1) Lane B after R4c c2: H2 raw memory -> H3 layout (built-in pointer / layout types, no user generics; rebase on
  lane A each step since H2 touches borrow). (2) Lane B also takes R5 allocator core (Allocator interface, arena,
  page allocator; needs only c2 interfaces); lane A keeps R5 collections + owned text after generics.
  Lane B priority: anything gating HX1 first (R6a C interop M3 once lane A nears R6a), then H2 / H3 / R5 core, then
  the rest of its Rebalance list. (3) Lane C after vendored step 7: G0 Rhift doc (user review gate) -> S1 `crux fmt`
  design doc -> Crux formatter skeleton on today's features (lexer, token stream, arrays / slices), grown as each
  feature lands (dogfood: every new feature used at once, friction -> `docs/friction-log.md`) -> design docs ahead
  of builders: H2, H3, H9.0. (User 2026-11-22: lane C may take any work, compiler core included.)
- **G1 pull-forward (user 2026-11-21):** triangle needs only C interop (R6a), H2, H3, H9 COM / dylib / varargs +
  generics / closures / owned text. Off lane A's path, run in parallel (lane B after its list, lane C for docs):
  S1 `crux fmt`, H4 atomics, H7 SIMD (+ math lib), H5 / H6 / H8, H9.4-H9.5 (macOS). Hard rule: H4 + H7 land before
  G2 (threading / math first appear there); Rhift friction from G1 feeds H4 / H7 design docs before they build.
- **Threads before Rhift (user 2026-11-23, "do all 3"):** (1) before G1: H4.0 memory-model doc + R8.0
  concurrency design doc + H4.1 `Share` / `Transfer` marker checks, so G1 types declare thread-safety from day
  one. (2) Lanes B / C now (before Thu 2026-11-26 one-lane drop): H4.1 -> H4.2 `Atomic<T>` -> H4.3 statics (no G1
  dependency). (3) After G1, before G2: rest of R8 (OS threads, scoped jobs, mutex, channels, thread-safe
  stdout), H4.4-H4.6, H5, H7.
- **S1 sign-off (user 2026-11-24):** approved on byte-identical output vs the C++ formatter (render + fuzz
  differential); no separate manual check.
- **Build config before G1 (user 2026-11-24, "do what you think is best"):** H4.3 statics + H5 (H5.0-H5.4b)
  pulled before G1: lane C after SA.6, then lane A order after Thu one-lane drop. Lane C order: SA.6 -> H4.3 ->
  H5.0-H5.4b -> SA.7 / SA.9 / SA.11 / SA.8.
- **Lanes B / C to Thursday (user 2026-11-23, supersedes "after G1" in the bullet above):** pull pre-G2 work
  forward (~30 steps per lane fit). Lane B: H4 -> R8 -> H7. Lane C: S1 -> H4.3 -> H5 -> H6 / H8. Out of own work ->
  any lane A step not chained on the step before it (DF slices on other files, HX1 debt rows, H9 rows) to bring
  G1 closer. Planners keep design docs ahead (R8.0, H5, H6, H7, H8).
- R4a+ sparse borrow engine (lead D142, right after R4a): sparse def-use propagation + loan interning per place +
  loop-forest liveness; goal: all D106 shapes linear (nloops2 / nloops3 / chain / depth; data `r4-foundations.md`
  Notes `### a4`). Design + steps sp1-sp8: `docs/architecture/borrow-sparse.md` (D171-D180).
- Lane B (parallel, disjoint code): R3 editors (R3b -> R3c -> R3d, user 2026-11-20) -> H1 -> R1d -> R2 (M moved to lane C).
- **Rebalance (user 2026-11-21: lane A overloaded).** Lane A keeps only the serial chain to HX1: R4a+ borrow engine ->
  [ ] R4a+ perf carry (D451, item under R4a+ sp8; user 2026-11-21: before c2) -> R4c generics c1-c8 -> R4d closures + dyn d1-d6 (plans: `r4-foundations.md` Steps; step 0 doc done) -> L1 range-for
  + L7 interface default bodies + L2 tuples + L5 labeled break / continue (moved from lane B, user 2026-11-22) -> R5.
  Moved off lane A (no generics / borrow-engine dependency):
  - Lane B after R2: (1) R4b steps without new borrow shapes: b1 nits (#10 private types, #12 flat chains, `::`);
    (b2 `=>` bodies, b3 `wraps`, L3 `test` decls, L4 `@embed` (security review) -> lane C, lead 2026-11-22; rebase on A). (2) After
    sp6j flip (dense engine deleted, so borrow changes land once): R4b b4 `drop` + field defaults, b5 `errdefer` +
    `linear`, b6-b7 `ref struct`, b8; L8 match guards /
    patterns. (3) R6a runtime +
    C interop: C ABI M3, V1 C variadics, P0007 stack-overflow handler, error-return traces, C header import tool.
    Lane B rebases on lane A each step when it touches borrow / lowering (rule below).
  - Lane C after D2 (D3-D5 interleave): R6a tooling: lock-entry validation (audit #13), vendored C library pipeline,
    extern C bool round-trip tests; design docs ahead of the builders (planner: embeddable libraries, R6a
    interop step plans, L spec lines); manual chapters + conformance cases per landed L / R4 feature; HX1 pre-clear of
    non-core `docs/hardening-debt.md` lines (tooling / lsp / manual / bench).
  - Still 3 builders (machine cap). R6a std wrappers needing generics (Path / files / buffered I/O) stay after R5.
  - **Split rule (user 2026-11-21: "split where possible on any phase").** Every phase: lane A keeps only the
    serial soundness / engine core; each step's non-core parts (formatter, tree-sitter / Zed / VS Code grammars,
    LSP, manual chapter, conformance cases, fuzz seeds, bench / docs) go to lane C as a follow-up step once the
    core step lands; core-adjacent steps that only need the landed core go to lane B. Lead checks file overlap
    per brief (no two lanes in the same core file at once). Lead redistributes steps between lanes any time
    (user 2026-11-22): all three lanes busy on the roadmap; a short queue pulls the next unblocked step from the
    longest lane.
    - [x] R4c (done 0.3.23 `r4c-c8-end`; open items = r4-foundations.md `### c8` R4c carry) (user 2026-11-21: lane B owns all of c2; lane A starts at c3 after the perf carry): A = (first [ ] R4a+ perf carry D451, then) c2 interfaces + impls ([x] slice 1 by lane B `r4c-c2`, D564-D567; [x] slice 2 `r4c-c2b` foreign-type impl + Self in bodies + crux-deep-3, D569; [x] slice 3 `r4c-c2c` alias-target reject + requirement types without impl + implicit `from` + fmt golden; [x] slice 4 `r4c-c2d` enum / primitive impls + interface generics impl side + parser member recovery, D570-D571; [x] c2 leftovers `r4c-c2e` E0411-E0418 swap + impl-form seed fixtures + slice 4 nits + H2.1a parser carries, D593-D594 (operator dispatch by arg type stays a leftover, Notes `### c2 slice 5`); [x] c2 lane C `c-iface-codes`: manual ch. 13 rows + examples E0411-E0418 (stand-in codes printed today, lane B swaps), tree-sitter / VS Code grammars for associated `type` + `Self.Name`, Zed rev re-pinned), c3 checked-once ([x] slice 1 `r4c-c3`, D454-D457; [x] slice 2 `r4c-c3b` calls: inference / explicit args / bounds / Copy, D458-D461; [x] slice 3 `r4c-c3c` generic methods + explicit args on paths + LSP param uses + BUG first(&q,&r).v, D468-D470), c4 monomorphize ([x] slice 1 `r4c-c4` free generic fns O0 / O2, provider fold crux-cgu-3, D462-D464; [x] slice 2 `r4c-c4b` cleanup-type instances, RECHECK_INSTANCES, enum / primitive bound calls, perf_gate `instances`, generic incremental fuzz, `$g` ABI note, D465-D467; [ ] slice 3 per r4-foundations.md Notes `### c4`), c5 generic structs / associated types ([x] slice 1 `r4c-c5` generic structs / enums: per-instance layout / traits / drop / match / generic fns, D471-D473; [x] slice 2 `r4c-c5b` generic aliases + associated types `T.Name` + slice 1 nits, D474-D475; [x] slice 3 `r4c-c5c` methods on generic structs + `Pair<u8>.make()` + alias literal paths + bounds on type params, D476-D478; [x] slice 4 `r4c-c5d` methods on generic enums (review fix) + `impl I for Box` on generic types, D479; [x] slice 5 `r4c-c5e` destructors on generic structs + slice 4 nits, D480; [x] slice 6 `r4c-c5f` call-arg generic literal bug + instance nesting limit + `Self` in bodies + `Twin<u8>.make()`, D481-D483; [x] slice 7 `r4c-c5g` impl-body `Self` bug + literal field inference + const params on types + enum dtors, D484-D486; [ ] c5 rest (impls for foreign generic types, assoc types in generic impls) per r4-foundations.md Notes `### c5 slice 7` Left),
      c6 const generics. B = [x] c1 parse + represent (parser / AST only, before c2; done `r4c-1-parse`, D559-D560), c7 operators table (after c4): [x] slice 1 `r4c-c7-ops` D-C216 `<linear T>` migration + `std::ops` (arith / Neg / bit / Eq) + `Rhs = Self` defaults + binary / unary / compound dispatch by operand types, D728-D731; [x] slice 2 `r4c-c7b-ops` `ops::Order` + `Ordering` + `< <= > >=` dispatch + interface symbol imports + manual ch 16, D732-D734; [x] slice 3 `r4c-c7c-ops` builtin conformances under bounds + generic-body operators + `f32 * V` statements + manual ch 16, D735; [x] slice 4 `r4c-c7d-index` `Index` / `IndexMut` for `a[i]` (read / write / compound / `&mut`, generic, cross-module) + manual ch 16, D736; [x] slice 5 `r4c-c7e-ops` bound args + Output hints + `fails` ban, D737-D738. [x] c7 done. [x] c7f `r4c-c7f` operator bounds imply `Output = T` (chains `a + b + c` on T, E0420), D740.
      Lane B runs c1 right after R2 step 5, before R2 steps 6-7 (lead 2026-11-21, user "do what's best"): lane A
      starts c2 the moment R4a+ (incl. the D451 perf carry) ends.
      C = per landed c-step: formatter + grammars + LSP (hover / completion of generic params) + manual + conformance;
      [x] c8 phase end `r4c-c8-end` (`gen_project.py --generics` G9, recheck-instances full suite, friction review, 0.3.23, D739).
    - R4d: A = d1 `&I` object safety + vtables, d3 borrowing closures, d4 move closures. B = d2 non-capturing
      closures + fn pointers (after d1), d5 dogfood paper code. C = editor / manual / conformance per step.
    - L: A = L1 range-for + L7 default bodies (need R4c / R4d core) + L2, L5 after R4d. B = L8 (rule above). C = L3, L4 + editor /
      manual / conformance per L step.
    - R5 and later: planner splits each phase doc into A core / B adjacent / C tooling columns at step 0.
- Lane C (user 2026-11-19, 3rd builder; any work incl. compiler core, user 2026-11-22): T1 steps 2-5 -> M -> **D** docs consolidation (after C batch 20) -> bench /
  docs nits -> rebalance items above. **G0 pulled forward (user 2026-11-21):** after vendored C step 7, lane C writes
  the G0 Rhift design doc (paper API only, no compiler features needed) before the `$"` LSP follow-up; its friction
  log / language-needs list feeds H2-H9 design docs (unsafe, layout, atomics, SIMD, COM) before they are built. Lane A skips T1 (stopgap S1 -> S2 -> R4 ..). Lane C timing runs pause A / B builds.
- GOAL (user 2026-11-20): keep the current items + order; each step < 1 h (bigger -> slices). "Hardening" = the
  rigorous TDD layer (RED proofs, oracles, fuzz, test matrices, TSan / Linux sweeps), deferred to HX; perf + DX
  steps are features and keep their own measurement. Harden when issues appear + by testing at the end.
  FAST MODE: steps = build + G2 + few example tests; phase ends = G1 G8 G2 G7 G12 G3 (pushable; G12 Linux compile); Linux / TSan / fuzz /
  RED matrices -> `HX`; review blockers only; debt -> `docs/hardening-debt.md`. Bug found in use -> fix + one test
  at once. Cycle (user 2026-11-20): fast features -> hardening phase (clear `docs/hardening-debt.md` + full
  tests) -> milestone prototype -> next features. HX1 after S1 fmt landed (all lanes join; S1 went first), HX2 before G1 Rhift triangle.
- Later: H5, H6, P2, R6b, H8, R7-R9. Lane B items that touch lowering rebase on lane A per step.
- R6a = minimum for fmt + compiler: files, dirs, args, env, process spawn / exit codes, C interop M3a-c. R6b = rest.
- Dogfood: from R4 generics, new std code (R5, R6a wrappers) is written in Crux, not C++; pain -> `docs/friction-log.md`.
- Review weight: language / feature steps reviewer medium; high + verifier only for cache / security / net / file
  formats / phase end. Heavy gates at phase end only.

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

## R1c Array/view completion — spec: `docs/archive/spec/Crux_Arrays_Text_Amendment.md`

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
      `docs/archive/history/PERFORMANCE-pre-p1c.md` "P1a phase end", `docs/audits/2026-11-18-p1a-security.md`): generator + twins, `benchmark_builds.py`, counter gate in pre-push,
      `struct_step` sanity, direct lld + embedded runtime, O0 IR shape for FastISel (steps 1-6);
      1b remove program-size caps; 1c remaining language/tool caps + large-stack frontend thread (no arbitrary
      limits: list in doc "Step 1b" notes) + `crux fmt` project-scale input (no args = manifest sources, dir arg,
      `@file`; today files-only -> Windows command-line limit ~270 abs paths)
- [x] P1b in-process LLVM via C API (0.3.12; phase end 2026-11-18: gates green Win + Linux, A/B vs 0.3.11 O0
      0.69-0.80x, O2 0.89-0.94x, D23 met, in `docs/archive/history/PERFORMANCE-pre-p1c.md` "P1b phase end", audit
      `docs/audits/2026-11-18-p1b-security.md`): `llvm_ir` profile, LLVM supply, `TextSink` / `LlvmSink`, driver
      switch + ICE rework, security review (steps 7-11)
      - [x] 7 llvm_ir profile; [x] 8a vendor headers + manifest; [x] 8b loader; [x] 8d timings; [x] 8c emit/link;
        [x] 9a no text reads outside builder.cpp; [x] 9b structured inits; [x] 9c `Ref` + TextSink; [x] 10a-1 D26 flat Direct results; [x] 10a-2 LlvmSink; [x] 10b sink hook; [x] 11a switch; [x] 11b fatal + crash; [x] 11c audit (`docs/audits/2026-11-18-p1b-security.md`); [x] 11d phase end (`docs/archive/fast-builds-p1b-plan.md`)
- [x] P1c parallel + incremental codegen (0.3.13): CGUs, parallel codegen, per-CGU cache (keyed BLAKE3, deep
      interface hash, security review), no-op manifest, differential fuzz (steps 12-16)
      - [x] 12a per-module CGUs + link response file; [x] 12b buckets (D36); [x] 13 parallel (D37, D38, D56; G9 -jN wall 976 ms <= 1000, margin 24 ms); [x] 14a BLAKE3 (D57, D58; G9 -jN 974 ms, margin 26);
        [x] 14b per-CGU cache (D59, D60; one-body 1 of 21 CGUs); [x] 14c security review (D61-D63; audit 2026-11-19, fuzz 0 findings); [x] 15 no-op input manifest (D64-D71; audit rows 19-28; no-op check in crux.exe (D70 a); G9 no-op 14 / 33 ms vs 20 / 40 budget); [x] 16 phase end (differential fuzz 500 seq / 1717 ops 0 failures; G9
        vs 0.3.12 `PERFORMANCE.md` "P1c phase end": D43 met, O0 cold 100k Win 976 / Linux 882 ms; one-body / public
        100k miss = frontend -> D72)
      - [ ] P1c sign-off (pending, user): `crux build` a generated 100k project (`scripts/gen_project.py --size
        100k`), edit one private fn body -> rebuild reports 1 CGU built (`--timings` `cgus_built`), correct exit;
        touch a file -> no-op (no cruxc spawned); `python -I scripts/incremental_fuzz.py --crux <crux> --work <dir>
        --sequences 20` -> 0 failed
- [x] Stopgap (after P1c, user 2026-11-18): bounded borrow-check work per body -> clear error, no hang on the
      pathological cases below (real fix = R4 CFG worklist); `docs/architecture/borrow-stopgap.md` (D52-D54, D87)
      - [x] S1 meter + calibration (`borrow_work` counter; F 5.2e6 units, k 9); [x] S2 enforce + flag + tests
        (0.3.14; E0002, `--borrow-work-scale N`, D100)
- [ ] T1 gate speed (user 2026-11-19, between stopgap S1 and S2; checks never weakened): `benchmark_builds.py
      --opts-1m` default O0 (1M O2 back on user word); G3 / G4 / G10 concurrent, timed gates after alone; Linux
      gates on WSL ext4 clone (not `/mnt/c`); old-version G9 numbers cached per release, re-measured when a result
      is within 5% of budget; C + C++ twin of the generated project (same fns / module split, clang -O2 / -O0,
      `-jN`, Win + Linux) as benchmark rows beside crux. Plan `docs/architecture/gate-speed-t1.md`. Check: P1c phase-end gate set same verdicts, wall time
      before / after recorded in PERFORMANCE.md, C/C++ twin table published.
      - [x] T1.1 bench flags + Windows load from WSL; [x] T1.2 ext4 mirror + concurrent gates (D132, D133); [x] T1.3 reference
        cache + near-budget re-measure (D134-D136); [x] T1.4 phase-end runner (D137-D139); [ ] T1.5 validation + publish (part 1 verdicts done, D190-D193; part 2 timed + PERFORMANCE.md tables after T1.6); [x] T1.6 CPU-time
        timed gates, paired; Windows needs no quiet host, the Linux T1 / T2 parts keep the lease (user 2026-11-20; D194-D198)
        [x] T1.8 fast-tier trim: G2 wall 342 s -> 72 s (ctest shards, lsp-incremental 50 fast / 300 in G3; D199)
        [x] T1.9 G2 load flake (C bench 1): hang guards x CRUX_TEST_TIMEOUT_SCALE from sampled host load, perf
        guards in server CPU time, project-tool ctest TIMEOUT 600 (gate-speed-t1.md `### G2 load flake`)
        [x] T1.10 G2 load follow-ups (C bench 2): per-process load sample (D337), more guards scaled, ctest
        gates-timeout-scale (fixed int-overload scale bug), doc-site runs search.js under node, T1.8 nits
        [x] T1.11 bench / LSP debt (C bench 3): lazy SCALE + 120 s guards scaled; lsp_bench value checks + D209
        import-set / importing-refresh / 2k-token rows measured Win (D338, editor-tooling-r3.md `### C bench 3`);
        semantic-token 200000 cap test
        [x] T1.12 bench / doc debt (C bench 4): leased Win + Linux Release lsp_bench pair (only miss = completion
        D257), lsp_bench republish guard, full conformance + lsp-incremental-full run (gate-speed-t1.md
        `### G2 load flake`), plain-text search / A-Z summaries
        [x] T1.13 completion tail (C bench 5, D339): no probe at the module name -> D257 completion p95 met Win
        + Linux (9.7 / 6.9 vs 40 ms, editor-tooling-r3.md `### C bench 5`); plain_text literal `*` / `_`;
        odd --edits restore asserted
        [x] T1.14 completion prewarm (C bench 6, D340-D341): idle prewarm of the active doc's probe base ->
        100k completion max Win 77 -> 9, Linux 67 -> 11 ms (editor-tooling-r3.md `### C bench 6`); module
        slot = first token; mixed emphasis runs; cap test shown failing; same_spellings leaf fast path
        [x] T1.15 prewarm carry + explain hover (C bench 7, D342-D344): prewarm moves on close, backs off
        under other-doc requests (12 -> <= 4 prewarms); cap test < 0.3 s (test-only cap); hover by span
        index (900 diagnostics Debug 1.77 -> 0.50 ms), codeDescription gated (editor-tooling-r3.md
        `### C bench 7`)
        [x] T1.16 LSP debt sweep slice 1 (C bench 8, D345): real 200000 token cap in full tier; workspace
        build held under prewarm backoff + own backoff (cancelled builds 7 -> <= 2 per 12 requests); tidy
        clean on lsp debt files; probe miss / pre-disk-event tests (editor-tooling-r3.md `### C bench 8`)
        [x] T1.16b slice 2 (C bench 8b, D346): rename builtin names + `changes` fallback + cap / outside-folder
        tests; E0311 / E0006 quick fixes; workspace backoff kept across changes (editor-tooling-r3.md
        `### C bench 8`)
        [x] T1.16c (C batch 9, D347): LSP publishes open-file doc checks as warnings; E0311 trailing
        comment + test-helper capability merge (8b carry); doc-check tests (enum alias `@fails`,
        `@target`-dropped links, D335 anchors); running-prewarm preemption test
        [x] T1.16d (C batch 10, D348-D351): doc warnings codeDescription + hover; quadratic
        `doc_links` scan fixed (100k: +4.2 s -> +0.56 s Debug); markdown repr = Python (generated
        table); heading ids deduped across bodies; non-ASCII stem case test. `crux doc` project
        tests + site CRLF / multi-dir tests dropped (time box, debt lines open)
        [x] T1.16e (C batch 11, D352-D354): heading dedupe reset per page; hover error over warning by
        severity; `crux doc` dependency / `--error-limit` / input-guard tests; site CRLF + nested
        source tests; `doc_links` scaling guard (old code fails 20.9 vs bound 9); markdown fuzz
        container shapes (0 divergences). Page-path containment direct test dropped (unreachable)
        [x] T1.16f (C batch 12, D355-D358): code actions `changes` fallback; builtin-type rename test;
        E0311 remove-arm comment lines / shared line / CRLF; manual link cache drops on watched event;
        VS Code lens lexer-style scan; doc_links guard interleaved + retried. D353 LSP test dropped
        (unreachable); module-path mismatch warning + hints nits dropped (time box, debt lines open)
        [x] T1.16g (C batch 13, D359-D363): relative test WORK out of the CWD (work_dir.py, work-dirs
        ctest, G2 untracked-file check); E0311 walk-up indent rule; manual event path rule; index-skip
        warning; Type.method receiver hint + refresh test; no manual cache without watchers. Hints
        range walk via index dropped (time box, debt line open)
        [x] T1.16h (C batch 14, D364-D370): batch 13 review nits (manual path case, outside-roots
        index warning, manual lookup TTL); hints range index + work bound; token cut notice once
        per version; multibyte token test; seeded delta == full oracle; import prefixes, receiver
        type, builtin defaultLibrary tokens; benchmark_project --debug=none
        [x] T1.16i (C batch 15, D371-D373): broken-manifest outside-roots fix; @target import
        prefix tokens; is_builtin_type_name; pub field `public` token; save/close index refresh
        test; nested hint range test; batch 14 nit tests run on the pre-batch-14 binary. D277
        respelling coverage dropped (time box, debt line open)
        [x] T1.16j (C batch 16): D277 probe pinned by test; semantic `public` modifier from the
        pub flag (SymbolReference::public_symbol); LSP suite under Linux TSan 0 reports; fuzz_lsp
        Linux ASan run; fuzz_lsp disk / manifest / second-package opcode, raw outside-path skip
        [x] T1.16k (C batch 17): D277 debt narrowed + column-free assert; import placement needs
        `module` first token; one local probe per import; rename: qualified sites resolving
        elsewhere do not collide (D374); manual runner block cap + run budget + timeout /
        multi-file negative tests. Inlay hints last-good reuse not started (debt :68 open)
        [x] T1.16l (C batch 18): rename qualified-site import check walks the path by token
        (comment above `import` no longer hides it); E0202 pin keeps `at 1:<col>`; last-good inlay
        hints per unchanged function while the file has a syntax error (D375)
        [x] T1.16m (C batch 19): last-good hints memo keeps only borrow facts (fresh param labels),
        twin keys, rehash-safe lookup; rename ignores `import` inside a comment; workspace rebuild
        per change measured (`lsp_rebuild_bench.py`, D376: 25 s at 1000 modules, reuse = design note)
        [x] T1.16n (C batch 20): rename comment scan lexer-style (`// src/*.cx` no longer hides an
        import); borrow flag on inlay hints; doc-warning quick fixes W0701 / W0703 / W0707 / E0702 (D377)
        [x] T2 gate speed (user 2026-11-28 "gates stalling work", D-T2.1-D-T2.9): parallel clang-tidy (G8 1555-1759 -> 572 s
        contended), G2 / G3 `ctest -j <Jobs>` + suite shards + PROCESSORS + COST hints (G3 5106 -> 3066 s contended),
        machine-wide heavy-gate slot (G3 + full G8), perf-target report-only phase_end stage T4 (gate-speed-t1.md `### T2`)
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
- [ ] Hardening debt (P1c phase end): no-op `crux build` CPU grows with pool width (Win Release 100k, 40 runs,
      job-object CPU: -j1 55 ms, -j8 97, default 32 CPUs 137-145; wall 55 / 28.5 / 27.3; paired j8 vs j32 wall
      28.9 vs 27.4, CPU 80.5 vs 124.0; cause = thread starts + parallel file-open contention, not `protects()`)
      -> option: cap the no-op check pool at ~8 (CPU -35%, wall +1.5 ms; D38 records -jN CPU, does not gate it);
      `hash.cpp` `check_key_owner` other-owner case (uid / SID) untested: needs root / admin (chown,
      SeRestorePrivilege) -> privileged CI lane or a test-only owner seam
- [ ] Hardening debt (P1c phase end, D73): Windows serial (`-j 1`) cold 10k ~6-9% wall over 0.3.12 (325 vs 297,
      321 vs 298 ms; Linux 0.95x); timed gate cold CPU 1.111 > 1.10 at 5 samples (15.6 ms ticks), 1.00 at 9;
      cause unmeasured (suspects: 21 objects, per-CGU cache store, input manifest write) -> per-phase `--timings`
      A/B at `-j 1`, 15+ samples with A/A, then fix or user accepts (compile speed = core goal)
- [ ] Per-target `Backend::direct_result_leaves` (today 3 = x86-64 integer case; AArch64 returns up to 8 leaves in
      x0-x7, float leaves in XMM / v registers) before arm64 codegen (fast-builds.md step 6 notes)

## H1 Debug info + sanitizers (after P1c + stopgap, before R1d) — design: `docs/architecture/debug-sanitizers.md` (D74-D86), spec: amendment §4

Why here: every later lowering feature ships its debug info from day one (rule above); R2 std fuzzing needs
`--sanitize=fuzzer`; the debug-info budget row is set right after P1 so P1c caching is proven with debug on.
- [x] H1.0 [O] Design doc + feasibility audit (walls rule): each need -> LLVM-C `DebugInfo.h` call (append to
      `src/codegen/llvm_api.def`), CodeView module flag, lld-link `/DEBUG` + GHASH, DWARF 5, ASan / libFuzzer
      runtimes in the LLVM supply (Win + Linux); debug-off baselines. Check: audit lists every gap, none open
- [x] H1.1 [O] Line tables + scopes: compile unit / file per module, subprogram per fn, `!dbg` on every instruction
      incl. checks, cleanup, panic calls; `--remap-path-prefix`. Check: G5 IR snapshot unchanged with debug off;
      `.text` identical debug on / off O0 + O2; scripted lldb + gdb (Linux), cdb (Win) break by file:line
      (done: G5 32/32, object code equal, lldb Win; gdb / cdb wait for install = G11, Linux lldb -> debt)
- [x] H1.2 [O] Types + variables (scalars, structs, enums, optionals, results, arrays, views, `own T`, refs,
      aliases), params + locals. Check: scripted debugger prints each kind = expected text, Win + Linux
      - [x] H1.2a scalars, structs, aliases, refs, params + locals (+ H1.1 review carry: remap, PDB staging,
        artificial subprograms); lldb Win, code equal none/lines/full O0 + O2; Linux lldb -> debt (D295)
      - [x] H1.2b enums / optionals / results (variant parts, D289), recursive types, `if let` / arm bindings
        (done: D296 tag + per-variant struct form both formats, `own T` pointer, lldb Win; D289 DWARF
        variant parts + Linux lldb -> debt)
      - [x] H1.2c arrays, views, `own T`, real subroutine types (D293)
        (done: array + subrange, view `{ptr, len}`, signatures at full, lldb Win; fn pointer types wait for
        the language (D297); Linux lldb -> debt, so H1.2 stays open for the Linux run)
      - (Linux run done H1.3a: WSL lldb-23 debug-info-* 7/7 after 3 DWARF-shaped expectation fixes)
- [x] H1.3 [O] Output + config: PDB / DWARF 5, `debug = none|lines|full` (manifest + `--debug`), cache key bump,
      `crux.natvis` + LLDB / GDB formatters. Check: cache invalidation tests; formatter output tests
      - [x] H1.3a `[profile.dev|release] debug` + `crux --debug[=level]` forward, `crux-input-3` level-keyed
        no-op (debug builds hit again), PDB beside exe (deleted -> relink); D298 default flip -> H1.4, D299
      - [x] H1.3b `crux.natvis` + LLDB / GDB formatters
        (done: natvis per link in the PDB (D500), `Optional<T>` names (D501), lldb Win + Linux; gdb / cdb
        formatter cases written, unrun until installed (G11, D290); `own T` = plain pointer (D502))
- [x] H1.4 [S] Budgets (SH17): `benchmark_builds.py` debug rows (cold, one-body edit, link), byte-identical
      rebuild with debug, perf-gate counters. Check: A/B in `docs/PERFORMANCE.md` "H1"; met or named cause
      - [x] H1.4 slice 1 carries: G11 cdb green (D503 no CodeView columns, D504 aggregate params as
        locals, natvis `{err,en}`), gdb ByteInt `char`, check never gets a manifest debug level (D505),
        nested `Optional<Optional<T>>`; WSL gdb + lldb debugger tests green
      - [x] H1.4 slice 2: budgets (`benchmark_builds.py --debug none,full`, A/B, byte-identical, D298 flip)
        (done: Win O0 one-body 1.08x, cold 1.04x; D298 dev = full, D506; Win rebuild not identical D507 and
        Linux A/B -> debt)
- [x] H1.5 [O] Sanitizers: `--sanitize=address|fuzzer` for Crux programs + runtime variant, `crux fuzz`.
      Check: planted overflow (C twin writing into a Crux array) reported with Crux source line; fuzzer finds a
      planted bug in a Crux function; Win + Linux
  - [x] 5a Win `cruxc --sanitize=address` (D508-D511: D84 report names Crux line, PATH DLL never loaded)
  - [x] 5b Linux `cruxc --sanitize=address` (D512-D513: static runtime link, report names Crux line on WSL)
  - [x] 5c `crux --sanitize=` + `[profile.*] sanitize` + capabilities `sanitizers` (D514-D515: baked
        llvm-symbolizer, project run reports Crux line, no-op per set)
  - [x] 5d fuzzer passes + shim (D516-D517: `--fuzz-target`, libFuzzer finds planted P0001 Win +
        Linux, ELF ctors into `.init_array`)
  - [x] 5e `crux fuzz` (D518: build / run / test refuse fuzzer sets, corpus
        `target/fuzz/M.F/corpus`, planted P0001 found Win + Linux; D517 comdat fix)
  - [x] 5f close (5e carry: live `crux fuzz` output; TOOLCHAIN / IMPLEMENTATION docs, G5 identical,
        Linux slice tests, debt sweep)
- [x] H1.6 [O] Traces: programs emit raw frames + build id; out-of-process symbolization (`crux run|test|symbolize`);
      security review `docs/audits/<date>-h1-security.md` (debug-format parsing = untrusted input). Check: nested
      panic prints symbolized frames; symbolizer fuzz run or delegation test
  - [x] 6a raw frames + build id + `crux symbolize` + `crux run|test` symbolize (D519-D522: nested panic
        symbolized Win + Linux; 5f nits: capture tail boundary, `crux fuzz` waits on Ctrl-C)
  - [x] 6b security audit + bounds + log-parser fuzz (debug-sanitizers.md Notes `### H1.6 slices`):
        6a review fixes + bounds + build-id check + fuzz harness / tests/fuzz/h1 replay done (D523-D525, Win)
  - [x] 6c Linux leg of 6b: symbolized test + --release frames (D86) + 10 min libFuzzer + audit doc +
        bound-disabled proofs (hardening-debt.md H1.6b lines); name-only frames stay raw (D526), no uwtable
        (D527), fake-symbolizer bound tests (D528); audit `docs/audits/2026-11-21-h1-security.md`
- [x] H1.7 [O] Phase end (0.3.20, `crux-runtime-5`, capabilities `debug_info` + `symbolize`; D529 timeout
      override clamp, D530 version): Win G1 G8 G2 G7 G3 + Linux G1 G2 G11 on the tip; G4 / G10 / G9 / long fuzz
      -> HX (hardening-debt.md H1.7 lines); reviewer high
  - [ ] H1 sign-off (pending, user):
    - Automated (Win, worktree build dir `b`): `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G2,G11`;
      Linux: `pwsh -NoProfile -File scripts/gates.ps1 -MirrorOnly`, then in WSL `bash <mirror>/scripts/build-linux.sh`
      + `ctest --test-dir <mirror>/build-linux -L debugger-ext`
    - Win VS: `crux new h1demo`, copy `examples/arrays_views.cx` into `src/main.cx` (first line ->
      `module main;`), `crux build -o h1demo.exe` (dev = full), open h1demo.exe in Visual Studio (File > Open >
      Project/Solution on the exe), break in `sum`, F10 step: Locals shows scalars + the slice as `[len]` +
      elements (natvis); `examples/optionals.cx` / `results.cx` show `some(v)` / `ok(v)`
    - Win VS Code: same exe, `cppvsdbg` launch config, break + step, Variables pane as above
    - Linux lldb: same program built in WSL, `lldb <exe>`, `command script import
      <toolchain>/share/crux/debug/crux_lldb.py`, `b main.cx:<line>`, `r`, `n`, `frame variable`: locals +
      slice elements shown; `bt` names Crux frames
    - Panic trace: a program indexing past an array end, `crux run` prints `fn at main.cx:<line>` frames;
      `crux run --release` leaves raw frames + `no debug info` warning

## R1d 128-bit integers (user 2026-11-18, after P1 + H1, before R2) — spec §5

- [x] `i128` / `u128` end to end (0.3.21; editor grammars lack `+%` forms -> hardening-debt R1d.4): lexer/literals (full u128 range), checker, constant folding (today
      `Wide = __int128` in `src/crux.hpp:463` cannot hold u128 max or detect i128 overflow -> overflow builtins
      or wider type), lowering incl. checked ops (`llvm.*.with.overflow.i128`), wrapping ops, shifts, `as` casts
      both ways incl. floats, optionals / results / arrays / struct fields, formatter + grammars
  - [x] Step 1 names + host constants (check only): `Wide = _BitInt(256)` (D44), u128 -> f32 constant E0501 (D51);
        H1.7 carries 4a5522f (symbolize ms timeout), 03c87d3 (caps debug_info assert), 88697c4 (D530 cite)
  - [x] Step 2 helper supply: vendored compiler-rt builtins (12 measured + 2 closure) as embedded `int128.a` (D531)
  - [x] Step 3 lowering: shifts in count width (D48), f32 bounds / u128 -> f32 trap (D51), Direct results by
        8-byte words (D47); ops / traps / aggregates O0 + O2 Win + Linux
  - [x] Step 4 wrapping operators `+% -% *%`, unary `-%`, compound forms, every width (D49); extern C i128 =
        D532 (no surface until R6 / M3)
  - [x] Step 5 boundary matrix (`test_int128_matrix`: 6.5k checks, folded <-> param-fed <-> E0501 / trap) + docs,
        capabilities `int128` / `wrapping_operators` (D533)
  - [x] Step 6 phase end + security review: `docs/audits/2026-11-21-r1d-security.md` (rows a1-d1,
        `test_int128_security`), compiler-rt license installed, 0.3.21; G9 A/B deferred to HX (host busy)
- [x] Layout + ABI: 16-byte alignment (x86-64 + AArch64 datalayout), Direct-passing leaf rules
      (`direct_result_leaves`, D47); `extern C` twin call test vs clang `__int128` moved to R6 M3 (D46, D532)
- [x] Runtime helpers: 128-bit div / rem / mul-overflow / float conversion (`__divti3`, `__udivti3`, `__muloti4`,
      `__floattidf`, ...) link on Windows (no libgcc: ship or embed compiler-rt builtins) + Linux; test each
- [x] Tests: boundary values (min / max / -1 / 2^64 edges) O0 + O2, Win + Linux; traps P0001-class per op;
      constant-fold errors; perf gate untouched for programs without 128-bit types (G7); DI type width-generic,
      debugger print of a 128-bit local untested -> hardening-debt R1d.6
- [ ] Sign-off (R1d): automated (Windows) `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` and
      `python tests/test_compiler.py build/cruxc.exe build/test-work -k test_int128` green; Linux (WSL)
      `scripts/build-linux.sh` + `build-linux.sh --sanitize` green. Manual: write a small program with `u128`
      arithmetic, `/`, `%`, `as f64` and `+%`, `crux run` it O0 + `--release`; `u128 / 0` at run time -> P0002

## R2 Bounded text slice (allocation-free)

Design doc: `docs/architecture/r2-text.md` (steps 1-7, lane split, D534-D543).

- [x] Built-in `char` (user 2026-11-21: missing; spec §10 + core-ergonomics D650 + string-format D612 already
      assume it): Unicode scalar value (0..=0x10FFFF minus surrogates, 4 bytes), literals `'a'` / `'\n'` /
      `'\u{1F600}'`, byte literal `b'a'`: u8; `c as u32` free, `u32 -> char` checked (`char.from_u32(): char?`,
      constant out of range = E0501), compares, no arithmetic; `decode-next` yields `char`. First R2 step.
      Done `r2-1-char` (r2-text.md step 1); match ranges on char -> step 2 (D538).
- [x] `char` + integer patterns in `match`: literal arms, `'a'..='z'` ranges, or-patterns (r2-text.md step 2;
      done `r2-2-match`, D539-D543)
- [x] String literal -> static `StringView` (no allocation), `.bytes(): Slice<u8>`, `.byte_len()`
      (r2-text.md step 3; done `r2-3-strview`, D544-D548)
- [x] `stdlib/` package (`std`), `std::string::utf8` in Crux: validate, decode-next, encode, scalar count
      (r2-text.md step 4; done `r2-4-utf8`, D549-D553)
- [x] Shared oracle vectors -> generated Crux fixtures, O0/O2, Windows + Linux
- [x] Minimal `unsafe fn` + one reviewed retype primitive -> `std::string::utf8::view(Slice<u8>): StringView fails
      Utf8Error` (general unsafe + raw memory: H2) (r2-text.md step 5; done `r2-5-view`, D554-D557)
- [x] `StringView`/`String` names need explicit import; literals typed without import (StringView:
      step 3 D546; `String` is R5)
- [ ] Owned `String` + lossy replacement NOT in R2 (allocator, R5)
- [x] Lane C follow-ups: grammars (char / StringView / value patterns), formatter fixture + range spacing,
      literal hover, manual ch 3 char / StringView / utf8 + ch 8 value patterns, conformance (done `c-r2-follow`)
- [x] Lane C follow-ups 2: generics (R4c c1) + raw `"""` grammars (tree-sitter / Zed / VS Code), LSP generic
      param hover + typeParameter / raw string tokens, `StringView` hover spelling, manual ch 3 raw + ch 4
      generics / `unsafe`; vendor 6b carries D-C36 / D-C37 (done `c-follow-r4c`; `$"` holes wait for lane B)
- [x] Lane C syntax tools (H2.1 / R4c c3 syntax): tree-sitter + Zed + VS Code for `const T*` / `T*?`, `&raw [mut]`,
      `never`, `unsafe fn` members, `v.m<T>(..)`; LSP hover `unsafe fn` / `: never`, manual ch 4 E0104 + unsafe
      member examples (done `c-syntax-tools`; H2.5 grammars part; fmt-cx roles + generic structs left)
- [x] Lane C LSP `$"` + builtin hover: hole semantic tokens / hover / definition, folded `$"` value + byte_len,
      builtin type + `unsafe` / `&raw` / `never` hover table, c-syntax-tools nits (done `c-lsp-interp`, D-C90)
- [x] Lane C generic editors: c-lsp-interp review fixes, tree-sitter `&raw.f` / `&raw(x)` names, generic struct /
      enum params + instance hover (layout), corpus + scope tests (done `c-generic-editors`, D-C91); fmt-cx T* roles left
- [x] Lane C fmt-cx generics: fmt-cx `&raw` / `T.Name` roles (T* forms byte-equal), `&raw` token set = compiler in
      tree-sitter / VS Code, alias params + real generic scope ends in LSP (done `c-fmt-generics`, D-C92)
- [x] Lane C fmt-cx generics slice 2: review nits (requirement `<T>` scope in parser + fmt-cx, fmt-cx param depth,
      VS Code `T.Item` type slots), `T.Name` hover, generic param go-to-def, qualified instance keys (done
      `c-fmt-generics2`, D-C93-D-C94); tree-sitter `&raw &x` / `&raw {..}` left
- [x] Lane C generic methods: c-fmt-generics2 nits, editor coverage for c5 slice 3 (methods on generic types,
      `Pair<u8>.make()`, bounds; tree-sitter + VS Code + LSP call-site hover / go-to-def + fmt-cx fixtures),
      tree-sitter `&raw &x` / `&raw {..}` (done `c-generic-methods`, D-C95-D-C96)
- [x] Lane C static_assert editors slice 1: c-generic-methods nits (tree-sitter `match raw {`, imported `T.Name`
      bound, method `<U>`), tree-sitter `static_assert` item + statement, generic-impl corpus (done
      `c-static-assert-ed`, D-C97)
- [x] Lane C static_assert editors slice 2a: review nits (bound resolution, impl identity, strict static_assertion),
      tree-sitter offset_of `field_path`, VS Code scopes, fmt-cx module static_assert + fixtures (done `c-static-assert-ed2`)
- [x] Lane C static_assert editors slice 2b: shared checker exact_unit (review SHOULD), LSP hover size_of /
      align_of / offset_of / static_assert, static_assert symbols (done `c-static-assert-ed3`)
- [x] Lane C static_assert editors slice 2c: offset_of path go-to-def, go-to-def via `impl I` on generic types,
      annotated module static_assert fmt (C++ + fmt-cx), H2.3b memory op hovers (done `c-static-assert-ed4`, D-C98)
- [x] Lane C raw memory editors slice 1: ed4 nits (std.memory-resolved byte-op hover, active annotated
      static_assert test, requirement go-to-def pinned), `T: Plain` hover, Uninit method hovers (done `c-raw-mem-ed`)
- [x] Lane C raw memory editors slice 2: Uninit type hover in expr form, completion after `memory::`, tree-sitter
      corpus (`.new`, Uninit, unsafe assume_init), VS Code scopes, fmt-cx / C++ fixtures + slice 1 nits
      (done `c-raw-mem-ed2`, editor-r3d.md `### c-raw-mem-ed2`)
- [x] Lane C raw memory editors slice 3: nits (one std::memory op table, Plain lookbehind), checker "why not
      Plain" detail in E0832 (D-C99) (done `c-raw-mem-ed3`, editor-r3d.md `### c-raw-mem-ed3`)
- [x] Lane C raw memory editors slice 4: block static_assert inner hover; generic dtors / `Self` in generic
      bodies / alias static call in editors (D480, D482, D483, D-C100) (done `c-raw-mem-ed4`, editor-r3d.md
      `### c-raw-mem-ed4`)
- [x] Lane C c5 slice 7 editors: plain_rule perf + nits; const param hover / uses, inferred literal
      instance hover, enum dtor symbols (D484-D486, D-C101) (done `c-c5g-ed`, editor-r3d.md `### c-c5g-ed`)
- [x] Lane C H2.4b / H2.5 editors: ch. 14 links (E0902 row), `unsafe fn` / `unsafe { }` /
      `from_utf8_unchecked` hovers + SAFETY hint, `unsafe { }` SAFETY snippet; c-c5g-ed nits (D-C102,
      D-C103) (done `c-unsafe-ed`, editor-r3d.md `### c-unsafe-ed`)
- [ ] F0 text syntax (`docs/architecture/string-format.md` F0): `$"..."` / raw `"""` / `$"""` lexing (`$$` deferred, D626) +
      AST, const `+` + const interpolation folding (D601, D607), runtime holes = error until R5 (D600),
      formatter + grammars + LSP inside holes. Check: string-format.md verification (lexer tables, fold IR)
      Compiler part done (`r2-6b-interp`, R2 step 6); grammars / LSP / manual = lane C (debt `text | lane C`)
- [x] Phase end (r2-text.md step 7, `r2-7-end`, D563): security review `docs/audits/2026-11-21-r2-security.md`
      (UTF-8 / escapes / raw / `$"` scanning; fixes: nesting bound, linear nested scan incl. raw `$"""`),
      `crux-fuzz-utf8` + text seeds, Linux libFuzzer short runs 0 crashes. Gates: G1 G2 G7 green; G8 only hit =
      lane A `src/borrowing.cpp` lambda capture (pre-existing, not R2); G3 114/115, only `gen-project` (main's
      Windows staged-link nondeterminism, fixed on main 8386df3c); after rebase G1 G2 + `gen-project|utf8|fuzz-replay`
      14/14 green
- [ ] Sign-off (R2): automated (Windows) `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` and
      `python tests/test_compiler.py build/cruxc.exe build/test-work -k test_char -k test_text -k test_raw
      -k test_interpolated -k string -k utf8` and `ctest --test-dir build -R "utf8|fuzz-replay"` green
      (utf8 oracle + utf8 / text seeds); Linux (WSL) `scripts/build-linux.sh` green. Manual: write a program with `char`
      literals, a `match` on char ranges, `utf8::validate` / `decode_next` over a literal's `.bytes()`, a raw
      `"""` block and a const `$"{"a" + "b"}"`, `crux run` it O0 + `--release`; a runtime hole `$"{n}"` ->
      E0901, a runtime `+` -> E0102

## R3 Editor tooling E0/E1 (LSP + Zed + VS Code) — main focus after R2

Bar (user 2026-11-18): best editor experience possible (rust-analyzer / clangd class). Step 0 doc plans E2/E3 as R3
sub-phases (completion, signature help, references, rename, semantic tokens, inlay hints, code actions, hierarchy,
workspace symbols), incremental frontend for per-keystroke latency, measured latency budgets.

- [x] R3a merge-prep (branch `r3a-editors-lsp`, reviewed): editor + LSP worktrees renamed to Crux and ported
  onto P1c — Tree-sitter grammar + corpus (arrays/slices), Zed + VS Code extensions, `SourceProvider` overlays,
  checker resolution index, `crux lsp` (diagnostics, symbols, hover, definition, formatting), ctest `lsp` (fast),
  `docs/LSP.md`, `editors/README.md`. Zed `rev` = grammar commit sha: re-bump if merge rewrites it.
- [x] E1a grammars: Tree-sitter + Zed extension, TextMate + VS Code extension
- [x] R1c syntax in grammars + LSP (`r1c-array-view.md` R3 merge checklist) (done c-fmt-newline: R3b.4 corpus + alias LSP; tree-sitter 0 ERROR / 1222 gated)
- [x] Source-provider/overlay boundary in frontend (unsaved buffers, no disk reads for open docs)
- [x] `crux lsp`: bounded framing/JSON, lifecycle, versions, cancellation, UTF-16/UTF-8 position mapping
- [x] Diagnostics, document symbols, hover, go-to-definition, formatting (shared formatter)
- [ ] Step 0: multi-diagnostic recovery (collector, error type, per-decl recovery, parser resync, cap) (audit #3)
- [x] Formatter CRLF line endings + `newline` setting (audit #11) (done c-fmt-newline: R3b.3 D206 + fmt-cx slice 6; byte goldens, mixed / raw snippets, D-C112)
- [ ] Sign-off: user edits a representative `stdlib/` module comfortably in Zed and VS Code
- [ ] R3b + R3c per `docs/architecture/editor-tooling-r3.md` (D201-D221; covers rows above):
  - [x] R3b (8 steps): [x] 1 per-decl recovery (D222-D226; parity 8548 fixtures / 3405 rejecting / 0 diffs), [x] 2 syntax
    tolerance (D227-D228), [x] 3 formatter CRLF + `newline` key (D206), [x] 4 R1c grammars + Alias kind (D229-D230; grammar script 0 gated failures, was 24/547), [x] 5 LSP split + request table + bench baseline (D231; security review 1), [x] 6 completion (D232-D233), [x] 7 signature help + hover docs + folding + selection (D234-D236), [x] 7b user-reported fixes (package names D237, type slots D238, R3b.7 nits, Zed manifest guard), [x] 8 phase end (0.3.16, extensions 0.2.0; R3b.2 nit 1 fixed, LSP security review 2: diagnostics cap guard)
    - [ ] R3b sign-off (pending, user): in Zed and VS Code on `examples/imports/std/*.cx` + a
      `scripts/gen_project.py` project, check: highlighting; diagnostics while typing (syntax error in one
      fn + type error in another, both shown); hover (types, `///` docs); completion (locals, members,
      `module::`, variants, `let` / `const` / parameter / return type slots); go to definition (across
      modules / packages); rename (VS Code / Zed rename refused or absent until R3c: note it); signature
      help (`(` `,`, nested calls); folding; smart select (expand / shrink selection); format document;
      package names shown by name (`vortex-common::...`), never `p_<hash>`. Also decide D237 spelling mix
      (hover `pkg::mod::Name` vs diagnostics `pkg::mod.Name`). Collect the R3d "feels great" list here.
    - [ ] Hardening debt (R3b phase end): `main.cpp` sets `checks.types = not_run` after recovered
      syntax errors although what parsed was type-checked (D227); JSON consumers can misread it. Fix
      needs a new check value (`partial`) = diagnostics schema change (D205 keeps 1.0) -> decide with R3c.
  - [x] R3c (8 steps): [x] worker + snapshots, [x] root-unit incremental, [x] workspace refs, [x] rename, [x] semantic tokens + inlay
    hints, [x] code actions (E0310/E0100/E0104/E0111/E0204) + auto-import completion + call hierarchy, [x] latency budgets (D209; slice 1: all rows measured,
    `lsp_bench.py --check`, D255; slice 2: probe root recheck D256, completion 157 -> ~100 ms, signature 71 -> 26 ms, still over -> call D257), [x] phase end (0.3.18, extensions 0.3.0; fuzz_lsp + replay ctest, security review 2, D258);
    [x] bug carry R3c.3-R3c.6 (7 review BUG shoulds, branch `r3c-bugs-1`)
    - [ ] R3c sign-off (pending, user): in Zed and VS Code on a `scripts/gen_project.py` project (two packages):
      find references + document highlight (across modules / packages, through an `as` alias); workspace symbols;
      rename (declaration, alias binding, refused on a keyword / collision / file outside the folder); semantic
      tokens (colors on resolved names, stable while typing); inlay hints (binding types, parameter names,
      `from p`; toggle `crux.inlayHints.*` in settings, hints refresh); quick fixes (missing match arm, import an
      unknown name, `let` -> `var`, make `pub`, `from NAME`); auto-import completion (adds the import line); call
      hierarchy incoming / outgoing; completion / signature help latency feels fine at 100k (D257).
  - [ ] R3d "feels fantastic" (user 2026-11-20: after R3c, before H1; design doc first, planner, 5-8 steps):
    - [x] design doc `docs/architecture/editor-r3d.md` (8 steps, `## Steps: R3d`, D259-D269)
    - [x] step 1 slice 1 latency: borrow-free + body-scoped probes, `probe_body_rechecks` (D270, D271 floor measured)
    - [x] step 1 slice 2 latency: probes trust disk until an event + move refs (D272); signature `--check` pass, completion p95 miss = full probes only (D273)
    - [x] step 2 slice 1 error codes: `crux explain`, generated index + sync test, codeDescription + hover, `checks.types = partial` / schema 1.1 (D274, D275, D267)
    - [x] step 2 slice 2: diagnostics `pkg::mod::Name` spelling (D266, D276, D277) + slice 1 review carry (href anchor, cached manual dir)
    - [x] step 3 quick fixes (E0108 stub, E0101 rename, E0110 import, E0102 `as`) + `textDocument/typeDefinition` (D278); E0201 / E0203 `&` action has no mechanical case (D279)
    - [x] step 4 systems hover: struct layout / padding, const values, `@target` state, `new` allocation size (D262, D280)
    - [x] step 5 borrow seam: `src/borrow_facts.hpp` move / loan facts + sink, E0201 / E0203 "moved here" note, contract test `FactsTests` (D260, D281)
    - [x] step 6 ownership in editor: `moved` inlay hints (`crux.inlayHints.moves`), loan-region documentHighlight on `&` / `&mut`, `LoanFact.live` filled, both notes in relatedInformation (D282, D283)
    - [x] step 7 run / test code lens (VS Code) + Zed runnables / tasks, polish checklist tests, `crux explain` bound, security review 3, phase end (0.3.19, extensions 0.4.0; D284)
    - [ ] step 8 DAP (D269): after H1.3 debug output; R3d sign-off does not wait for it
    - [ ] R3d sign-off (pending, user). Automated (done at phase end): `scripts/gates.ps1 -Gates G1,G8,G2,G7,G3`.
      Manual, in Zed and VS Code on a `scripts/gen_project.py` project (100k lines) + an `examples/` program:
      `moved` hints after each `move` (toggle `crux.inlayHints.moves`); cursor on `&` / `&mut` highlights the
      loan region; hover on a struct shows size / align / offsets / padding, on a const its value, on `new` the
      allocation; hover on an error code shows the explain text, the code link opens the manual (`crux explain
      E0202` in a terminal); VS Code `Run` lens above `fn main` and `Test` in `tests/*.cx` run in the terminal,
      Zed run button beside `fn main` offers `crux run` / `crux test`; quick fixes (E0108 return stub, E0101
      rename, E0110 import, E0102 `as`); go to type definition; completion / signature help feel fine at 100k;
      no token / hint flicker while typing.
    - Ownership visible: move-site inlay markers, loan-region highlight for the reference under the cursor, borrow
      errors with the conflicting loan as related info + "why" notes
    - Error codes: `Exxxx` hover links to an explanation (`crux explain`), quick fix for every common error
    - Run / test code lens (VS Code) + Zed tasks / runnables for `crux run` / `crux test`
    - Go to type definition; go to implementations once R4 interfaces land
    - DAP debugger (breakpoints, stepping, locals): last step, runs after H1 debug info (may trail into H1)
    - Polish pass in both editors against a "feels great" checklist (user-defined, collected at R3b.8 sign-off)

## M Programmer's manual (user 2026-11-18) — living, starts beside R3; design doc first

- [x] Step 0 design doc `docs/architecture/manual.md` (D300-D305): audience (C/C++/Rust programmers), chapter map, tone, source
      format (`docs/manual/*.md`), doc-test harness (` ```crux ` blocks: compile / run / expect-output / expect-error
      code), site build (static HTML, offline), versioning vs spec
- [x] Doc-test ctest (`manual-doctest`): extracts blocks, runs with private `cruxc`, fails on drift; fail-on-old shown (`tests/test_manual.py` + `-selftest`, D306)
- [x] M1 chapters for what exists: tour, toolchain + `crux` project/fmt, types + numeric checks, structs/methods,
      ownership + moves, borrowing + `from`, cleanup/`defer`/destructors, optionals + enums + `match`, `fails`/`try`,
      modules + `pub` + imports, arrays/views, `@target`, diagnostics guide
      (slices: 01-04, 05-09, 10-13 incl. error code index; 75 doctest blocks)
- [x] Manual rule active (header): later phases (R2 text, R4 generics/closures/`=>`, R5+) each ship their chapter
- [x] Static site `scripts/build_manual.py` (offline HTML, one page per chapter, links `.md` -> `.html`); ctest `manual-site`
- [x] `crux doc` (user 2026-11-18: Javadoc / C# docs style; step 4 LSP docs = lane B after R3d), own design doc `docs/architecture/crux-doc.md`:
      - Source: `///` comments (spec §2), Markdown text + Javadoc-style tags: `@param`, `@returns`, `@fails`
        (per error case, like `@throws` / `<exception>`), `@panics`, `@example` (doc-tested), `@see`, `@since`,
        `@deprecated`; `{@link path::Item}` cross-links resolved by the compiler (broken link = error)
      - Checks: tag/param names match signature, missing docs on `pub` items = warning (std: error)
      - HTML site, offline, no JS framework: overview -> module pages -> type pages; member summary tables
        (fields, methods, interface impls) + detail sections; full signatures with linked types; index of all
        items; search; source links; `@target` availability badges
      - JSON output (versioned schema) feeds LSP hover / completion docs -> same text in editor and site
      - [x] Design doc `docs/architecture/crux-doc.md` (D307-D314, 8 steps)
      - [x] Steps 1-8 per crux-doc.md `## Steps` (1 done: `///` spans in AST + body/tag split; 2 done: `cruxc check --doc-check`; 3 done: E0705 links + `cruxc doc --format json`; 5 done: C++ Markdown `src/doc/markdown.cpp` + shared vectors; 6 done: HTML site `cruxc doc --format html`; 7 done: `crux doc` wrapper + `all.html` + search, `@example` doc-tests (`test_manual.py --doc-json`); 8 done: std doc errors E0700 / E0707 + ctest `doc-examples-std`; 4 done: LSP hover / signatureHelp via `src/doc/editor.cpp`, D286)
- [x] Phase end (branch `m-phase-end`, crux-doc.md notes `### Phase end`): gates G1 G8 G2 G7 G3, offline site
      check script, `--doc-check` off = 0 cost on build, security review of the doc parsers / renderer (D332)
- [x] AX agent aids (user 2026-11-23, `ax-agent-aids`, D-C250): `docs/agents/crux-for-agents.md` Rust / C / Zig
      -> Crux sheet (ctest `agents-doctest`), foreign-spelling diagnostic notes, `docs/std-index.md`
      (`scripts/gen_std_index.py`, ctest `std-index`), brief.md links + minimal-repro rule
- [ ] Sign-off: user reads tour + ownership chapters, writes a small program from the manual alone
- [ ] Sign-off `crux doc`: automated `ctest --test-dir build -R "doc-|manual"` green; manual: `cruxc doc
      examples/imports/main.cx --format html --out C:\repos\tmp\docsite --std-root examples/imports/std`, open
      `index.html` in a browser offline -> module / type / source links work, search box finds `String`
      (JS on), page readable with JS off (search box hidden)

## D Docs consolidation (user 2026-11-21; lane C after C batch 20)
Goal: lean, current docs. Move superseded files to `docs/archive/`; never delete them. One authority spec.
- [x] D1 Inventory + `docs/README.md` index: each .md classified as live / done-phase / superseded / spec layer;
      plan saved in `docs/architecture/docs-consolidation.md`; link checker ctest `doc-links` (D378-D384)
- [x] D2 Archive: `docs/original/`, `*_Agent_Update.md`, `Cairn_Code_Agent_Prompt.md`, done-phase plans
      (`fast-builds-p1b-plan.md`, `-p1c-plan.md`, ..), `HANDOFF.md` -> `docs/archive/`; fix every link to them
      (Module Syntax update stays to D3: spec layer, D379)
- [x] D3 Fold spec: `Crux_Language_Spec_v0.md` + all addenda / amendments -> one current spec; later text wins;
      conflicts -> D-calls (User review); originals -> `docs/archive/spec/`; ROADMAP / CLAUDE / manifests repointed
      (slice per spec part, < 1 h each)
      - [x] D3.1 base copy `docs/Crux_Language_Spec.md` + `scripts/spec_rules.py` rule map (ctest `doc-spec-rules`)
            + `archive/spec/rule-map-before.json`; folded six verified (0 unmapped), records -> `archive/spec/`
      - [x] D3.2 Syntax Addendum -> §5 Copy and move, §11 Interface conformance, §13 inline (D390-D391);
            matcher guards (vacuous rule, code word boundary, `superseded by` links; ctest `doc-spec-rules-selftest`)
      - [x] D3.3 C Interop -> §14 subsections (Supported C surface .. C interop diagnostics), §19 pointer, §20
            C items; Systems Hardware overrides marked Pending (D392); superseded links need exact heading
      - [x] D3.4 Systems Hardware §0-4 -> §1 tenet tags, §7 `never`, §13 built-in annotations + static asserts,
            §15 codegen control + raw memory, §16 freestanding, §17 debug info (D393); §20 grammar closed
            (`declaration`, C items, `raw_pointee` suffixes, optional `c_enum` comma)
      - [x] D3.5 Systems Hardware §5-8 -> §5 SIMD + numeric, §12 atomics + statics, §14 C variadic imports /
            dylib / COM / Objective-C, §15 layout control, §16 build conditions; §14 Pending markers resolved
            (D394); §20 every top-level item listed
      - [x] D3.6 Systems Hardware §9-10 -> §19 E08xx table, §18 format bumps + security points + mapping;
            SH1-SH36 -> Appendix A (D395); §20 grammar gaps closed (`wraps`, `thread_local`, generics, closures)
      - [ ] D3.7 repoint + archive sources + line refs -> `§n.k`
- [x] D4 Condense done-phase design docs to decisions + short notes; detail stays in git history / archive
      (`d-4-condense`: 6 docs -> `docs/archive/design/`, IMPLEMENTATION / PERFORMANCE pre-P1c history ->
      `docs/archive/history/`; 2969 -> 987 live lines; int128 + borrow-stopgap wait for R1d / sp8; D399 live spec unpinned)
- [ ] D5 Active-phase docs (borrow-sparse, debug-sanitizers, editor docs) condensed at their phase ends
- [ ] Check: link checker 0 dead links, `manual-doctest` green, no spec rule lost (diff of rule ids / section map)

## R4 Compiler foundations for library growth

Plan: `docs/architecture/r4-foundations.md` (D102-D119): R4a borrow engine + M2 (a1-a8) -> R4b surface (b1-b8)
-> R4c generics (c1-c8) -> R4d `&Interface` + closures + dogfood (d1-d6, 0.4.0). Rows below map to its steps.
R4 closed at d6 (0.4.0, Notes `### d6`). Open rows below are explicit carries: R4b b1 / b4 / b5 and c6 const
generic args (-> DF.4 / DF.5 and `docs/hardening-debt.md` "R4 end carries"), Rhift needs R4-2..R4-13 (own
steps before G1), hardening debt (-> HX1), sign-offs (user).

- [x] R4 step 0 (before any generics code; user 2026-11-18): design doc `docs/architecture/generics-borrowing.md`:
      default meaning of plain `T` (owned, maybe non-copyable, not `ref`, not `linear`; opt-in bounds `Copy`,
      `Linear`, later `ref`), closure + associated-type borrow rules (`from` defaults); guarantee "checked generic
      body -> no instantiation adds a borrow error or hole"; executable reference model of core borrow rules
      (differential vs compiler on generated programs); adversarial catalogue (Rust soundness bugs, Polonius
      cases); paper code first (std iterators, Map, sort, Rhift-style GPU API, Ptah-style handlers); restrictions
      liftable without breakage
      - [x] a1 doc (D120-D129); [x] a2 reference model + generator (ctest `borrow-model` / `borrow-model-slow`,
        unsound 0, D108, D140)
- [x] General generics (monomorphized structs/functions), needed by `ArrayList<T>`, `Map`, `Slice<T>` APIs
      - [x] R4c generics c1-c8 (0.3.23; Notes `### c1`..`### c8`; carry list `### c8` R4c carry)
      - [ ] Hardening debt (R4c phase end, FAST MODE): G4 Linux, G10 TSan, G5 IR snapshot, G6 lowering escapes,
        fuzz replay + libFuzzer runs, full G9 D43 budget rows (quiet host, vs cached R4a-end baseline) not run at
        c8 -> HX; recheck-instances green on Win Debug only
      - [ ] R4c sign-off (user): `crux run` a generic `Pair<T>` + `fn max<T: ops::Order>` + `impl ops::Add` on a
        user Vec type; confirm E0414 / E0413 read well in the editor (`Output = T` answered: D740, c7f);
        `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` on main passes
- [x] R4d `&Interface` + closures + dogfood (d1-d6, 0.4.0; `r4-foundations.md` `### R4d closures + dyn + dogfood`)
      - [x] d1 `&I` / `&mut I` fat refs + vtables, per-method object safety (D741 / D946, E0421; Notes `### d1`)
      - [x] d1b `&I` from type params / generic instances, vtable drop / size / align (D828) + slice 2 drop
        through the vtable slot (Notes `### d1b`; branches r4d-d1b, r5-3b-allocref)
      - [x] d2 non-capturing closures + `fn(A): R` pointers; d3 borrowing closures, Fn / FnMut bounds, `&Fn`
        (D746-D750, D754-D755; Notes `### d3 slice 1`-`7`)
      - [x] d4 move closures: `[move x]`, FnOnce bounds, `own Fn..` through `new fn`, consuming
        `own FnOnce` thunk, captured closures called in closures (D751-D753, D756; Notes `### d4 slice 1`-`4`)
      - [x] d5 dogfood: paper P1-P5 as `tests/r4_paper` run tests (ctest `r4-paper`, O0 + O2), 21 friction-log
        `R4d d5` entries, parser fix D757 (Notes `### d5`)
      - [x] d6 R4 end (0.4.0): c8 set, spec stage table, IMPLEMENTATION.md, fuzz seeds `tests/fuzz/r4`,
        nesting security test (Notes `### d6`); friction entries -> DF
      - [ ] Hardening debt (R4d end, FAST MODE): G4 Linux, G10 TSan, G5 / G6, libFuzzer runs over the new
        seeds, full G9 D43 rows -> HX1 (Notes `### d6`)
- [x] Remaining M2: optional matching, partial moves (R4a.6: `if let` on `&o` / `&mut o`, local partial
      moves; D146, D147), result obligations through owners/refs (R4a.7, D148-D150)
- [x] `ref struct` borrowed structs (spec §6, user 2026-11-18): one scope, `from self.field`, storage limits;
      before R5 collections/iterators. Design pass done: generics+operators + closures specified (§11); implement with R4 generics
      - [x] R4b b6: marker, borrowed fields, E0207 storage limits, one-scope loans, copyability (D744)
      - [x] R4b b7: `from self.field`, `&RefStruct`, spec `Tokens` example (over `Slice<u8>`; D745)
- [x] Expression bodies `=> expr` (spec §4, user 2026-11-18): named functions first (parser, formatter, LSP/editor
      grammars, `fails` + void cases, tests); closure `=>` bodies land with closure stage 1. No implicit block returns.
- [x] Error wrapping `name wraps E` (spec §8, user 2026-11-18; done `r4b-b3-wraps`, traces wait for error traces): enum variant with `cause: E`, one-step wrap in `try` /
      `return call()`; duplicate-wrap + chain rejection tests, traces, `match .v { cause }`; update fallible examples.
      Simplicity review: D-C210 (generic `wraps` sole variant, checked at declaration), D-C211 (any Result expr at
      `return` / `=>` / `try`)
- [ ] Destruction redesign (carry at R4 end: R4b b4 / b5 not built; `linear` -> DF.4, rest debt "R4 end carries")
      (spec §9, user 2026-11-18): `drop T { }` with owned `self` (fields may move out),
      field defaults (const), `errdefer`, `linear struct` must-finish types; replace `drop fn` (no compat).
      Simplicity review: D-C212 (errdefer args copyable only), D-C213 (no linear owned by a deferred action unless
      consumed by value; never by errdefer)
- [x] CFG worklist borrow/liveness (linear in loop nesting) + E0202/E0902 split (audit #4, #7). Absorbs old P1d
      borrow scaling (fast-builds.md "Step 1c"): sequential loops / many live borrows quadratic, nested loops with
      locals ~d^4, joins x live result positions (40 empty `while` over `L16` param 31 s Debug), just-under-floor
      result budget ~20 s Debug / 2 s Release per 1-2 KB, long `::` type path quadratic (400k segments 15-28 s);
      gate: each case linear-time test; remove the P1 stopgap bound if no longer needed
      - [x] a3 `borrow_cfg` + liveness worklist (`test_liveness_work_linear`, D141); [x] a4 loan worklist + CoW
        State (D142 superlinear shapes pinned + budget-bounded, D143); [x] a5 recalibrate (k 9 -> 7, F kept: D144)
        + E0202 / E0902 split (D109, D145); [x] a6 partial moves + optional matching (D146, D147); [x] a7 results through owners / refs
        (D148-D150); [x] a8 phase end (0.3.17; security review `docs/audits/2026-11-20-r4a-borrow-security.md`,
        libFuzzer borrow D151). Not linear yet: D142 shapes (nloops2 / nloops3 / chain / depth) pinned + bounded
        by the S2 budget (kept) -> R4a+; long `::` paths -> R4b b1
      - [ ] Hardening debt (R4a phase end): CoW leaf copy in `Locals::at` uncharged (bounded by the next join's
        charge; audit #4); `resolve_and_typecheck` quadratic on wide matches (32000 arms 5.8 s Debug; a4 Notes)
        and wide structs (field init / access by name: 16000 fields ~5 s Release; a8 Notes);
        borrower prune scans 8 n^2 units (budget-bounded, R4a+ sparse def-use); over-strict, recorded: `&mut self`
        reinstates the receiver's results (D149), a match through a reference parameter or a returned borrow does
        not discharge the caller's value (a7, a8 pins); E0902 sites left: results through multi-target refs,
        loop-carried reborrow identity, retained loans into owning temporaries, partial moves through refs / owners;
        model slow tier imprecise 51 / over-strict 48 (unsound 0); one unexplained TSan stack-overflow on the
        frontend thread in `test_large_aggregate_values` under 8 parallel workers (G10 run 1; a8 Notes), alone
        and on the re-run it passes
      - [ ] R4a sign-off (user): `crux check` + `crux run` a small program using partial moves (`move s.f`, then
        reinitialise), `if let v = &o`, and a `Result` field matched through `&B` / `own B`; confirm each rejection
        reads well in the editor (E0202 may-conflict note, E0206 partial move, E0301 through an owner, E0902
        multi-target); `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` on main passes
- [ ] R4a+ sparse borrow engine (`docs/architecture/borrow-sparse.md`, D171-D180, right after R4a): every D106 shape
      linear, verdicts equal to the a4 engine
      - [x] sp1 harness (log hook, `borrow_shapes` / `borrow_diff` / `borrow_bench`; Notes `### sp1`); [x] sp2 interning (Notes `### sp2`, D154);
        [x] sp3 loop forest + versions + liveness (Notes `### sp3`, D155); [x] sp4 seam (`borrow_view.hpp`, Notes `### sp4`, D156);
        [x] sp5 sparse shadow (slice 3 regions done D159; slice 4 = slice 3 nits + collapse finding; slice 5 = docs only: static versions / nloops3 missed (14.65, cause in Notes) + may-defs not built -> own short slice, debt lines; slice 6 = Steensgaard may-defs D174 built + crosschecked; all slices done, nloops3 14.65 stays debt for sp6); [ ] sp6 switch (region-dense sp6a-k; [x] sp6a RefSet; [x] sp6b oracle env + borrow_diff --oracle; [x] sp6c 2 phases + dense replay on reject D182; [x] gate fix G8 tidy + G3 nested-loops cap D181; [x] sp6d slice 1 review carry; [x] sp6d2 A set + canonical exit points D400; [x] sp6d3 seam + A guard / dense rerun D401-D402; [x] sp6d4 index-only prune + D403 (slice 1; chain units +3-5% miss -> slice 2); [x] sp6d4 slice 2 (stale holder re-drop fix D404, chain == old prune); [x] sp6d5 exit memo D405 (breaks 4n/n 4.02); [x] sp6d6 not needed; [x] sp6e1 Regions table out of Shadow (slices e1-e5 in Notes, D406); [x] sp6e2 RefSet handle (D407 fixed-loans memo; chain units +3-6% logged); [~] sp6e3 slice 1 keyed joins + D408 memo (chain 8n x16 drop; depth / nloops3 regress -> slice 3); [x] sp6e3 slice 2 green: D409 budget expected class + chain 1920, D410 oracle-first crosscheck (sp6e5 crosscheck part); [x] sp6e3 slice 3 perf (n-ary joins, SCC memo D411; depth / nloops3 met, chain 4n/n 4.57 -> sp6e4); [x] sp6e4 Held/value D165 + D412 nits (D413; chain 4n/n 4.17, depth 3.88); [x] sp6f slice 1 H query + explicit replay D414 (units unchanged); [x] sp6f slice 2 escape summaries + store / match / defer / return checks + sp6e5 stale sample D415 (8n units <= +0.9%); [x] sp6g slice 1 C query + H == C hook (CROSSCHECK only, units unchanged); [x] sp6g slice 2 direct-parent edges + charged C + close C (reborrows 8n 429556 C-only, dovetail sp6g3); [x] sp6g slice 2b region -> holders index (D416; chain / depth / nloops3 units unchanged, reborrows +56% -> sp6g3; close C FAULT=close unit); [x] sp6g slice 3 soundness carry (D417: CLOSE_CHECK sibling-scope false alarm fixed, slow hard 0; holder index FAULT=note_<site>); [x] sp6g slice 3b dovetail + permits hook + bench (D418; nloops2 4n/n 4.34, reborrows 4.02); [x] sp6h static-defs CSR + every-step hook + sp6g3b carry (D419; memo undo journal, units unchanged); [x] sp6i slice 1 sp6h carry (D420; tables test vs own pools, undo replay non-allocating, units unchanged); [x] sp6i slice 2 forest + owners + anticipated phis + guard (D421-D423; nloops3 4n/n 11.38 -> 3.91); [x] sp6j slice 1 flip: sparse default, DENSE=1 oracle, fuzz borrowdiff 600000 runs 0 (D424-D425); [x] sp6j slice 2 deletion: Shadow / sparse-work / SPARSE env / copy hints gone, dense = D176 oracle (D426); [x] sp6k gates + D427 static-text views (D428: nloops2 / chain / nloops3 keep growth pins -> sp7)); [~] sp7 meter + budget + perf ([x] slice 1: D429 static root keyed on literal origin + D428 cause found; [x] slice 2 carry D430; [x] slice 3 nit + per-site meter D440 (D441 k open); [x] slice 3b sp7e carry (Linux perf gate +20, permits_of CROSSCHECK) + nloops3 linear gate D444; [x] slice 3c permit_fold fault + k 7 -> 32 (D445, F kept) / fixtures D446 / 580 pin D447 / pools n log n gate D448 (A/B -> sp8 quiet window); [x] slice 4 S1 D431 dovetail clamp (nloops2 4n/n 4.07, repoint linear -> D433 seam not needed); [x] slice 4b D432 region fold (chain 4n/n 4.87 -> 3.84; repoint pinned; pools n log n D443)); [x] sp8 phase end (`r4ap-sp8`: D449 8e6 budget ceiling, security review `docs/audits/2026-11-21-r4ap-security.md`, D450 hooks env-only, 0.3.22; D451 A/B vs base missed: borrow ms Debug 1.63x / 1.49x -> perf carry below; gates in Notes `### sp8`)
      - [~] R4a+ perf carry (D451; lane A, before R4c c2): Release A/B vs a Release base (2291c06), then D177 fallback (loop-free bodies
        dense) or per-body setup cost until gen 10k / 100k borrow ms + peak commit <= 1.05x. [x] slice 1 (`r4ap-perf`): Release
        A/B 1.95x / 1.90x measured + profiled, D452 small-body dense fallback -> Release 1.47x / 1.37x, Debug 1.14x / 1.00x
        (Notes `### R4a+ perf carry`); [ ] slice 2: per-body setup (10k gap ~6 ms: liveness build +3.6, checker tables
        ctor / dtor +1.4, dense forward +1.0) or lead / user accepts the residual (D453)
      - [ ] R4a+ sign-off (pending, user). Automated (phase end): `pwsh -NoProfile -File scripts/gates.ps1 -Gates
        G1,G8,G2,G7,G3`, `scripts/phase_end.ps1 -Baseline 0.3.13 -Only A1,A2`, `python -I scripts/borrow_calibrate.py
        --cruxc build/cruxc.exe --work C:\repos\tmp\cal --large 1048576` (every refusal <= 10 s). Manual: open
        `examples/*.cx` + a `gen_project.py --size 10k` project in Zed / VS Code: borrow diagnostics as before, no
        lag on save; paste `tests/borrow_shapes.py` live borrowers(3000) into a file: E0002 names `g`, suggests
        `--borrow-work-scale 0`, editor stays responsive
- [ ] Reject private types in `pub` interfaces (audit #10, spec clarified); iterative operator chains (#12)
      (carry at R4 end: R4b b1 not built -> debt "R4 end carries")
- [x] Operator interfaces (R4c c7; §11 table + amendment §5 rule 10: `BitAnd` `BitOr` `BitXor` `Shl` `Shr` `BitNot`), with
      generics; tests per operator incl. trap behaviour
- [ ] `unsafe` boundary + raw pointers -> H2 (amendment §3), right after R4
- [x] Rhift need R4-1: receiver-less interface functions, called through a type param (`B.create_buffer(..)`) (rhift-design.md §7) **G1 gate** — user-approved D946 / D947 (`r4-rhift-spec-notes.md`), done in 3 slices (notes `### R4-1 slice 1`, `### R4-1 slices 2-3`)
- [x] Rhift need R4-2 (done r4-rn, D1013, r4-foundations.md `### Rhift R4 needs`): bounds on associated types (`type Device: RawDevice;`) (rhift-design.md §7)
- [x] Rhift need R4-3: phantom / unused type parameters (zero size, variance-free; `Pipeline<Bind, Push, Vert>`) (rhift-design.md §7) **G1 gate** — `r4-34`: already worked, pinned by tests + spec 11 / manual ch4, D-C318 (`r4-rhift-spec-notes.md` `## R4-3`)
- [x] Rhift need R4-4: destructure-consume of a linear value in its defining module (`let CommandList { raw, .. } = move cl;`) (rhift-design.md §7) **G1 gate** — done `df-4a` (destructuring `let`, `r4-rhift-spec-notes.md` `## R4-4`, D-C323..D-C325)
- [x] Rhift need R4-5: containers of `ref` values in an arena (`ArenaList<ref T>`: borrowing closures stored until `execute`) (rhift-design.md §7) G2 gate (frame graph) — slice 1 done `r4-5` (D1018-D1021: std `ArenaList` new / push / pop_front, sealed push store on a local list; `r4-rhift-spec-notes.md` `## R4-5`); slice 2 done `r4-5b` (D1022-D1025: container store through `&mut self`, `Graph.pass` in a user module); slice 3 done `r4-5c` (D1031-D1035: `Arena.create<ref T>` carried loans, fresh places beside graph loans, `ArenaList.get` views, frame-graph test `test_arena_frame_graph`; `iter` deferred = debt row; `### 9` implementation notes)
- [x] Rhift need R4-10 (done r4-rn, D1010; Plain = D575, Copy reason added): `Plain` / `Copy` as generic bounds (`fn Mapping.write<T: Plain>`) (rhift-design.md §7)
- [x] Rhift need R4-11 (done r4-rn, D1011-D1012; scalar consts only, debt row): associated constants in interfaces (`const LAYOUT: LayoutDesc;`) (rhift-design.md §7)
- [x] Rhift need R4-12 (proposal done `pf1-b`, r4-rhift-spec-notes.md `## R4-12`, D1040-D1043; parked behind L-7): compile-time field iteration (`fields_of<T>()` in `const fn`; proposal only, Rhift default needs none) (rhift-design.md §7)
- [x] Rhift need R4-13 (done r4-13a: 4 slices, `r4-rhift-spec-notes.md` `## R4-13` 7, D-C326..D-C328; tree-sitter = debt): `ref enum` (payloads borrow or hold a `ref struct`; linear if any payload is linear) (rhift-design.md §7) **G1 gate** — user-approved D948 (`r4-rhift-spec-notes.md`), ~4 slices after R4b b5-b7
- [x] Rhift need R4-14: multi-source returned borrows `from a, b` (`core.map(&mut buf)`, U9) (rhift-design.md §7) **G1 gate** — user-approved D949 (`r4-rhift-spec-notes.md`), ~3 slices, buildable now (done: s1 `r4-14-multi-from`, s2 `r4-14b-multi-from`, s3 `r4-14c-multi-from` LSP / capability / requirement `from` validation, D-C246-D-C248; notes `### R4-14 slice 1..3`)
- [x] StringView to std source (lead proposal 2026-11-22; slice 1 done D776: StringView carries loans, D557 transient E0902 + D558 E0901 + D429/D430 literal_views gone; slice 2a done D778: starts_with / ends_with / find / split are sealed std methods; D779 E0102 hint `import std::string;` (sv-std2b); slice 2b: D780 lead call = leaf `std::string::view` + lang item + auto-load, typo-method E0102 fix (sv-std2c); slice 2c core done (sv-std2d, D781 field `data`, D782 std names unqualified in package builds): leaf `std::string::view` `@runtime::lang_item` `ref struct`, hidden-import auto-load, generic ref struct loans / layout, `bytes` / `byte_len` std methods, dogfood-fixes.md "Slice 2c core done"; slice 3 done (sv-std3): review nits, LSP hover / definition from source D783, std::slice import hint D784, survivor audit = all lang-item hook, dogfood-fixes.md "Slice 3 done"): `ref struct StringView { bytes: Slice<u8> }` + methods in `stdlib/std/string.cx`; compiler keeps only a lang-item hook (literal type + UTF-8 invariant constructor). Drops the D555-D558 special cases (~55 compiler sites) in favour of general ref struct loan rules; LSP go-to-definition reaches real source. Deps: R4b b5-b7 ref struct + R4-13 (D948). Check: string literal / `utf8::view` tests unchanged, D555-D558 rejection tests pass via generic rules, no new compiler mention of the name outside the hook. Unblocks S1.9b slice 3 (D-C285: `string::split` iterator, fmt-cx `StringView` text; friction log 2026-11-24 "StringView carries no loans") and DF.3b `&mut StringView` (= `&mut R` of a ref struct, D557 / D558 E0901 until then)
- Rhift G1 gate needs (P, already planned): R4-7 (rhift-design.md §7)

## IS1 Interface syntax revert (user 2026-11-22; in R4) — design: `docs/architecture/interface-syntax-revert.md` (D700-D709)
Lane A (compiler):
- [x] A0 spec §11 + grammar to `struct T impl I`, `T impl I;`, `type T.Name`, `fn T.I<A>.m`; c5 slice 7 debt (done is1-a0-spec)
- [x] A1 AST + parser (lists, statements, dotted assoc defs, receiver paths; E0411 gate on new nodes) (done is1-a1-parser)
- [x] A2 checker list form, assoc defs, `Self` in every `fn T.m`, `check_conformances`, `crux-deep-4`, E0411 retired (done is1-a2-checker, D711-D714)
- [x] A3 statements (primitives, foreign types, D700 placement, D569 import rule, link names) (done is1-a3-stmts, D715-D716; generic instance targets -> debt)
- [x] A4 fixture migration (test_compiler, syntax cases, manual ch13 / ch04) (done is1-a4-fixtures, D717-D718; rows 847 / 850 / 851 open)
- [x] A5 remove `impl` block -> E0701 (slice 1 done is1-a5-remove-impl, D723: parser E0701 + balanced skip, fixtures flipped, manual + syntax case, a6c review + `Wrap<T> impl Tag<T>` fixes; slice 2 done is1-a5b-delete-impl, D724: StatementRecord, legacy impl machinery + parser Self subst deleted, crux-deep-6)
- [x] A6 qualified members `fn Vec3.Mul<f32>.mul` + E0416 ambiguous call (slice 1 done is1-a6-qualified, D719: declare / check / link + E0416 + bad qualifier; slice 2 done is1-a6b-qualified, D720: enum qualified, bound dispatch via conformance_methods, qualified call syntax, cascade, interface text crux-deep-5; slice 3 done is1-a6c-qualified, D721-D722: statement-target qualifiers, statement bound dispatch via conformance_methods, `Holder<i32>.I.m` calls, `Self.Name` from qualified defs + E0416; left: D720 / D721 alias spellings (HX debt), operator dispatch (c7))
- [x] A7 leftovers (slice 1 done is1-a7-leftovers, D725: `Holder<u8> impl I;` -> E0102, compound generic assoc `type Holder.Item = Pair<T>` per instance, foreign qualified ambiguous call E0416, a5b nits; slice 2 done is1-a7b-aliases, D726: a7 review rows (list-form D725 hint), D720 / D721 alias spellings via spelling_key)
- [x] A8 (done is1-a8-spelling, D727): a7b review rows (caller's interface shadows the owner's reading of a qualifier, E0416 across modules, spelling_key leaf names); one spelling for generic owner members: `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` -> E0419 + LSP fix dropping `<..>`
- [x] Phase end (done is1-phase-end): a8 review nits (E0419 alias owner + spacing), security review of parser
      recovery (quadratic statement-head rescan fixed: memoized groups / paths, 1 MB per form linear), IS1 fuzz seeds,
      first_diag_parity vs pre-IS1 (diffs = interface cases only), gates G1 G8 G2 G7 G3
- [ ] Sign-off (IS1): automated (Windows) `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` and
      `python tests/test_compiler.py build/cruxc.exe build/test-work -k is1 -k interface` green.
      Manual (Zed + VS Code, each): open a file with `struct Holder<T> impl Get<i32>, Score { .. }`, a statement
      `u32 impl Score;`, assoc `type Holder.Get<i32>.Out = T;` and qualified members `fn Holder.Get<i32>.get` /
      `fn u32.Score.score`; check highlight (lists, `impl`, qualifier args), outline (members under their type),
      hover on interface / qualified member / assoc type, go-to-def from a qualified call `Holder.Get<i32>.get(&h, 1)`
      and from a list item to its interface, rename of an interface method (requirement + every `fn T.m` +
      qualified sites); legacy `impl I for S { }` shows E0701; `fn Holder<T>.Get<i32>.get` shows E0419 + quick fix.
Lane C (tooling):
- [x] C1 grammars (tree-sitter, Zed, VS Code) (done is1-c12-tools)
- [x] C2 formatters (formatter.cpp, fmt-cx) (done is1-c12-tools)
- [x] C3 LSP (go-to-impl, hover, completion on new forms) (done is1-c3-lsp)
- [x] C3b review fixes + lane C legacy `impl` fixtures migrated, flips marked (done is1-c3b-fixtures)
- [x] C4 drop impl_declaration (tree-sitter, Zed, VS Code, fmt-cx; `is1-c4-grammar`)
- [x] C4 slice 2: manual ch04 Interfaces + ch13 prose + IMPLEMENTATION.md + `crux capabilities` (done is1-c4b-docs)
- [x] Lane C tooling debt batch 7: is1-c4b nits (E0412 statement stub, TextMate unclosed hole D-C116), capabilities generics, `////` hover + astral char pins (done c-debt-batch7)
- [x] Lane C tooling debt batch 8: batch7 nits (E0412 stub after code on its line, `a::B` path stub), Docs huge `///` line bound, check_cpp.py all-failures test, inlay cap + multibyte pins (done c-debt-batch8)
- [x] Lane C tooling debt batch 9: i128 / u128 type completion, StringView type-name hover, code action roots / range / 20-cap pins, auto-import 50 cap, method call hierarchy + astral pins, wrapping operators over LSP, 5 stale rows ticked (done c-debt-batch9)
- [x] Lane C tooling debt batch 10: batch9 nits (StringView alias-name hover, hierarchy test, dup rows), `std::string::StringView` path hover, type-slot auto-import + hierarchy 1000 cap pins, `new mod::T` hover spelling (done c-debt-batch10)
- [x] Lane C tooling debt batch 11: batch10 nits (full StringView path needs std.string import, E0110 comment, alias walk-back `{`), `let p: Po;` type-slot completion, std::memory completion pins (done c-debt-batch11)
- [x] Lane C tooling debt batch 12: ge-0 nits (warnings-only natural.cx = promote, `## Parked` blank line), VS Code multi-line `offset_of` field path (done c-debt-batch12)

## H2 Raw memory + unsafe (right after R4) — design: `docs/architecture/raw-memory.md`, spec: amendment §0 + §3

- [x] H2.0 [O] Design doc: provenance lowering (`with_addr` -> GEP, expose -> ptrtoint), attribute audit vs
      IMPLEMENTATION.md:100 (decision 3), unsafe-checks list, adversarial catalogue A1-A26, Rhift H2-1..H2-5
      answered (D572-D587). Check: doc reviewed (user review of [L] Calls pending)
- [x] H2.1 [O] General `unsafe fn` / `unsafe {}`, `T*` / `const T*` / `T*?`, `&raw [mut]`, `*p` places, `never`
      (E0815), E0830 / E0836. Slices (raw-memory.md Steps): a types (done `h2-1a-ptr`, D588-D592), b `&raw` + captures audit (done `h2-1b-raw`, D595-D596), c `*p` + general
      unsafe (done `h2-1c-deref`, D597), d `never` (done `h2-1d-never`, D598-D599). Check: rejection test per op outside `unsafe`; never-reachability tests
- [x] H2.2 [O] Pointer methods (add / offset / wrapping / diff / addr / with_addr / expose, read / write, unaligned,
      volatile, copy, set_bytes, drop_in_place) + raw views (D573-D574). Slices: a arithmetic + provenance ([x] slice 1 `h2-2a-arith` pointer methods, D653-D654; [x] slice 2 `memory::with_exposed_provenance` / `without_provenance` `h2-2b-access`), b access ([x] slice 1 `h2-2b-access` scalar read / write / unaligned / volatile, drop_in_place, forget, copy family, D655-D658; [x] slice 2 `h2-2b2-agg` aggregate / owner access, A16 count, A15 / A17 ASan, D663-D664),
      c `from_raw_parts` + pNext fake ([x] `h2-2c-views` views + `as_ptr` + anchors + `&*p` / `&raw (*p).f` + pNext fake + forget Linear fix, D659-D662). Check: IR shape (`inbounds` only on add / sub / offset, `volatile`,
      `align 1`); O0 + O2 vs C twin; objdump: volatile accesses not merged
- [x] H2.3 [O] `size_of` / `align_of` / `offset_of`, `static_assert` (E0835), `Plain` (+ `T: Plain` bound D575),
      `bitcast` / `transmute` / `bytes_of` / `zeroed` / `read_from`, `Uninit<T>`. Slices: a layout queries (a1 done `h2-3a-layout`: size_of / align_of /
      static_assert; a2 done `h2-3a2-offset`: offset_of / E0834 / const + body array lengths + *p borrow soundness + one layout source, D667-D671), b Plain +
      byte ops (done `h2-3b-plain`: Plain inference + `T: Plain` + bitcast / transmute / bytes_of[_mut] / zeroed / read_from, E0831 / E0832, D672-D677), c Uninit (done `h2-3c-uninit`: `memory::Uninit<T>` new / write / as_ptr / as_mut_ptr / assume_init, T[N] placement, no drop, Linear write E0830, D678-D680). Check: values = clang `sizeof` / `offsetof` twins on all 6 profiles (analysis) + Win /
      Linux runs; E0831-E0834 tests
- [x] H2.4 [O] Unsafe checks (P0008): alignment, address overflow, overlap, zero address (+ D587); dev on, release
      opt-in. Slices: a flag + alignment + zero ([x] `h2-4a-checks`: `--unsafe-checks`, P0008 alignment / zero address, cache key, A1 / A14, D681-D684), b overflow + overlap + slice length ([x] `h2-4b-checks`: address overflow on add / sub / offset, copy_nonoverlapping overlap, from_raw_parts null + slice length, A2 / A13 / A24, D685-D686). Check: each check fires O0 +
      O2; release IR has none; fail-on-old shown
- [x] H2.5 [S] R2 retype primitive moved onto general unsafe; formatter + grammars; manual chapter "Unsafe and raw
      memory" (doc-tested). Check: manual-doctest + R2 utf8 tests green (done `h2-5-unsafe-doc`, D687: retype +
      ch. 14; formatter / grammars = lane C)
- [x] H2.6 [O] Phase end: security review (unsafe boundary) + reviewer high + gates (done `h2-6-phase-end`, D688:
      seed E0401 -> E0830 amendment, copy / fill byte-count check, `test_unsafe_boundary_review`; raw-memory.md
      `### H2.6`)
- [x] H2.6c G8 sweep across lanes (push blocker) + `check_cpp.py` lists every failing file (done `h2-6c-g8`;
      raw-memory.md `### H2.6c`)
- [x] H2.6d G3 red: sanitize_address on generic drop glue (TextSink vs LLVM sink) + NOLINT nit + phase-end
      gates on tip (done `h2-6d-g3`, D689; raw-memory.md `### H2.6d`)
- [x] H2.3 leftovers: cross-module late const chain, Plain default for tuple / Simd / f16 / bf16 / distinct,
      sink-check wider / inbounds null GEP fold (done `h2-3b-leftovers`, D690-D691; raw-memory.md
      `### H2.3b leftovers`)
- [ ] Sign-off (H2): automated (Windows) `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7,G3` and
      `python tests/test_compiler.py build/cruxc.exe build/test-work -k unsafe -k raw_memory -k supplied_seed
      -k plain -k uninit -k layout` green; Linux (WSL) `scripts/build-linux.sh` green (debt row: not run at H2.6).
      Manual: read manual ch. 14 (`docs/manual/14-unsafe-raw-memory.md`); write a program that reads / writes
      through `&raw mut`, walks an array with `p.add(i)`, views it with `Slice.from_raw_parts`, `bitcast`s a
      `u32` to a 4-byte Plain struct and fills an `Uninit<u32[4]>`; `crux run` it O0 + `--release`. Then: a `*p`
      outside `unsafe` -> E0830; a `u32` read at an odd address
      (`memory::with_exposed_provenance<u32>(p.expose_provenance() + 1)`) O0 -> P0008 alignment, `--release`
      -> no check, `--release --unsafe-checks=on` -> P0008; `bitcast<bool>` -> E0832
- [x] Rhift need H2-4: slice from raw parts (`unsafe Slice.from_raw(ptr, len)` / `SliceMut`, alignment + bounds obligations) (rhift-design.md §7) **G1 gate** — raw-memory.md D573 / D574 (anchor-scoped view), slice H2.2c, checks H2.4b (done g1-rows-b: ctest c-foreign-twins mapped-memory view, D894)
- [x] Rhift need H2-5: provenance of foreign pointers returned by `extern C` (mapped memory, proc addresses) (rhift-design.md §7) **G1 gate** — raw-memory.md D572 (foreign provenance, no expose needed); C-twin test in R6a M3 (D578) (done g1-rows-b: c-foreign-twins proc addresses Win + Linux, O2, D895)
- Rhift G1 gate needs (P, already planned): H2-1, H2-2, H2-3 (rhift-design.md §7) — raw-memory.md D576 (H2.2c), D577 (H2.3c), H2.3b + `T: Plain` bound D575 (R4-10)

## H3 Layout control (after H2) — design: `docs/architecture/layout-control.md`, spec: amendment §0 annotations + §6

- [x] H3.0 [O] Design doc (`h3-0-doc`): annotation registry (generalize `src/parser.cpp:573`, E0801-E0803,
      `capabilities`), one layout engine `src/layout.*`, clang `_Static_assert` + `-fdump-record-layouts` oracle on
      6 profiles, GPU mapping, catalogue L1-L32, Rhift H3-1..H3-4 + R-G7 answered (D-C51-D-C64). Check: doc
      reviewed (user review of [L] Calls pending)
- [x] H3.1 [O] Annotation framework + `@layout::align` (struct / field / static), `distinct` = repr ABI.
      Slices (layout-control.md Steps): a registry + E0801-E0803, b engine + `c struct` decls (D-C57) + align,
      c `distinct` (D-C63). Check: oracle vs `_Alignas` twins, 6 profiles; E0801-E0803 tests
      [x] a `h3-1a-registry`: registry + parse + E0801-E0803 + `capabilities` rows, literal args (D692-D694);
      const-expr args + interface-hash fold moved to b (layout-control.md `### H3.1a`); layout rows refused
      E0901 until their engine lands (D695).
      [x] b1 `h3-1b-engine`: `src/layout.*` + struct `@layout::align` (trailing marker, D697), queries, E0843,
      directives in interface hash + L30, `_Alignas` twins 6 profiles (layout-control.md `### H3.1b`, D696).
      [x] b2 `h3-1b2-cstruct`: field align (marker before field, D698), `c struct` decls + E0609 rules
      (D699), C twins 6 profiles, L30 private field (layout-control.md `### H3.1b slice 2`).
      [x] b3 `h3-1b3-cunion`: `c union` decls + unsafe member access (E0612), const-name directive args
      (D692), `--emit-layout` (D701-D704, layout-control.md `### H3.1b slice 3`).
      [x] c `h3-1c-distinct`: `distinct D: T` = T in the IR, `from_repr` / `repr`, `==` / `!=` only, Copy T
      (D705-D707, layout-control.md `### H3.1c`); C twins wait for `extern C` (hardening-debt.md H3.1c).
- [x] H3.2 [O] `@layout::packed[(N)]` native + `c struct`, by-value unaligned access, E0833.
      Slices: a native + E0833, b `c struct` + C by value (after `extern C`).
      [x] a `h3-2a-packed`: engine cap, stand-in lowering + unaligned `align N` access, E0833 (borrow,
      receiver, nested, cleanup), L9-L12 O0 + O2 (D708-D709, layout-control.md `### H3.2a`).
      [x] b `h3-2b-cpacked`: `c struct` clang pack rule per profile incl. L13, 9 twins x 6 profiles,
      E0833 per target, host run O0 + O2 (layout-control.md `### H3.2b`); L14 by-value C round trip
      = hardening-debt.md H3.2b row (no `extern C` yet).
      Check: oracle vs `packed` / `#pragma pack` twins; C round trip Win + Linux; rejection tests
- [x] H3.3 [O] Bitfields `@layout::bits(W)` (`c struct` = target C rule, MSVC + Itanium), P0004 writes, E0842.
      Slices: a engine + access + codes, b native + Vulkan / page-table twins.
      - [x] H3.3a slice 1: engine Itanium + MSVC, queries, E0842 / E0834, clang dump oracle 6 profiles (`h3-3a-bits`)
      - [x] H3.3a slice 2: read / write lowering, initializers, E0833, P0004 (L18, L19) (`h3-3a2-bits`). First commit: BUG fix
        bitfield debug info (DebugType::Member bit_size + DWARF DW_AT_bit_size / data_bit_offset, CodeView LF_BITFIELD)
      - [x] H3.3b: native struct bitfields (D-C58), packed records (D814), PageEntry + VkAccelerationStructureInstanceKHR
        twins 6 profiles + host byte image O0 / O2 (`h3-3b-native-bits`)
      Check: C twin read / write both directions, Win + Linux = hardening-debt.md H3.3b rows (no `extern C` yet)
- [ ] H3.4 [O] `@layout::gpu(...)` checker (std140, std430, scalar, hlsl_cbuffer), E0841. Slices: a GLSL rules +
      slangc / spirv-reflect fixtures [x] (`h3-4a-gpu`, D815), b hlsl_cbuffer + dxc fixtures + Simd / f16 rows + Rhift generated module.
      Check: Vulkan spec offset / stride cases + DXC cbuffer reflection fixtures (generated offline, committed)
- [ ] H3.5 [S] Interface hash includes layout directives; formatter + grammars + LSP; manual chapter "Layout".
      Check: interface-change cache test; manual-doctest
- [ ] H3.6 [O] Phase end: reviewer high (ABI) + gates
- [x] Rhift need H3-2: GPU layout of `Simd` / `f16` / `bf16` fields (`@layout::gpu` rejects CPU / GPU layout mismatch) (rhift-design.md §7) **G1 gate** — answered D-C60 / D-C62: rows in H3.4b, tests when H7 lands `Simd` / `f16`; owner step H7.3g (simd.md)
- Rhift G1 gate needs (P, already planned): H3-1, H3-4 (rhift-design.md §7)

## H4 Atomics + memory model + statics (user 2026-11-23: H4.0 + H4.1 before G1, H4.2-H4.3 lanes B / C now; after H3; before P2, R8, G; R5 needs only H4.1 `InteriorMut<T>` for `Shared<T>` mutation, rest parallel to R5, user 2026-11-22) — design: `docs/architecture/memory-model.md` (spec §12 gate), spec: amendment §7

- [x] H4.0 [O] Memory-model gate doc (spec §12 Memory model gate): C11 / C++20 model via LLVM, orderings, mixed-size,
      C `_Atomic` interop, ISR / signal use, lock-free table per profile, litmus plan
- [x] H4.1 [O] `InteriorMut<T>`, `Share` / `Transfer` inference + `unsafe impl` (E0863); no `readonly` / `noalias`
      through InteriorMut. Check: IR scan test; rejection tests. InteriorMut core landed in GE.1b (trait +
      param gating + IR scan); H4.1 keeps Share / Transfer + Cell-not-Share rejection test (slice 1 done:
      inference, bounds, list-form `impl unsafe` + `///`, D856)
- [x] H4.1b [O] Conditional marker statement `Mutex<T: Transfer> impl unsafe Share;` (D-H4.2) + std opt-ins
      (`ArrayList<T>` -> `String` / `OsString` / `Path` / `DirEntry` follow) + generic-body instances over
      parameters (`Wrap<T>` with `T: Share`). memory-model.md `### H4.1 implementation notes` Left
- [x] H4.2 [O] `Atomic<T>` ops + `_explicit` orders + `fence` / `compiler_fence`, E0860 / E0861. Check: IR per
      op x order; x86-64 asm spot checks (`lock xadd`, xchg store, full fence) (slice 1, D857)
- [x] H4.2b [O] H4.2 slice 2: aarch64 IR + object (`ldar` / `stlr`), C `_Atomic` twin, `T*?` atomics,
      `is_lock_free` / `get_mut`, LSP detail, debugger test. memory-model.md `## H4.2 implementation notes`
      (slice 1: aarch64 object check, get_mut / is_lock_free D865, T*? E0860 D866, LSP; slice 2: LSP per-T
      ops, ctest c-atomic-twins, bare `fence` import D867, lldb atomics)
- [x] H4.2c [O] `T*?` null-niche storage layout (one word, as at the C boundary) -> `Atomic<T*?>` (D866;
      friction-log 2026-11-24). **G1 gate** (hx1-hardening.md call 1: Vulkan `pNext` / NULL callback fields,
      debt L412 + L525; done early by lane B, D889 / D890). Check: `size_of<T*?>() == 8`, layout probe vs clang, atomic ops on `T*?`
- [x] H4.3 [O] `static` items (spec §4): const init, Share check (E0862), `@layout::align`, per-CGU emission.
      Check: multi-module statics; no `.init_array` / `.CRT$XC*` entries; P1c cache tests
- [x] H4.4 [O] Litmus suite (MP, SB, LB, IRIW, CoRR) on real threads via a C-twin thread harness, Win + Linux;
      aarch64 rows open until an ARM host runs them. Check: forbidden outcomes 0 in 10^6 runs (ctest `litmus`,
      SB rel / acq control, <= 10 s per test + stop file D886; memory-model.md `## H4.4 / H4.5 implementation notes`)
- [x] H4.5 [S] CI:23 / CI:83 C atomics import note, R8 pointer, manual chapter "Atomics and statics"
      (manual 22; bind-c `_Atomic` mapping = debt row, D887)
- [x] H4.6 [O] Phase end: reviewer high (memory model = soundness) + gates G1 G8 G2 G7, Linux threading
      by hand, h4-4 nits, D888 (memory-model.md `## H4.6 phase end`); H4.2c stays open
  - [ ] H4 sign-off (pending, user):
    - Automated (Win): `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G8,G2,G7`; Linux:
      `pwsh -NoProfile -File scripts/gates.ps1 -MirrorOnly`, then in WSL `bash <mirror>/scripts/build-linux.sh`
      + `CRUX_INTERNAL_RECHECK_INSTANCES=1 ctest --test-dir <mirror>/build-linux -R "litmus|sanitize-thread|c-atomic-twins"`
    - Manual: read manual 22 "Atomics and statics"; write a small program with a `static` `Atomic<u64>`
      counter bumped by 4 `thread::scope` workers (`fetch_add`), print the total; `crux build --release`
      and run (Win + WSL); on Linux rebuild with `--sanitize=thread`: no ThreadSanitizer report
    - Manual: put a `Cell<i32>` in a `static` -> E0862 (not Share); share a struct holding a raw pointer
      across `thread::scope` without `impl unsafe Share` -> E0863 / Share error with a fix hint

## H5 Conditions + build configuration (after H4) — design: `docs/architecture/build-config.md`, spec: amendment §8.1 + §1 rule 2

Doc saved 2026-11-23 (planner): steps H5.0-H5.5 + new H5.4b gated variants / arms (Rhift H5-2); H5.0 left = spec §16
edits + TARGETS.md table. Needs only H4.3 statics. D-H5.1..12 in doc.

- [x] H5.0 [O] Design doc: grammar, evaluation in `select_target` (`src/target.cpp:103-115`), predicate values
      (`src/target.cpp:90-101`), project-tool feature resolution, lock + cache bumps, LSP inactive spans
- [x] H5.1 [O] `@target::any/all/not` + `abi` / `env` / `endian` / `pointer_width` + new `os` / `arch` / `family`
      values. Check: target-validation fixtures per profile (TARGETS.md "Lightweight selector validation")
- [x] H5.2 [O] Profile `cpu` / `features` keys (replace hard-coded `src/codegen/emit.cpp:65-66`), `@target::feature`.
      Check: IR `target-cpu` / `target-features`; avx2 branch selected with `cpu = "x86-64-v3"`; cache key test
      (done sa-8, D-C308: `--cpu` / `--target-feature`, root `[target.*] cpu` / `features`; build-config.md notes)
- [x] H5.3 [O] `@build::profile` / `@build::feature`, manifest `[features]`, unification, lock record, E0804, bounded
      parsing. Check: 2-package graph tests; lock diff; cache invalidation. Slice 1 done (`h5`: root features,
      custom profiles, cruxc flags, E0804); slice 2 done (`h5-3a2`: `dep/feat`, per-package sets, lock 2, plan 2,
      per-unit `condition_inputs`, D-C309..D-C313; build-config.md `### H5.3a slice 2`)
- [x] H5.4 [O] Conditions on block statements. Check: inactive block's missing SDK import never opened; E0122 tests
- [x] H5.5 [O] Phase end: security review (manifest parsing) + formatter / grammars / LSP + gates
      (`g2-c`: hostile-key echo fixed, bound tests, fuzz seeds, formatter / LSP fixtures, manual 12;
      build-config.md `### H5.5 phase end`)
- [x] Rhift need H5-2 (H5.4b): gated enum variants (conditions on closed-enum variants, gated arms, exhaustiveness per configuration; U9) (rhift-design.md §7)

## H6 Codegen control (after H5, before R6 C interop) — design: `docs/architecture/codegen-control.md`, spec: amendment §2

Doc saved 2026-11-23 (planner): steps H6.0-H6.6 (H6.3 split a / b); H6.0 = LLVM-C feasibility audit. Pull H6.1
(extern ABI fn bodies) ahead of H9.3d COM thunks. D-H6.1..10 in doc.

- [x] H6.0 [O] Design doc + feasibility audit: LLVM-C calls (call conv, section, linkage, visibility, inline asm
      dialect, naked attr, `!srcloc` + diagnostic handler), lld options per object format (h9-6: all reachable via
      LLVM-C 23.1.1; audit table + D-C347-D-C351 in codegen-control.md; asm needs AsmParser inits)
- [x] H6.1 [O] ABI names `extern <abi> fn` (decl, body, type): C, sysv64, win64, efiapi, vectorcall; E0608.
      Check: C twin calls both ways per convention, incl. win64 on Linux + sysv64 on Windows (h6-1: ctest
      c-abi-twins, bind-c `ms_abi` / `sysv_abi`; D-C364-D-C367; generic body form -> H9.3d)
- [x] H6.1b [O] vectorcall records (HFA / HVA in XMM, by reference past 6 regs) + `i128`; drops E0609 (D-C364).
      Check: vectorcall HFA twin both ways (Win) (h6-1b: ctest c-abi-twins HFA block; symbol `\01name@@N` D-C368)
- [ ] H6.2 [O] `@link::section/weak/visibility/name/used`, weak import as optional fn pointer, E0825.
      Check: `llvm-readobj` section / symbol tests ELF + COFF; weak-absent call path test
- [ ] H6.3 [O] Inline asm (statement + module level), operands / classes / options, E0821 / E0822 incl. assembler
      errors via `!srcloc`. Check: rdtsc / cpuid run (x86-64); aarch64 IR + object; error tests
- [ ] H6.4 [O] `@codegen::naked`, `interrupt` convention (E0823 / E0824). Check: naked trampoline executes;
      `x86_intrcc` IR + objdump `iretq`; QEMU run in H8
- [ ] H6.5 [O] `linker_script` + root-only `link_args` (PKG0011). Check: section at scripted address (readelf);
      dependency attempt rejected
- [ ] H6.6 [O] Phase end: security review (linker inputs) + reviewer high + gates

## H7 SIMD + numeric hardware (after H6; before P2; parallel to R5, user 2026-11-22) — design: `docs/architecture/simd.md`, spec: amendment §5

Doc saved 2026-11-23 (planner): phase H7 = H7.0b (AArch64 object emission), H7.1-H7.6; follow-up phase H7m math =
H7.7-H7.10 (CR math vendored from LLVM libc, fast tier, glam-style linear algebra). Start now: H7.0b-H7.3, H7.7;
H7.4 waits H4.2 / H4.3 / H5.2 / H6.3. Both before G2. D-H7.1..13 in doc.

- [x] H7.0 [O] Design doc: lane semantics, vector ABI per target (`__m128` passing, vectorcall), `std::arch`
      generator inputs (Intel intrinsics data, Arm ACLE data), conformance + perf plan (`h7-0`, D896-D903)
- [x] H7.0b [O] Cross object emission: AArch64 + RISCV targets bound, `build --emit-obj` for every profile, no
      link; capabilities `codegen_only` (`h7-0b`, D919)
- [x] H7.1 [O] Bit intrinsics + endian / byte methods on integers (`h7-0`, D904). Check: exhaustive u8 / u16, random u32-u128 vs
      C builtins; constant-fold tests
- [x] H7.2 [O] `f16` / `bf16`: literals, arithmetic, casts, C ABI, runtime helpers. Check: all 2^16 values
      convert = reference vectors; ops = f32-rounded oracle; C twin ABI; Plain (raw-memory.md D691)
- [x] H7.3 [O] `Simd<T, N>` + aliases: ops (checked / wrapping), lane masks, select, shuffle (E0852), reductions,
      conversions, slice load / store; Plain iff T Plain and no tail padding (raw-memory.md D691; decide padded non-power-of-two N here, update spec section 15 rule 7). Check: per-op vs scalar reference, N incl. non-power-of-two, O0 + O2
- [x] H7.3g [O] GPU layout rows `Simd` / `f16` / `bf16` (Rhift H3-2, G1 gate; simd.md "GPU layout of `Simd` / `f16` / `bf16`").
      Check: gpu fixtures accept vec2 / vec4 / f16 / bf16, E0841 + fix for `f32x3`, N = 1 / > 4, hlsl `bf16`
- [x] H7.4 [O] `@codegen::target_feature`, `arch::has_feature` guard (E0851), runtime detection (lazy atomic cache).
      Check: dispatch takes fast path on host and fallback under test override; rejection tests
      Slice 1 done (`h7-4`, x86-64); slice 2 done (`h7-4b`: review shoulds, aarch64 detection, closures, early-exit guards; simd.md Notes "H7.4 slice 2"). Left -> hardening-debt.md `## H7.4 slice 2` (freestanding E0813, D-H7.8 list).
- [x] H7.5 [O] Generated `std::arch::x86_64` (SSE-AVX-512) + `aarch64` (NEON). Check: differential vs clang
      `immintrin.h` / `arm_neon.h` twins on random inputs (aarch64 analysis-only until an ARM host)
      Slice 1 done (`h7-5`: x86_64 generator + table + thunk lowering, 3449 rows; simd.md Notes "H7.5 slice 1").
      Left -> hardening-debt.md `## H7.5 slice 1` (aarch64, immediates, skipped rows, differential).
      Slice 2 done (`h7-5b`: review BUG all row tags guardable + detected; differential vs clang twins, 579
      host rows; simd.md Notes "H7.5 slice 2"). Left -> `## H7.5 slice 2` (aarch64 NEON, immediates E0852,
      skipped row classes).
      Slice 3 done (`h7-5c`: review nits; aarch64 NEON 1817 rows, plain Simd types D-C394; simd.md Notes
      "H7.5 slice 3"). Left -> `## H7.5 slice 3` (immediates E0852, skipped rows, per-row IR diff) + H7.6.
      Slice 4 done (`h7-5d`: nits; immediate / macro rows E0852 both arches, x86 4809 / aarch64 2531 rows;
      simd.md Notes "H7.5 slice 4"). Left -> `## H7.5 slice 4` (two-immediate macros, NEON poly / f16 / bf16 /
      tuple rows, per-row IR diff).
- [x] H7.6 [O] Phase end: kernels (dot, saxpy, utf8 validate, 4x4 matmul) vs C intrinsics twin within perf band
      (`docs/PERFORMANCE.md` "H7"); gates
      Done (`h7-5d`: Crux 0.72-1.02x of C twin, security review, compile A/B flat; simd.md Notes "H7.6").
      Left -> hardening-debt.md `## H7.6 phase end` (AVX / NEON kernels, quiet-host rerun, reviewer high).
- [x] H7.7 [O] (H7m) CR scalar math f32 / f64: vendored LLVM libc in builtins.a, compiler-known methods,
      `std::math` constants, 0 ulp vectors (`h7-0b`, D920-D926; debt rows `H7.7`)
- [x] H7.7f [O] user overrules 2026-11-25 (lane B; done h7-7f, D928-D930): D909 -> `Simd` x scalar broadcast (`v * 2.0`,
      `2.0 * v`; scalar of the lane type only, no implicit conversions; shifts by scalar count), D922 -> `clamp`
      traps on `lo > hi` or NaN bound (P-code, like Rust's panic), D923 -> vendor CORE-MATH (MIT) CR f64
      `sinh cosh tanh asinh acosh atanh` (one object per fn, lazy; replaces fdlibm-derived versions; 0 ulp
      vectors). Spec + tests + manual rows.
- [x] H7.7g [O] so-0 carries (lane B, D931-D933): Linux libm-free float rounding / fma (inline below
      SSE4.1, `crux_math_fma{f}` below FMA); H7.7f nits (constant clamp bounds E0501, Simd shift target,
      core-math `--check` ties MANIFEST); PathView text API (`PathView.posix("a/b")`, `*_bytes` forms,
      `PathLike` params on `join` / `push` / `std::fs` / `Library.open`)
- [x] H7.9 [O] Linear algebra `std::math::linalg`: slice 1 done (g2-c, D-C377 / D-C378: f32 Vec2 / Vec3 / Vec4 /
      Quat / Mat4, float64 reference vectors, std430 GPU rows). Slice 2 done (`h7-9b`, D-C396): Vec3A / Mat3,
      generated f64 / int twins, `@layout::vec Vec3`, glm twin (7 bit-exact + 10 tol rows), O0 0.28x / O2 0.88x
      glm time (D-H7.13: no alwaysinline), common tasks. Left -> hardening-debt.md `## H7.9 slice 2`.
- [x] H7.8 [O] Fast tier `std::math::fast` (13 fns, f32 / `Simd<f32, N>`, inline Cephes IR, no FMA; 1-8 ulp
      table in fast.cx) + per-lane CR Simd methods (`h7-8`, D-C397). Left -> hardening-debt.md `## H7.8`.
- [x] H7.10 [O] Phase end H7m (`h7-8`): H7 review fixes (feature closures vs clang -m<f>, like-for-like C twin),
      bands vs UCRT libm + glm (`docs/PERFORMANCE.md` `## H7m`), vendored-math security review (simd.md
      Security), Rhift G2 readiness (simd.md Notes "H7.10"). Left -> hardening-debt.md `## H7.10`.

## P2 Fast builds II (after generics + H2-H7: own backend must know the full lowering surface)

User 2026-11-27: P2 = compile speed phase, runs after the current feature set, before Vortex. Targets (1M T1 bench,
Win, vs C++ twin; baseline 11-19 in parentheses): O0 one-body < 1 s (6.7 s; cpp 0.57 s), O0 public edit < 2 s
(7.8 s; cpp 2.1 s), O2 cold ~ C++ twin (301 s; cpp 40 s), O2 incremental, new Vortex-size gate (~750k generated mix
incl. ~350k `test` lines, generics-heavy) vs C++ twin. Step 0 = measure where the O0 ~7 s incremental floor goes.
Design doc first (planner, `docs/architecture/fast-builds-p2.md`).

- [x] P2 a0 [lane 1] timers + profile: stage split, `untimed_ms`, counters, `output_guard`; floor table tip vs
      0.3.13 (fast-builds-p2.md Notes `### a0`; contended, WPR skipped: debt `## P2 a0 + a1`)
- [x] P2 a1 [lane 1] Vortex shape `gen_project.py --shape vortex` + C++ twin, bench `--shape` / `--command test` /
      `test-body`, `crux test` argv batching; T1 Win rows (Notes `### a1`; contended, quiet rerun owed; D-P2.10-13)
- [x] P2 a2 [lane 1] creep bisect + fix: `_BitInt(256)` literal divide (0.3.21), per-operator `ops_interface`
      unit scan (0.3.23), scalar map lookups, segment heap; 1M one-body CPU ~0.69x, typecheck ~0.43x (Notes `### a2`).
      Gate `frontend-scaling` still FAIL ~16x (tip 19.4x; 0.3.13 13.2x) -> a2b (D-P2.14)
- [ ] P2 a2b [lane 1] structural frontend scaling: hashed program maps / per-unit caches, operator `hint` memo,
      allocator A/B, `output_guard` per unit. Gate: `frontend-scaling` <= 11x (D-P2.14)
- [x] P2 a3 [lane 1] O2 A/B whole / per-module / ThinLTO -> O2 default = per-module CGUs + internal copies of
      small cross-unit callees (D-P2.30, Notes `### a3`): 100k O2 cold 0.40x C++ Win / 0.91x Linux (whole 20-29 s),
      kernels = whole machine code, O2 fuzz 40 seq green; G12 linux-compile push gate
- [x] P2 a4 O2 incremental (fast-builds-p2.md a4; done `p2-a4`): copy keys (D-P2.31, `<slot>/copies` MAC'd),
      exact `cgus_built`, O2 fuzz 240 seq green, 100k O2 public CPU 0.18x / one-body 0.57x vs a3; time gate missed
      (O2-O0 one-body 720 ms vs C++ 392 ms = frontend, Notes `### a4`) -> a4b; gate met by a4b
- [x] P2 a4b summaries at --release keeping copyable bodies (fast-builds-p2.md a4b; done `p2-a4b`): D-P2.32 keeps
      the bodies last build copied + per-unit copy deps (`crux-summary-3`), new copy -> SummaryStale rerun; 100k
      O2-O0 one-body 122 ms (C++ 392), public 202 (525); O2 fuzz on/off 240 seq green; kernels unchanged
- [x] P2 a5 Linux O2 gap (fast-builds-p2.md a5; done `p2-a5`, Notes `### a5`): old 2x = whole-program CGU (gone
      with a3); tip 1M O2 cold Linux / Win 1.24x, `-j 1` 0.77x; ours = glibc mmap_lock storm -> `M_TOP_PAD` 64 MiB
      (D-P2.33, 1M wall 0.87x, faults 1.2 M -> 30 k); rest = WSL2 all-core VM throughput (recorded); Windows EcoQoS
      E-core-only state (1M 40 vs 20 s) -> opted out (D-P2.34). Owed: quiet final Win / Linux pair (lead window)
- [x] P2 a6 fast-dev O1 (fast-builds-p2.md a6; done `p2-a6`, Notes `### a6`): `--opt-level=0|1|2` + `[profile.*]
      opt-level` (D-P2.35); O1 = `default<O1>` + CodeGen Less + unrolling (D-P2.36; unrolling off = LLVM 22x codegen
      cliff, clang -O1 too); 100k one-body 0.46 s, kernels <= 1.08x O2, map twin 1.01x; cold 0.93x O2; budgets 100k
      O1 = O2 cells; a5 nits: mmap threshold no cost (D-P2.37), lld EcoQoS opt-out (D-P2.38)
- [~] P2 a7 phase end (fast-builds-p2.md a7; `p2-a7`, Notes `### a7`): security review a3..a6 -> O1 recipe override
      bounded (D-P2.39), summary self dep refused (D-P2.61); debt sweep; heavy gates on the tip -> ELF jump-table
      gc leak fixed (D-P2.63). Timing pending (D-P2.62). Sign-off:
  - [x] automated: G1 G8 green; O1 incremental fuzz 40 seq green; link-size Linux fixed (D-P2.63)
  - [ ] automated: G3 / G4 / G10 fully green on the tip (Notes `### a7`: alloc_ref .ll = fixed on main 57637d06
        (test expectations); borrow-scaling load-sensitive, base worse; perf-gate Linux record stale since copied from Windows;
        TSan lsp-incremental-full 600 s timeout x2)
  - [ ] quiet window (lead): a5 Win / Linux 1M + 100k cold O2 pair x3, gate 1M Linux / Win <= 1.25x
  - [ ] quiet window (lead): a6 O1 / O2 100k compile rows + runtime kernels `--crux-variant o1=--opt-level=1`,
        0 contended samples, gate one-body O1 1-2 s + kernels <= 2x O2
  - [ ] `scripts/phase_bench.py` record + budgets re-fit (tighten only)
  - [ ] user: re-enable 1M O2 rows in the T1 bench? (1M O2 cold ~20 s since a3)
- [ ] FIRST (user 2026-11-19): O2 parallel + incremental. Today O2 = one whole-program CGU (D55) -> serial, no
      incremental (1M one-body 295 s = cold 302 s Win; 100k cold 17 s Win / 26 s Linux). Split O2 into parallel CGUs
      + ThinLTO (keeps cross-module inlining), per-CGU cache at O2; A/B runtime perf vs whole-program (no kernel
      regression > noise); explain Linux ~2x Win at O2. Gate: 100k O2 cold + one-body vs C/C++ twin (T1 bench).
      When 100k O2 is good enough -> ask user to re-enable 1M O2 rows (memory `bench-1m-o0-only`).
- [ ] Generic instantiation cost: dedupe identical instantiations, cache across modules, budget per gate
- [ ] Fast debug backend for O0 (own x86-64/ARM64 codegen, LLVM only for release), A/B vs P1 numbers first;
      emits debug info (H1) and covers or per-CGU falls back to LLVM for asm, atomics, SIMD, conventions (H2-H7)
- [ ] Function-level incremental (query-based frontend, per-function objects, hot relink)
- [ ] Frontend scale (old P1d, fast-builds.md steps 17-19): throughput >= 20 MB/s/thread, parallel frontend, body
      skip only on budget miss; measured on real generic-heavy code
  - [~] b2 wrap (`p2-b2`, user order incremental first): 3 perf fixes, 100k frontend 4.0-4.2 MB/s/thread (gate 20
        missed); rest after b3 (fast-builds-p2.md Notes `### b2`)
  - [x] b5 early cutoff (`p2-b2`): import interface surfaces (`crux-iface-1`), perf-gate `public` scenario
        (fast-builds-p2.md Notes `### b5`)
  - [~] b4 module summaries slice 1 (`p2-b4`): plain bodies of unchanged units skip check + borrow
        (`crux-summary-1`), 1M one-body CPU 0.297x paired; gate < 1 s missed -> slice 2 lazy body parse
        (fast-builds-p2.md Notes `### b4`)
    - [x] slice 2 (`p2-b4s2`): lazy body lex / parse for summarized units (`crux-summary-2` + size sidecar),
          `crux-fuzz-summary`; 100k one-body 0.63 -> 0.32 s, 1M 2.2 s (gate < 1 s -> b3 load + b6 link)
          (fast-builds-p2.md Notes `### b4 slice 2`)
  - [x] b3 parallel frontend (`p2-b3`): loader prefetch waves + per-unit borrow check on the pool, diagnostics
        = serial (differential test); 1M one-body 2.7 -> 1.7 s, cold 13.7 -> 8.3 s wall (contended); checker
        bodies serial (D-P2.41 -> P3); gate < 1 s -> b1 + b6 (fast-builds-p2.md Notes `### b3`)
  - [x] b1 cheap residuals (`p2-b6`): parallel store check + Win32 reads, parallel unit digests, exe digest
        reuse, metadata memo, crux -> cruxc no-op hint; 1M one-body 1.51 -> 1.06 s wall paired; link-size unchanged
  - [~] b6 link scaling (`p2-b6`): gate 1M link-only <= 300 ms missed (lld alone ~330 ms) -> c2 trigger
        (D-P2.45); in-process lld not adopted (no lld libs, D-P2.44); dev NOICF 4.4% < 5% (D-P2.46)
        (fast-builds-p2.md Notes `### b6 + b1`)
  - [x] b7 generic instance cost (`p2-b7`): one owner CGU per instance (64 global shards, O0 only); Vortex cold
        CPU 0.92x paired (contended), objects -21%, exe -2.4%, `instances_placed` 25170 -> 5836 (fast-builds-p2.md
        Notes `### b7`)
  - [~] b8 phase end (`p2-b8`): [x] code part = public kill switch `--no-incremental` / `CRUX_NO_INCREMENTAL=1`,
        `--verify-incremental` (clean shadow build, CGU digests + exe, repro dump), stale sweep (no new bug),
        `scripts/p2_signoff.py` (smoke only, CONTENDED); [ ] final timing in a quiet window + sign-off below
        (fast-builds-p2.md Notes `### b8`, D-P2.56-60)
- [ ] O2 + link (old P1e, fast-builds.md steps 20-22; O2 strategy moved to FIRST above), O1-class
      fast-dev profile (step 20b), link scaling / in-process lld decision
- [ ] Sign-off: full one-body edit rebuild (frontend included) <= 150 ms on a 100k-line project
  - Automated (quiet host: Vortex + other lanes closed, Release build of the tip):
    `python -I scripts/p2_signoff.py --crux build-release/crux.exe --work C:/repos/tmp/p2-signoff` (+
    `--baseline-crux <0.3.13 crux>` for the A/B) -> exit 0 = every row PASS, none CONTENDED: 100k O0 one-body
    <= 150 ms + budgets.json 100k / 1M O0 rows, Vortex build / test / debug-full rows <= C++ twin (wall + CPU)
  - Automated: `pwsh -NoProfile -File scripts/gates.ps1 -Gates G1,G2,G3,G4,G8,G10` green on the tip
  - Manual: Vortex-shape edit loop by hand (body edit, interface edit, add module) with `--verify-incremental`
    on: each build prints "matches a clean build"; `--no-incremental` build runs and is slower
  - Manual: read the verdict table + `benchmarks/performance/<date>/windows-builds-p2-b8-*.json`, note misses ->
    P2c triggers (c1 codegen share, c2 link, c3 100k miss); Vortex go = user call

## P3 = S2 Frontend in Crux, data-oriented (user 2026-11-27; after P2 b3 + b4, parallel to Vortex)

User 2026-11-27: the frontend data-layout rewrite is done in Crux, not C++ (one rewrite, not two). P3 = roadmap
`## S` step S2, pulled out of the backlog; S3-S6 stay in `## S` after it. Problem: P2 b2 reached 4.0-4.2 MB/s/thread
on the 100k bench (853 ms load + check + borrow on 3.61 MB; load_modules ~365 ms, check + borrow ~490 ms), gate
>= 20. P2 summaries / early cutoff close incremental; P3 targets cold builds, CI, the 150 ms one-body sign-off, R3
LSP keystroke latency, and dogfoods Crux on a ~100k+ line program (S1 `fmt-cx` precedent: byte-identical, perf >= C++).
Expected vs C++ frontend: lex + parse 5-10x, check + borrow 2-4x, ~15-25 MB/s/thread.

Approach: new frontend in Crux, data-oriented from day one (SoA tokens, AST arena + u32 ids, one interner, type-table
ids, dense borrow tables). Feeds the existing C++ lowering / backend through the C ABI (`bind-c` / `--lib`) until S3.
C++ frontend = stage0 + test oracle: every step differential vs C++ (diagnostics JSON identical, conformance corpus,
fuzz differential) + A/B vs the C++ stage (T1 bench). C++ frontend stays default until cutover. Until cutover every
friction fix lands in both frontends (the differential gate catches drift). Design doc first (planner,
`docs/architecture/frontend-crux.md`: package layout, C ABI seam, bootstrap build, diff harness, churn policy).

- [x] P3.0 Profile C++ frontend on 100k + Vortex shape per stage + hot functions (committed notes); design doc;
      `compiler/` Crux package skeleton built by stage0 + linked into `cruxc` behind `--frontend=crux`
  - [ ] P3.0 carry: quiet rerun of the Profile (replaces `benchmarks/performance/p3-profile/`) + P3.0 cost rows
        (noop / link-only / one-body CPU vs `cruxc0`, <= 1.02x), user quiet window (frontend-crux.md `### P3.0`)
- [x] P3.1 Lexer: SoA token arrays (kind / offset / len), no per-token allocation; token stream identical vs C++
- [x] P3.2 Parser + AST arena (u32 ids, flat child lists); AST dump + parse diagnostics identical vs C++
  - [ ] P3.2b carry: port the fallback constructs (frontend-crux.md `## Port queue`) -> fallback 0; fuzz stage
        `parse`; 100k / Vortex AST diff; quiet perf rerun (parse >= 100 MB/s; RSS 10x target dropped
        2026-11-28, wall-time only) (done: valid-source fallback 0 incl. tuples, fuzz stage, 100k + Vortex diff 0;
        left: perf rerun)
  - [x] P3.2c carry: tuples (D-P3.2b.2): AST format `ty_tuple` + Destructure / pattern tags, grammar.cx port
        (fallback 0 on valid tuple sources; frontend-crux.md `### P3.2c`)
- [ ] P3.3 Modules + resolver + interner: one interner, integer ids end to end, flat scope tables; module summaries
      (P2 b4 format) read / written identically
  - [x] P3.3 slice 1: Crux resolver shadow (`compiler/src/names/resolve.cx`, D-P3.32), interner merge / remap,
        `frontend_diff.py --mode resolve` 0 diffs (frontend-crux.md `### P3.3`)
  - [x] P3.3b: Crux load walk `cxf_load` over host queries (D-P3.60), shadow + E01xx parity on failing loads
        (D-P3.61), selftest `load` bounds, Crux walk 9 ms median at 100k (contended), incremental_fuzz both
        frontends; frontend_diff 0 diffs (frontend-crux.md `### P3.3`)
  - [ ] P3.3c carry: summary facts in / out + `summaries` mode + reader fuzz + security review (D-P3.62, with
        P3.4), `ResolutionIndex` (D-P3.63, with P3.4), walk host loads reuse prefetch (D-P3.64, P3.7)
- [ ] P3.4 Checker (sliced by spec area): compact type ids, no pointer graphs; diagnostics JSON identical per slice
  - [x] P3.4a slice 1: Crux declare pass shadow (`compiler/src/check/declare.cx`, D-P3.33), `frontend_diff.py --mode
        types` 0 diffs, 916 / 1563 units checked (frontend-crux.md `### P3.4a`)
  - [x] P3.4a carry (a): conformance statements, marker overrides, owner args / bounds, qualified members,
        facts format 2 (D-P3.34); 1563 / 1564 units checked, 0 diffs
  - [x] P3.4a carry (c) c2: scalar bodies (`compiler/src/check/body.cx`, D-P3.70-72), crux-bodies-1 dump; 3826 /
        32108 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 1: recorded sigs, calls, field paths, borrows / derefs / unsafe, static calls
        (D-P3.73-78); 5278 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 2: method calls + receivers, initializers + defaults, index, array literals,
        optionals / null / move / if let, ok / err / try, enum variants, text literals (D-P3.79-89, D-P3.120);
        9520 / 31836 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 3: module calls, other-unit / instance members + methods, enum match, range
        index, instance method calls + bound guard (D-P3.121-126); 34372 of 75544 bodies equal (main d31c4ada), 0 diffs
  - [x] P3.4a carry (c) c3 part 4: generic_call for free generic fns + explicit type args on fns, member
        expressions, literal module constants (D-P3.160-162); 37178 of 75589 bodies equal (main 8814dcce), 0 diffs
  - [x] P3.4a carry (c) c3 part 5: scope-param instance bounds, static calls on imported types, owner params of
        static calls + type args on types, if expressions, try error wrapping (D-P3.163-167); 40820 of
        76815 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 6: user index operator, constant text / interpolation folding, raw address
        (D-P3.168-170); 41807 of 77165 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 7: memory intrinsics, generic instance initializers / annotations, C scalar
        and alias bindings, Result matches (D-P3.171-176); 47985 of 77185 bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 8: written body types via declare (imported instances, aliases), layouts,
        pointer methods, forget / c_zeroed of records, spelled bodies (D-P3.200-205); 51104 of 77031
        bodies equal, 0 diffs
  - [x] P3.4a carry (c) c3 part 9: raw pointer derefs, `T*` → `const T*` coercion + typed mismatch, byte
        views, reflect type queries, assert (D-P3.206-210); 54750 of 78977 bodies equal, 0 diffs
  - [ ] P3.4a carry: last unsupported (path qualifiers), std json extension sigs (declare statement-member
        owner generics), if let, return-wrap, int-static, method-type-args + big punts (frontend-crux.md
        `### P3.4a` c3 part 9 notes, Carry)
  - [x] P3.4b slice 1: c5 template bounds (D478 `resolve_bounds`) + cross-module `exact_member`, dump
        `crux-types-2` / facts format 3 (D-P3.35); 1563 / 1564 units checked, 0 diffs
  - [x] P3.4b slice 2: dotted-path display (bound-display + qualified-display punts gone), interface index pass
        (D-P3.36), scalar bound args; 1564 / 1564 units checked, 0 diffs
  - [x] P3.4b s3: field loops over a resolve_type core, `crux-types-3` fields lines + `unsupported-tail`
        prefix compare (D-P3.37); 1564 checked, 901 full fields / 663 tail, 0 diffs
  - [x] P3.4b s5: instances + aliases (D-P3.38) + tuples (make_tuple); 1610 checked / 222 tail, 0 diffs
  - [x] P3.4b s5 carry: param-arg instance bounds + markers, lang types, borrow / linear arg msgs; 86 tail, 0 diffs
  - [x] P3.4b s4: fn signature pass (D-P3.39: `sig` lines, params / result / method / borrow / interface
        requirement / C-ABI rules); 1610 checked / 838 tail units, 0 diffs
  - [x] P3.4b s4 carry: owner bounds, destructors, mutable_borrows, sealed owners, arena carriers, target
        fns, C scalars (D-P3.40 facts format 4); 1611 checked / 396 tail units, 0 diffs
  - [x] P3.4b s4 sig-member: statement targets + members, qualified members (E0413), `from p.field`;
        1611 checked / 195 tail units, 0 diffs
  - [x] P3.4b s4 closure bounds: Fn bounds on sealed / sig generics (D766 traits); 104 tail units, 0 diffs
  - [x] P3.4b s4/s6 carry: globals (storage lines), named lengths, directives + bitfields, c layout, C nullable
        pointers, Self-mentioning interface arrays; 97 tail units, 0 diffs
  - [x] P3.4b p3-4b11: fn pointer + dyn / closure types, distinct + generic c fields, C records by value
        (D-P3.41 facts format 5), projections, wraps, async sigs, Simd; 1611 checked / 0 tail units, 0 diffs
  - [x] P3.4b s7a: list conformances (D-P3.42, `conform` dump lines); 852 -> 489 tail units, 0 diffs
  - [x] P3.4b s7b: conformance statements (check_statements, claims); 489 -> 421 tail units, 0 diffs
  - [x] P3.4b s7c: associated type definitions (statement + list, `assoc` lines); 421 -> 418, 0 diffs
  - [x] P3.4b s7d: generic owners, qualified members, interface args, consts, qualified / shared
        assoc defs, conditional conformances (D-P3.43-44); 418 -> 0 tail units, 0 diffs
  - [x] P3.4b p3-4b13: instance requests (check_instance_bounds, `requests` dump facts, D-P3.45);
        1616 checked / 0 tail units, 0 diffs
  - [x] P3.4b p3-4b14: s8 declaration side (late checks, `p_` display facts 6, fn registry, foreign
        scalar consts, owner Fn bounds; D-P3.46-50); 1616 checked / 0 tail units, 0 diffs
  - [x] P3.4b p3-4b15: 0-hit punts (assoc bounds / Self.Name, qualified order + owner targets, target
        gates, ref / default / conditional request bounds, foreign const types; D-P3.51-59); 3577 checked / 0
        unsupported / 732 tail units (instance-unknown 706, type-fn-c-record 22, bound-reload-safe 3,
        sig-c-record 1), 358 compared, 0 new diffs, 11 pending
  - [x] P3.4b p3-4b16: the three tail roots (ReloadSafe bounds, C fn pointer records, later-unit c
        struct sigs) + leaf Plain / marker args, builtin Outputs, tuple bounds (D-P3.140-145); 3577
        checked / 732 -> 0 tail units, 0 new diffs
  - [x] P3.4b p3-4b17 (frontend-crux.md `### P3.4b` p3-4b17 para; D-P3.146-152): conformance Outputs
        store, struct / enum Plain + marker args, enum-instance hints, sigs pass after all fields,
        instance-made, split-module consts (dead), compound Self.Name; kept 0-hit punts (foreign Self.Name,
        cross-home qualified order, const type args, non-scalar bound args, named directive constants,
        sig-c-target, Output projections) -> P3.7 cutover audit; s8 body side = lane B carry
- [ ] P3.5 Borrow checker: dense per-fn tables, bitset liveness; E02xx identical, borrow-model differential green
  - [x] P3.5 B0: `cxf_borrow` seam (ABI 7) + `crux-borrow-1` dump + frontend_diff mode `borrow` (D-P3.153-157);
        361 compared, 2205 fns not-ported, 0 new diffs
  - [x] P3.5 B1: CFG (`borrow/cfg.cx`) + body arena (ABI 8) + by-unit dump fix (D-P3.180-186); 363
        compared, 64677 fns CFG-identical, work / diag not-ported, 0 new diffs
  - [x] P3.5 B2 (static) + B3: liveness instructions, A, referents, bitset live-in + facts format 3
        (D-P3.187-190); places + loans are dynamic (`evaluate()`) -> moved to B4
  - [x] P3.5 B4: port `evaluate()` transfer incl. places + loans, then E0201 / E0202 / E0205 / E0206
    - [x] B4 slice 1: loan-free forward pass (`borrow/flow.cx`), E0201 / E0203 / E0205 + related notes,
          facts format 4 (D-P3.191-195); 8554 of 64746 fns checked identical, 0 new diffs
    - [x] B4 slice 2: plain-reference loans, held stack, prune points, E0202 shared loan / E0204 /
          E0902, conflicts punt (D-P3.196-199); 17208 fns checked identical, 0 new diffs
    - [x] B4 slice 3: borrow-typed returns (verify_return), `if let` / `??` / `null` / optional
          wraps, element places + E0205 / E0206, `&raw` / pointer methods, facts format 6
          (D-P3.220-224); 27647 of 64825 fns checked identical, 0 new diffs
    - [x] B4 slice 4: E0202 conflicts with line:col (unit text in facts format 7, certain / may,
          loan / `for` head / iterator notes); `from p.field` returns -> B5 carry (D-P3.225-233)
  - [ ] P3.5 B5: moves / init + returned borrows, the skip buckets (census per slice)
    - [x] B5 slice 1 (`p3-5b6`): plain `from` calls, subslice views + `for` heads, raw views
          (`bytes_of` / `from_raw_parts*` / split), interface casts (D-P3.225-233); 32321 of
          66722 fns checked identical (rebased tip), 0 new diffs
    - [ ] B5 slice 2: obligations (Result / linear: Try, Variant / Call results, E0301), Match
          (tags + arm patterns), ref-struct + carried-referent values (per-reference `at`
          projections: `param` / `loans` buckets), `from p.field` returns, meta_variant_field
      - [x] part 1 (`p3-5b7`): reference table (D-P3.234), ref-struct values + facts format 8
            (D-P3.235); 36063 of 66749 fns checked identical, 0 new diffs
      - [ ] part 2: `&R` carried params, obligations, Match, `from p.field`, meta_variant_field
- [ ] P3.6 Lowering handoff: Crux AST / typed tables -> C++ lowering via C ABI; `ir_snapshot` identical vs C++ path
- [ ] P3.7 Cutover: `--frontend=crux` default once identical on full corpus + faster (gate >= 20 MB/s/thread, LSP
      re-check latency); C++ frontend = stage0 only; phase_bench, security review (summary / cache readers)

## L Core ergonomics (user 2026-11-21; after R4d, before R5) — design: `docs/architecture/core-ergonomics.md` (D627-D652)

Placement (lead D627 note): needs R4c generics + R4d interfaces / closures; before R5 so std is written with them.
Each step: spec lines, parser + checker + lowering, formatter, grammars, LSP, manual section, conformance cases.
- [ ] L1 range `for (x in xs)` + `a..b` / `a..=b` ranges + slicing `xs[a..b]` (resolves r4-foundations D103 range-for)
  - [x] L1 slice 1: range `for`, `for` over arrays / views, `xs[a..b]` slicing (`.slice` gone, D-C205), `while let` (D-C221), D-C264
  - [x] L1 slice 2: Iterator protocol + ArrayList / any Iterator `for`, `&mut` iteration (D-C265)
  - [x] L1 slice 3: D-C219 counting-loop lint W0920 + LSP quick fix (D-C266), O2 view-loop check
  - [x] L1 slice 4: StringView slicing `s[a..b]` (D-C267), tree-sitter / VS Code / Zed grammars for for-in heads, ranges, `while let`
  - [x] L1 slice 5: tree-sitter float_literal = compiler lexer (external scanner), `Range<T>` / `RangeInclusive<T>` values + `for` over them (D-C268)
  - [ ] L1 slice 6: range values as call args / fields, `.scalars()` + by-value `.bytes()` iteration, LSP hover / completion in for heads, fmt-cx range values (core-ergonomics.md `### L1 slice 5` Not done); `enumerate` waits on L2 tuples
  - [ ] L1 carry: compiler-known `==` / `!=` on `StringView` (byte equality; friction-log 2026-11-24 L1 slice 4)
  - [ ] L1 carry: integer bound for generic bodies -> `Range.next()` so a range is a std::iter::Iterator (friction-log 2026-11-24 L1 slice 5)
- [x] L2 tuples + multiple returns + destructuring `let (a, b) = f();` / `let { x, y } = p;`; tuple Plain rule = raw-memory.md D691; then L1 `enumerate` (`for ((i, x) in xs.enumerate())`, D627 fast path); **then H7.7 `sin_cos()` -> tuple
  `(sin, cos)` instead of `T[2]` (D921, user 2026-11-25)**
  - [x] L2.1 tuples core (`l2-1`): `(A, B, ...)` types, literals, `.0`/`.0.1`/`&mut` place access, multiple return + `fails`, `Copy`/`Plain`/borrow/drop/generic/incremental support, C-ABI `E0609`, tuple destructuring (`let (a, b)`, `_`, `..`, nested), `let _ =` -> `discard` (D-C206), `(a, b) =` -> `swap` (D-C204)
  - [x] L2.2 struct destructuring `let { x, y } = p`, `match`/`for` tuple+struct patterns, `L1` `enumerate()`, `H7.7` `sin_cos()` -> tuple (`a3853b6f`)
  - [x] L2.3 tooling: LSP hover / completion, `fmt-cx`, tree-sitter / VS Code / Zed grammars
- [x] L3 `test "name" { }` declarations + `assert` + runner (restart after panic, filters, json)
- [x] L4 `@embed("file")` / `@embed_text` (package-root bound, cache-key input; security review) -> `@build::embed` / `embed_text` (D-C231); `align = N` = slice 2 (hardening-debt.md L4)
- [x] L5 labeled `break` / `continue` (`outer: while`, E0910-E0913, D-C232)
- [x] L6 CUT (user 2026-11-22, simplicity-review.md D-C200): no default params / named args; options struct +
      field defaults + contextual initializer `draw(&s, { scale: 2.0 })` is the one way. SR4 rewrites core-ergonomics.md §6
- [ ] L7 interface default method bodies
- [ ] L8 `match` guards + or-patterns + range patterns + slice patterns
- [ ] Sign-off "L": IR checks show zero-cost lowering per feature; manual chapter examples run; concept ledger
      check (D-C222): each L row's concepts added / retired, net count vs simplicity-review.md §4
- [x] L-simplicity review (user 2026-11-22, before R5 builds std on L): list every way to write the same thing across
      L + R4b + V0 (default / named args x `params` variadics x overloads-free calls, `=>` vs block bodies, tuples vs
      structs, `wraps` vs manual enum, `errdefer` vs `defer`, ownership kinds `own` / `&` / `ref struct` / `linear` /
      `Store` / `Shared` / `InteriorMut` / raw) -> doc `docs/architecture/simplicity-review.md` with interaction
      table + cuts / merges; spec rule 11 re-applied to the set, not each feature alone. [L] cuts -> user review
      [x] review doc (D-C200-D-C225; ~149 concepts vs Rust ~112 / C ~37; MainThread<T> re-entry soundness hole D-C214).
      Steps SR1-SR8 in the doc `## 9. Steps` -> lane C after GE.1b, before R4b b2 (SR5 sets `wraps` / errdefer rules
      b2-b3 build on). User 2026-11-22: D-C200 cut L6 yes; D-C201 no (keep inference + (a)-(c)); D-C217 part 2 no (keep keywords)
      [x] SR-a: steps 1, 3, 4, 5, 8 (step 2 = user calls; doc `## Implementation notes (SR-a)`); [x] SR-b: steps 6, 7
      (doc `## Implementation notes (SR-b)`; [x] D-C216 migration -> lane A c7 first commit, done `r4c-c7-ops`)
- [x] Rhift need L-3 (done `rf2e-a`, rhift-language-needs.md `## L-3`, D1049-D1051): test skip with reason (`std::test::skip(reason)`, reported as skipped, skip != pass) (rhift-design.md §7)
- [x] Rhift need L-6 (done `rf2e-a`, rhift-language-needs.md `## L-6`, D1045-D1048): native flag sets (`Flags<E>` over a fieldless enum with `BitOr`) (rhift-design.md §7)
- [x] Rhift need L-7 (design done `rf2e-a`, rhift-language-needs.md `## L-7`, D1052-D1056; slice 1 reflect descriptors done `l7-r9` D1065-D1067; slice 2 dylib onto reflect done `l7-s2` D1072-D1074; slice 3 const fn scalar interpreter done `l7-s3` D1075-D1077; slice 4a floats + layout queries + s3 review BUG done `l7-s4` D1078; slice 4b aggregates + `VertexLayout.of()` + slice 5 interface hash done `l7-s4b` D1079; slice 6 generic const fn `VertexLayout.of<T>()` + s4b review shoulds done `l7-s6`; `offset_of<T>` / `fields_of` = hardening-debt `## L-7 slice 3`): `const fn` v1 (struct literals, calls, `offset_of` / `size_of`) + `reflect` descriptors v1 (rhift-design.md §7)
      **User 2026-11-25: pull `reflect` forward now** (D-C335 overruled): design doc first, then move
      std::dylib `load_table` / `resolve_table` off the `link_table` builtin onto `reflect`.

## R5 Allocation + collections + owned text

- [x] R5.1a aligned `new` / drop (E0843 retired) + R5.1b raw `memory::allocate` / `deallocate` / `reallocate`
      (r5-alloc-collections.md `### R5.1`; branch r5-1-alloc)
- [x] R5.2a `Layout` / `AllocError` / `interface Allocator` / `Heap` + R5.2b `memory::testing::{Failing, Counting}`
      (r5-alloc-collections.md `### R5.2`; branch r5-2-allocator; raw trio + `Allocator` renamed `alloc` / `free` /
      `realloc`, D823)
- [x] R5.3a `std::shared::{Shared, Weak}` (r5-alloc-collections.md `### R5.3`; branch r5-3-shared; D824 linear
      admission check)
- [x] R5.3b `std::memory::alloc_ref::AllocRef` (heap / shared, erased via the d1b vtable; r5-alloc-collections.md
      `### R5.3b`; branch r5-3b-allocref; D829)
- [x] R5.3c safe `slice::copy_from` / `fill` / `copy_within` (r5-alloc-collections.md `### R5.3c`; branch
      r5-3b-allocref; D827 free fns)
- [x] R5.3d (user 2026-11-23, lane B right after R5.4a) `pub import` re-exports + `std::memory` facade. Re-export =
      same declaration identity (spec alias rule), never a copy; only `pub` items; dependency tracking + CGU cache
      keys point at the defining module (importers of a facade rebuild only when the used item's module changes:
      no JS-barrel fan-out); LSP go-to-def / hover / rename reach the real definition; collisions = existing
      import rules. Import cycles stay forbidden (build speed + layering). Then split `std::memory` into leaves
      `core` (Allocator / Heap / Failing / Layout) <- `shared` <- `alloc_ref`, `std::memory` = facade re-exporting
      them (`std::memory::AllocRef` replaces D829 path). Spec §imports + manual modules chapter. Check: facade
      import works qualified + symbol, private re-export rejected, cache test: edit body behind facade -> only
      that module rebuilds, cycle still an error
      Slice 1 done (branch r5-3d-reexports: `pub import` re-exports, D832-D833); slice 2 done (branch
      r5-3d2-memory-facade: `std::memory` facade over `core` + `alloc_ref`, D834).
- [x] R5.4a `std::collection::ArrayList<T>` core + drop (r5-alloc-collections.md `### R5.4a`; branch
      r5-4a-arraylist; D830 P0009 on OOM, D831 views = `T: Copy` free fns)
- [x] R5.4b ArrayList insert / remove / swap_remove / truncate / clear / shrink_to_fit / extend_from_slice /
      `collection::equal` (r5-alloc-collections.md `### R5.4b`; branch r5-4b-arraylist-ops; D835 `equal` free fn
      until conditional conformance; 10^5-sequence differential vs list model; perf bench deferred)
- [x] R5.5a `std::string::String` core: new / with_capacity / using / from / from_utf8 / push / push_str /
      view / len / capacity / clear / `==` with String + StringView (r5-alloc-collections.md `### R5.5a`;
      branch r5-5a-string; D836 `ops::Eq<Rhs = Self>`)
- [x] R5.5b String `from_utf8_lossy` / `push_utf8_lossy` (U+FFFD per maximal subpart) + `try_` twins of
      every growing op (r5-alloc-collections.md `### R5.5b`; branch r5-5b-string-lossy; D837; Kuhn +
      Unicode 3.9 vectors, 10^6 seeded differential vs `src/utf8.h`, Failing sweep)
- [x] R5.4c manual ch 19 collections (ArrayList API, ownership / drop, P0009, `try_`, free fns), ArrayList +
      String composed conformance, LSP hover / completion test, natvis + lldb + gdb ArrayList / String views
      (r5-alloc-collections.md `### R5.4c`; branch r5-45c-docs-views; gdb leg not run here, debt row)
- [x] R5.5c manual ch 3 "Owned text: String", r2-text.md note, text-pipeline conformance, String shown as text
      in natvis / lldb / gdb (r5-alloc-collections.md `### R5.5c`; same branch)
- [x] R5.6a sealed fresh-loan rule: `Arena.create` / `try_create` (`&self -> &mut T`) results = fresh disjoint
      places under a shared arena loan; user `&self -> &mut` stays E0204; std::arena stub (D838;
      r5-alloc-collections.md `### R5.6a`; branch r5-6a-fresh-loan)
- [x] R5.6b `Arena` std: chunked bump over `AllocRef` (doubling, own chunk for oversize, `reset` keeps the
      first chunk, drop frees all), T with a destructor / linear -> E0102 (D959, D839;
      r5-alloc-collections.md `### R5.6b`; branch r5-6b-arena)
- [x] R5.7 R5a phase end: security review (r5-alloc-collections.md `### R5.7` table, 3 new guard tests),
      capabilities `allocators` / `collections` / `owned_text`, 0.3.24, phase gates, phase_bench record
      (branch r5-7-phase-end)
- [x] D840 (R5.7 finding, user review) `unsafe interface Allocator` + `impl unsafe` (R5.7b, E0422): a safe allocator that
      returns a short block lets ArrayList / Arena write past it (safe repro segfaults). Early R5b, before
      more containers trust `Allocator` (r5-alloc-collections.md Calls D840, `### R5.7b`; branch r5-7b-unsafe-iface)
- [x] Allocator interface, `ArrayList<T>` growable (name: user 2026-11-20; contiguous + grows; never `Vec`:
  `Vec2` / `Vec3` / `Vec4` stay free for math), owned `String` (`String.from`), checked `from_utf8`
      (soundness: safe `Allocator` impl hole D840 closed in R5.7b, row above)
- [ ] Map/Set, formatting into writers, binary primitives (user 2026-11-23 "when maps / sets / data structures?":
      lane C after S1 slice 9b: L1 range-for -> R5.10a Hash -> R5.10b Map -> R5.10c Set, before H4.3 / H5; new
      phase R5c general collections (sort, Deque, BinaryHeap, OrderedMap / Set, BitSet, InlineList, slice algos)
      doc in planning; all before G1 Rhift)
  - [x] R5.10a `std::hash` Hash / Hasher / SipHash13 + int / bool / char conformances (branch r5-10a;
        r5-alloc-collections.md `### R5.10a`)
  - [ ] R5.10 carry: generic interface methods -> `fn hash<H: Hasher>` (friction-log 2026-11-24 R5.10a)
  - [ ] R5.10 carry: same-width bit-reinterpreting int cast (`cast_unsigned`; friction-log 2026-11-24 R5.10a)
  - [ ] R5.10 carry: unary `*` / `-` bind tighter than `as` (`*p as u64`; friction-log 2026-11-24 R5.10a)
  - [ ] R5.10 carry (R5c.1): `StringView` / `Slice<u8>` impl Hash once std may conform compound built-ins
  - [x] R5.10b slice 1 `std::collection::Map<K: Hash + Eq, V>` (branch r5-10b; r5-alloc-collections.md `### R5.10b`)
  - [x] R5.10b slice 2: SWAR group probe (D963), entry API, `retain` / `iter_mut` / `values_mut`, R5.10c review nits
        (branch r5-10b2; r5-alloc-collections.md `### R5.10b` slice 2, D-C290)
  - [x] R5.10b slice 3: Entry soundness fix, `drain` / `extend` (Map + Set), `scripts/bench_collections.py` P1
        rows vs Rust std / hashbrown / unordered_map (branch r5-10b3; r5-alloc-collections.md `### R5.10b` slice 3)
  - [ ] R5.10b slice 4: fast hasher option + bench rerun, P2-P4 / C1 rows, absl twin, X3 LSP + X4 debugger views +
        X5 names test (r5-alloc-collections.md `### R5.10b` Left (slice 4); PERFORMANCE.md R5.10b)
  - [ ] R5.10 carry: generic bound on an associated type (`I: Iterator` with `I.Item = KeyValue<K, V>`) -> `extend`
        from any iterator (friction-log 2026-11-24 R5.10b s3)
  - [ ] R5.10 carry: user code cannot declare a C symbol std already declares (E0611, `QueryPerformanceCounter`);
        std clock API (`std::time::Instant`) (friction-log 2026-11-24 R5.10b s3)
  - [ ] R5.10 carry: by-value ref struct with a `&mut` field = exclusive input (E0204) + `&mut` ref struct results
        (E0902) -> consuming `Entry` methods, chained `and_modify`, `let v = m.entry(k).or_insert(0);` kept past
        its statement (E0204 today, D-C293) (friction-log 2026-11-24 R5.10b s2; lane A DF.3c)
  - [ ] R5.10 carry: `iter_mut` item `kv.key` read (per-field loans, E0202) + `for` over a non-Copy rvalue iterator
        without `move` (E0205) (friction-log 2026-11-24 R5.10b s2)
  - [ ] R5.10 carry: generic `T fails E` result shape not registered on substitution -> E9000 (friction-log 2026-11-24 R5.10b);
        then `Map.try_insert(..): V? fails AllocError` + `try_get_or_insert`
  - [ ] R5.10 carry: `char` (built-ins with `==`) conform to `ops::Eq` (friction-log 2026-11-24 R5.10b)
  - [x] R5.10c slice 1 `std::collection::Set<T: Hash + Eq>` on `Map<T, Present>` + R5.10b review shoulds
        (branch r5-10c; r5-alloc-collections.md `### R5.10c`, D-C289)
  - [ ] R5.10c slice 2 (with R5.10b slice 3): bench project vs hashbrown / absl / unordered_map, Set rows
        (r5-alloc-collections.md `### R5.10c` Left)
  - [ ] R5.10 carry: std `Clone` interface -> owned `Set` union / intersection / symmetric_difference
        (friction-log 2026-11-24 R5.10c)
- [ ] Shared ownership (spec §6 / §375, user 2026-11-21 "do what's best"): `Shared<T>` single-thread refcount
      (non-atomic, never `Share` / `Transfer`), explicit `.clone()`, no hidden count ops (rule 7), `ref struct` /
      linear `T` rejected (D113); `Weak<T>` via `.downgrade()` / `.upgrade(): Shared<T>?` (cycle story; leaks
      stay safe, K11). Payload read-only through `&`; mutation via `InteriorMut<T>` (H4.1). Check: count IR only
      at clone / drop, leak + cycle + upgrade-after-free tests, ASan. Thread-safe `AtomicShared<T>` /
      `AtomicWeak<T>` = threads phase. Names = lead default, user may overrule.
- [ ] F1 interpolation handlers (`string-format.md` F1): sealed std handler set (Writer, Buffer.try_write,
      String.format / append, lazy assert), C#-subset numeric formats checked at compile time (D610-D614).
      Check: .NET-invariant output vectors, 0 allocations for Writer / Buffer, every-hole-evaluated side-effect tests (D608)
      (F2 user `Format` / handler interfaces: after spec §11 interfaces)
      (core done R5.9a: Writer, Buffer.try_write, int / bool / char / text holes, D614 E0125; notes
      r5-alloc-collections.md `### R5.9a`; R5.9b floats + `F[n]` done `float-fmt`; next R5.9c `E e G`)
- [x] V0 `params` variadics (`docs/architecture/variadics.md` V0, D615-D621, D624): last param `params x: Slice<T>`,
      call site builds stack array, explicit slice pass-through, LSP signature help. Check: variadics.md
      verification (0 / 1 / N, `own T` order, no allocator calls in IR); C variadic calls = V1 with C interop M3
      (core done R5.8a, tooling R5.8b: fmt-cx, tree-sitter + Zed pin, LSP hover / signature help, fuzz seeds;
      notes r5-alloc-collections.md `### R5.8a` / `### R5.8b`; `own T` order = debt R5.8a)
- [ ] `Store<T>` / `Handle<T>` (spec §6 Handles; Rhift R5-2): checked handle store, generation-exhaustion tests (rhift-design.md §7)
- [x] Rhift G1 gate needs: R5-1, R5-3, R5-4 (rhift-design.md §7) met at R5.7 (Allocator / AllocRef / Arena,
      ArrayList, String; D840 soundness fix R5.7b)

## R5c General collections + slice algorithms (user 2026-11-23; before G1; lane C after R5.10c) — design: `docs/architecture/collections-r5c.md`
Perf + DX bar on every step (doc section "Perf + DX bar": P1-P6 vs best-in-class, X1-X5, C1-C2; D-R5c.9 decided).
API style decided by user (D-R5c.1-8: C# literals, `.freeze()`, entry / `get_or`, lazy chains; no Guava immutable
types / builders / out-params). Open calls D-R5c.10-20 = user review.

- [ ] R5c.1 language seam: sealed std methods on built-in types, bounded members + conditional conformance, misuse hints
      (+ flip S1.9b free fns `slice::eq / starts_with / ends_with / find`, `string::starts_with / ends_with /
      find`, `std::ascii::*` to methods, D-C284; friction-log 2026-11-24)
  - [x] slice a: sealed std methods (`fn Slice.first`, `fn SliceMut.reverse`; user -> E0415), r5c-1
  - [ ] slice 2: (b) bounded members + conditional conformance, (c) X2 notes / hints, S1.9b flip, LSP, rekey check
- [ ] R5c.2 slice + Order basics, ArrayList retain / dedup / drain, ArrayList perf bench debt
- [ ] R5c.3 sort family (driftsort / ipnsort ports, `sort_by(_key)`, `select_nth_unstable`)
- [ ] R5c.4 `Deque<T>` ring
- [ ] R5c.5 `BinaryHeap<T>` + `ops::Reverse<T>`
- [ ] R5c.6 `InlineList<T, N>` (fixed capacity, never allocates)
- [ ] R5c.7 `BitSet` + `FixedBitSet<BITS>`
- [ ] R5c.8 phase end: gates, security review, bar table re-run, bump

## R5d Iteration, collection literals, ordered + frozen (before S2, may run beside G1) — design: `docs/architecture/collections-r5c.md`
- [ ] R5d.1 `std::iter` adaptors (map / filter / zip / ...; O2 = hand loop)
- [ ] R5d.2 collection expressions `[1, 2, ..xs]` / `["a": 1]` (language)
- [ ] R5d.3 `OrderedMap<K, V>` B-tree core
- [ ] R5d.4 `range`, `OrderedSet<K>`, set algebra (Set + OrderedSet)
- [ ] R5d.5 entry API, `get_or`, `retain`, `drain`, `extend` on Map + OrderedMap
- [ ] R5d.6 `SmallList<T, N>` (inline, spills)
- [ ] R5d.7 `.freeze()` -> FrozenList / FrozenSet / FrozenMap (perfect hash)
- [ ] R5d.8 phase end

## R5e Guava extras (after G1, low priority) — design: `docs/architecture/collections-r5c.md`
- [ ] R5e.1 MultiMap, R5e.2 MultiSet, R5e.3 BiMap, R5e.4 Table, R5e.5 phase end

## R6 OS layer (C interop M3a-c first) — split R6a (minimum for fmt + compiler) / R6b (rest), see Order

- [x] V1 calls to C variadics = spec §14 C variadic imports (no implicit promotion, E0870 / E0871;
      `variadics.md` defers to it). Check: printf c_int / f64 / pointer Win + Linux, f32 / bool / slice -> E0870
- [ ] Embeddable libraries (design `docs/architecture/embeddable-libraries.md` + spec amendment first; lesson from
      Rhift + C3 stdlib: load-time dbghelp, process-wide crash hooks, two stdlib copies in one host):
      std layered internally per spec §16 (one public `std` root; allocation-free parts pull in no
      allocator/OS); no global side effects in library code (no static ctors,
      no handlers); panic/alloc/log as host hooks (`crux_rt_*` C symbols, amendment §1 rule 4; H8 reuses them);
      static/dynamic lib for C hosts with hidden std symbols (`@link::visibility`, H6) (no
      clashes between two Crux libs + Crux host); Crux-to-Crux = one std copy at final link; gate links 2 libs +
      host into C and Crux programs, checks imports, symbols, handlers untouched
- [ ] No-libc runtime option (lead 2026-11-21, after vendored C step 6c + extern C; design doc first): programs
      with no C dependency link no C runtime: Linux = raw syscalls + own `_start`, static, no libc; Windows =
      kernel32 / ntdll only, no ucrt / vcruntime. Own minimal startup (args, env, TLS init, stack probes
      `__chkstk`, mem* intrinsics via vendored compiler-rt builtins), panic / debug traces unchanged. libc linked
      only when a vendored lib or user `extern C` needs it (from `links` closure). Check: hello world imports =
      kernel32 only (Win) / no DT_NEEDED (Linux), size gate beats C twin, H1 traces + sanitizer builds still work
      (sanitizers may force CRT -> documented), full ctest both modes.
- [ ] Vendored C library pipeline (for wrapped std engines, `docs/architecture/std-standards.md`): pinned
      sources, prebuilt static libs per target shipped in toolchain (users never compile C); symbol prefix/rename
      for ELF + COFF (AWS-LC native prefix; own rename step for curl/nghttp2/...); gate links 2 Crux libs + host
      with its own OpenSSL/curl, no clashes; C over C++ deps (no C++ runtime/exceptions in std)
  - [x] Design doc `docs/architecture/vendored-c.md` (D-C3-D-C9; 8 steps, each with its check)
  - [x] Step 1 pipeline + zlib-ng host triple (`vendor_c.py`, ctest `vendor-zlib-ng`, D-C10-D-C12)
  - [x] Step 2 two-pass rename + `--check-symbols` (COFF + ELF, D-C13-D-C15)
  - [x] Step 3 clash gate (ctest `vendor-clash`, Win COFF + Linux ELF) + API-only public prefix header (D-C16-D-C17)
  - [x] Step 4 slice 1: AWS-LC libcrypto, native prefix, no-asm, smoke + OpenSSL-stub clash (ctest `vendor-aws-lc`, D-C18-D-C23)
  - [x] Step 4 slice 2: AWS-LC libssl, still no-asm (C++ inside the prefixed namespace, D-C24) + upstream `crypto_test` / `ssl_test` (ctest `vendor-aws-lc-upstream`)
  - [x] Step 4 slice 3a: slice 2 review carry (anchored bssl namespace match, MSVC STL `.drectve` CRT pins stripped + refused, ctest `vendor-cxx-check`)
  - [x] Step 4 slice 3b: AWS-LC asm (Windows NASM + Linux perlasm / s2n-bignum), perf A/B vs no-asm, default (D-C25)
  - [x] Step 5: curl + nghttp2 + c-ares, own rename, curl on prefixed AWS-LC (Windows; ctests `vendor-{nghttp2,c-ares,curl}`, D-C26-D-C30; Linux configs + upstream suites = debt)
  - [x] Step 5 review carry: per-library `allowed_undefined`, curl CA default = Windows roots + offline TLS smoke (D-C31), recipe LF
  - [x] Step 6 slice 1: install layout `lib/crux/vendor/<lib>/`, `vendor_c.py stage`, link.cpp link inputs + notices (ctests `vendor-link`, `vendor-install`, D-C32)
  - [x] Step 6 slice 2: cruxc wiring (module `links` metadata -> link line + `<out>.THIRD_PARTY_NOTICES.txt`; non-vendored line unchanged; ctest `vendor-cruxc-link`, fixture module until extern C, D-C33-D-C35)
  - [ ] Steps 6-8 (`vendored-c.md` Steps):
        toolchain shipping + link, targets + reproducibility, supply chain
  - [ ] Step 6c dead code out (lead 2026-11-21, user asked "only link what is used"): today archive-level only
        (unused vendored lib = absent; used lib -> linker pulls whole objects), no linker GC (lld-link /DEBUG
        implies /OPT:NOREF; ld.lld no --gc-sections), Crux objects not split per function, std source compiled
        whole. Fix: link `/OPT:REF /OPT:ICF` (also with /DEBUG) + `--gc-sections --icf=safe`; vendored C
        `-ffunction-sections -fdata-sections` on COFF too; Crux codegen function / data sections + internal
        linkage for non-exported fns; emit only reachable std fns (also cuts compile time); runtime `panic.o`
        (linked whole today) -> archive / per-function sections. Principle (user 2026-11-21): pay only for what
        you use: hello world = print path + minimal runtime, zero vendored C, no unused std. Check: size gate
        hello world <= C twin (same toolchain, same CRT) + llvm-nm symbol list pinned (no std / vendored
        extras); zlib-using program: unused vendored fns absent; debug info still valid, perf-gate counters,
        no runtime regression.
        [x] slice 1 (`c-vendor-6c`, D-C38 carry, D-C39): measured: linker GC was already on (explicit
        /OPT:REF beats /DEBUG's NOREF; Linux --gc-sections), runtime + vendored already per-function
        sections; hello world = C twin 114688 B, only `main` from Crux. Pinned: explicit /OPT:ICF,
        Linux --icf=safe, ctest `link-size` (symbols via map, size <= twin, unused vendored fn out).
        [x] slice 2 (`c-vendor-6d`, D-C40): one section per Crux function (COFF nodeduplicate COMDAT,
        ELF `.text.<fn>`, Mach-O none: subsections_via_symbols), internal linkage was already on;
        multi-std program keeps only the reachable set at O0 + debug (ctest `link-size` case 4).
        Deferred (D-C40, debt row `vendor | 6c slice 2 (D-C40)` in docs/hardening-debt.md):
        [ ] data sections for Crux globals (literals of dropped fns stay)
        [ ] `.llvm_addrsig` (no C API setter -> Crux code never ICF-folded on ELF; C++ shim / LLVM patch)
        [ ] reachable-only std emission (exe already GC'd; compile time only -> P2 frontend)
  - [x] Step 7 targets + reproducibility (`c-vendor-7`, D-C41): x86_64 windows-msvc + linux-gnu; ctest
        `vendor-repro`: zlib-ng two cold builds under different parents -> archive + headers + notice
        byte-identical; cruxc release / O0 / debug exes + notices byte-identical (Windows debug: same-path
        cold rebuild, exe + PDB). Gate mirror fix first (`.crux-git-dir`, G4 editor-manifests).
        `vendor-repro-net` (slow): aws-lc (asm) + nghttp2 identical Win + Linux, c-ares + curl Win.
        Open (debt rows `vendor | step 7 (D-C41)`): c-ares / curl Linux legs, Windows debug across
        paths (PDB absolute paths), aarch64 when the target lands.
- [ ] `P0007 stack overflow` runtime handler (Windows vectored handler, Linux sigaltstack), best-effort location;
      executables only, opt-in; never installed by a library
- [ ] Error-return traces (spec §8): per-thread buffer on try/err paths, on in debug/fast-dev, printed by
      `crux test` + `std::debug::error_trace()`; symbolized out of process (H1.6)
- [x] Lock entries validated (reachable) before loading (audit #13; R6a, D-C1, `r6a-tooling.md`)
- [x] extern C bool round-trip tests C->Crux and Crux->C, both triples (R6a IR-level until M3, D-C2) (Crux args `i8 zeroext` / results
      `zeroext i1`, step 6b; MSVC dirty-upper-bit exposure)
- [ ] ASan "C twin" (H1 D84): a C `extern` heap overflow called from Crux under `--sanitize=address`, report
      names the Crux caller file:line (H1.5 used the test-only `CRUX_INTERNAL_RUNTIME_FAULT=heap-overflow`)
- [ ] C ABI imports/exports (M3; steps `docs/architecture/r6a-os-interop.md` Steps)
  - [x] R6a.1 `extern C fn` / `export C fn` + `c_*` scalars (`r6a-1-extern`, D-C234-D-C235): E0603 / E0608 /
        E0609 / E0610 / E0611 / E0830, C-conv sigs `src/lowering/c_abi.cpp`, ctest `c-scalar-twins` (D-C2 port),
        manual ch17, M3a "partial". Linux twin leg = debt (G4)
  - [x] R6a.2 io core + exit: [x] 2a `std::io` Error / Read / Write / std streams / write_all / read_to_end +
        `process::exit` (`r6a-2a-io-core`, D843, Win32 + POSIX backends, pipe round trip, link-size io-only
        case, manual ch20); [x] 2b Windows console WriteConsoleW + utf16 / WTF-8 + fault shim
        (`r6a-2b-console-utf16`, D845, `std::string::utf16`, ctest `std-os-fault`)
  - [x] R6a.3 args + env + cwd (`r6a-3-args-env`, D846): `std::ffi` OsString / OsStr, `std::env` args /
        var_os / current_dir, Win own cmdline split (vs CommandLineToArgvW oracle), POSIX argv + SIGPIPE
        startup hooks only when std::env / std::io imported (hello world unchanged), link-size args case
  - [x] R6a.4 path + fs: [x] 4a `std::path` PathView / Path + [x] 4b `std::fs` File / read_file / write_file /
        write_atomic / remove_file (`r6a-4ab-path-file`, D847-D848, 48 Rust path vectors, fs kinds in
        io::ErrorKind, Win long paths verbatim, fault-shim fs leg, link-size fs case); [x] 4c metadata / exists /
        canonical / absolute / create_dir_all / read_dir / remove_dir, write_atomic keeps mode, relative long
        paths (`r6a-4c-fs-dirs`, D849, test_fs_dirs); [x] 4d fault pass (`r6a-4d-fault-pass`, D853
        device_error, shim read faults + stdout faults + ASan leg, test_fs_faults)
  - [x] R6a.4e IO DX (user 2026-11-23, lane B after 4c, before R6a.5 / S1 slice 8): `io::print` / `println` /
        `eprint` / `eprintln` taking `$".."` (handler -> stack buffer -> stream, no heap, `fails io::Error`);
        `main` may return `fails` (`try io::println(..)` one line); `Write.write_str(StringView)` (no `.bytes()`);
        `io::BufWriter` over any Write (line flush for stdout, flush on drop + exit); `stdin().read_line(&mut String)`
        (+ `lines()` after DF.3). Check: doctested manual ch20 rewritten around print, perf print loop vs C
        printf, hello world link-size unchanged when print unused, fault shim on print path.
        [x] slice 1 print family + write_str (`r6a-4e-io-dx`, D850, checker `print_statement`);
        [x] slice 2 main `fails` (D851), BufWriter, read_line, perf vs printf, closed-stdout test, manual
        common tasks (`r6a-4e2-io-dx`; rest in debt `R6a.4e s2`)
  - [x] R6a.4f Fast println (lead 2026-11-23, rule 9(c)): plain `println` 1M lines to a file = 1842 ms vs C printf
        96 ms (syscall per line). Global buffered std stdout: line-buffered on a console, block-buffered on file /
        pipe (C rule); flushed at exit (incl. `main` err + `process::exit`), before `eprint*`, before `read_line`.
        + R6a.4e s2 nits (description() self type, LineWriter tail, exit drops BufWriter docs). Check: plain
        println <= ~1.2x C printf to file; console output still line-timely; interleave stdout/stderr test.
        Done `r6a-4f-fast-println` (D852, runtime `stdout.c` + std::io global buffer): println 1M lines
        26 ms (C printf 102 ms, Rust locked stdout 1998 ms); `process::exit` skips drops, so a live
        `BufWriter` loses held bytes (the global stdout buffer is flushed); notes `### R6a.4f`.
  - [x] R6a.5 R6a-I end (`r6a-5-phase-end`, 0.4.1): security review args / env / path / fs / io (Windows
        non-WTF-8 paths refused, `=` env names unset, write_atomic onto a symlink; test_os_boundary_security),
        perf read_file / write_atomic vs C++ / Rust (notes), manual ch21 "OS and files" + stdout-next-to-C
        section. Sign-off (manual): run a `println` program in a console window, then piped through
        `more`; lines show at once in the console, all text arrives through the pipe.
  - [x] R6a.5 fix-g3 (`fix-g3-main`): G3 on main green again: W1b constant GEP on a global (std::io
        out_flush) spelled alike by both sinks, DF.1a-stale E0901 rows, env name D855, symlink row not silent.
  - [x] R6a.6 `c struct` / `c union` by value: [x] slice 1 Win64 + i128 (`r6a-6-cstruct`, ctest `c-struct-twins`
        73 generated shapes both ways O0 + O2 + IR shape vs clang; other targets E0609); [x] slice 2 SysV x64 +
        Win64 i128 result + linux-gnu twin leg (`r6a-6b-sysv`, 84 shapes + reg exhaustion, run Windows + Linux,
        IR vs clang on 3 x86_64 targets); [x] slice 3 AArch64 (`r6a-6c`, AAPCS64 HFA / HVA incl
        f16 / bf16 / Simd, Apple + Windows ARM64, IR vs clang on 3 arm64 targets + clang -c of the
        module; no run leg = debt; SysV Simd record E0609 fix)
  - [x] R6a.7 M3b types + callbacks: [x] slice 1 `extern C fn(T): R` + export / extern C fn values + C-conv
        indirect calls (`r6a-7-callbacks`, D-C239, ctest `c-callback-twins`, manual ch17); [x] slice 2 nullable
        `T*?` / `(..)?` at the C boundary (`r6a-7b-ctypes`, null-niche Coerce row); [x] slice 3 7b `c opaque` /
        `c enum` (`r6a-7c-opaque-enum`, D-C240, E0604 / E0605 / E0607); [x] slice 4 7c `extern C let / var` + dllimport (`r6a-7d-extern-data`, D-C241, E0601 / E0602, ctest `c-data-twins`)
  - [x] R6a.9 `crux bind-c` (C header -> Crux module, D984 / D985): [x] 9a core: CLI, libclang loaded at run time by
        bind-c only, functions / scalars / structs / typedefs / pointers, include-root + name trust (`r6a-9a-bind-c`,
        D-C251 / D-C252, ctest `bind-c`); [x] 9b enums / unions / opaque / fn ptrs / macros / bit-fields / record arrays / handles as `distinct` (`r6a-9b-bind-c-kinds`, D-C253, per-target goldens + layout parity); [x] 9c manifest +
        skip report + cache key (`r6a-9c-bind-c-manifest`, D-C254 / D-C255, manifest / skip goldens, hit / miss, malformed-manifest table); [x] 9d real SDKs (`r6a-9d-bind-c-sdks`, D-C256 / D-C257, ctest `bind-c-sdk`: Vulkan + Windows.h 0 layout diffs, window + vkCreateInstance run); [x] 9e `[c-import]` + trust seeds (slice 1 done `r6a-9e`: manifest tables -> build-time bind-c, check / LSP from cache, D985 manifest rejects, ctest `c-import`, D-C286 / D-C287; slice 2 done `r6a-9ef`: hover "C import from <header>" marker + go-to-def test, D790; slice 3 done `r6a-9e3`: `crux.lock` `[[c_import]]` rows + `--locked` drift, `crux bind-c --vendor`, `system_include` / `${NAME}` env roots / `clang_builtins`, SDK sample `crux.toml` project + LSP test, hostile seeds `tests/fuzz/bind_c` + `--timeout` watchdog, D791-D795; left as debt rows `R6a.9e` / `r6a-9e3`: completion detail, libclang crash, pre-open VFS)
  - [x] R6a.9f C string literals + owned C strings (user 2026-11-23: tests write `let app_name: c_char[5] =
        [99, 114, 117, 120, 0]` - no way to pass a literal to `const c_char*`; wants a `_bstr_t("Test")`-like helper).
        Defaults (D-C262, user review): `c"crux"` literal -> `CStr` (static, NUL appended, interior `\0` = compile
        error), `.ptr(): const c_char*`, `.len()`, `.bytes()`; `w"crux"` -> `WStr` (UTF-16, NUL-terminated,
        `.ptr(): const u16*`) for Win32 `*W`; owned `std::ffi::CString.from(s: StringView) fails NulError` /
        `StringView.to_cstring()`, `.as_cstr()`, and `WString` twin (reuse std::string::utf16 wide buffer). No
        implicit String -> pointer conversion (explicit `.ptr()`, spec rule 11). Rewrite tests/bind_c sdk_main.cx +
        test_bind_c.py byte arrays, Rhift-facing samples. fmt-cx + C++ fmt + LSP tokens + Zed grammar learn `c""` /
        `w""`. Check: literal bytes test (NUL, escapes, UTF-8, interior NUL E-code), printf / vkCreateInstance
        run with `c""`, CString round trip + NulError, conformance rejects (`c""` to `StringView` no coercion),
        manual 03-types + interop section. Lane D, first. [x] slice 1 literals: lexer (C++ + fmt-cx) `c""` /
        `w""` -> compiler-known CStr / WStr, `.ptr()` / `.len()` / `.bytes()` / `.units()`, E0010 interior NUL,
        bind_c tests on `c""` / `w""`, tree-sitter, spec + manual 03 / 17 (`r6a-9f-cstr`, D-C270..D-C273, conformance
        `test_c_string_literals`); [x] slice 2 owned `CString` / `WString` (`from` fails NulError, `try_from_in`, `ptr` / `len` / `bytes` / `units`; `r6a-9f2-cstring`, D-C275 / D-C276, conformance `test_owned_c_strings`); [x] slice 3 `as_cstr` / `as_wstr` / `to_cstring` / `to_wstring` (`r6a-9ef`, D789, D-C271 closed by D785, conformance `test_c_string_views`; Failing sweep / ASan = debt row).
  - [x] fix W0701 false positive (user 2026-11-23): `///` above `pub interface Eq` warns "not directly above an
        item": src/doc/doc_comment.cpp attach_doc_comments maps fns / consts / aliases / globals / structs / enums only,
        never interfaces + requirements (Interface has `doc`), likely also c union / opaque / extern / conformance
        blocks. Map every documentable item kind. Check: RED test fails on old code; 0 W0701 over stdlib/std;
        LSP hover + doc gen show interface + requirement docs. Lane D after R6a.9f. Done `r6a-9f2-cstring`: interfaces / requirements / associated types mapped, stdlib 305 -> 0 W0701, doc JSON + HTML interface pages, requirement hover (interface-name hover = debt row).
  - [x] R6a.9g byte literals (user 2026-11-23: tools/fmt-cx/lex.cx compares `c == 0x5F`; `'a'` is `char` (u32) so
        `u8` compares need `as u8`). Defaults (D-C280, user review): `b'a'` -> `u8`, ASCII + `\n \t \r \0 \\ \'
        \xNN` only, non-ASCII = compile error; `b"..."` -> static `Slice<u8>` (any `\xNN`). C++ lexer + fmt-cx
        lexer + C++ fmt + LSP tokens + Zed grammar. Check: literal value tests, reject table, corpus diff 0, fuzz
        seeds, manual 03-types. Lane D after R6a.9f, before 9e; S1.9b then uses it. Done `r6a-9g-bytes`
        (D-C280..D-C283): `b"..."` = embed-bytes node, `b'\xNN'` any byte, LSP hover, fmt-cx lex.cx on `b'x'`.
  - [x] R6a.8 link inputs: `crux.toml [target.<name>] libraries` -> link line (bare names, D988) + `@link::name` on extern / export C items (`r6a-8-link-inputs`, D-C242 / D-C243, user32 `MessageBeep` twin, rejected-name table + mutant, cache key)
- [ ] C ABI imports/exports rest (M3; incl. `i128` / `u128` twin call test vs clang `__int128`, int128.md D46), `std::io` errors, `std::fs::file_size_utf8` + conformance + fault injection
- [ ] Path/PathView, files, buffered I/O, env, args, time

- [ ] C header import tool (SDL3, Vulkan, OpenGL, platform APIs), C callbacks; imports keep calling conventions (H6),
      packed / aligned / bitfield records (H3), `_Atomic` as `Atomic<T>` (H4); generated headers + ABI manifest
      emit layout attrs + `_Static_assert(offsetof ...)` (amendment §6 rule 7)
- [x] Rhift need R6a-3: `os::WaitHandle` (owned Win32 HANDLE / fd, `wait(timeout)`) for waitable swapchains + host loops (rhift-design.md §7) **G1 gate** (done g1-rows-b: std::os WaitHandle, D891-D893)
- [x] Rhift need R6a-5: panic reachability gate for `export C` entries (`--deny-panic-from`, allowlist with reasons) (rhift-design.md §7) — done `r6a-6c`: E0613 names the chain, `--panic-allowlist` `name: reason`, D1004-D1009
- Rhift G1 gate needs (P, already planned): R6a-1, R6a-2 (rhift-design.md §7)

## H8 Freestanding + bare metal (after R6, before H9 / G) — design: `docs/architecture/freestanding.md`, spec: amendment §1

Doc saved 2026-11-23 (planner): steps H8.1, H8.2a / b, H8.3-H8.7. Needs H5.1-H5.2, H6.1, H6.3-H6.5, H7.0b; H8.2a
may start early. aarch64 / riscv64 QEMU legs run in WSL (qemu-system-aarch64 / riscv64 installed 2026-11-23).
D-H8.1..12 in doc.

- [ ] H8.0 [O] Design doc + feasibility audit: triples, lld ELF / PE32+ EFI, QEMU + OVMF on Win + Linux,
      compiler-rt builtins per target (soft float), std layering from the R6 embeddable step
- [ ] H8.1 [O] Profiles `none-x64`, `none-arm64` + knobs (`red_zone`, `float`, `code_model`, `relocation`;
      `src/codegen/emit.cpp:65-70` + `emit.hpp:14` profile-driven), `family("freestanding")`, E0813 / E0816.
      Check: TM attrs per knob; objdump: no red-zone use, no SSE in soft-float build
- [ ] H8.2 [O] Runtime hooks `@runtime::entry/panic/allocate/deallocate/reallocate`, hosted panic override, library
      rejection (E0810-E0814), freestanding runtime variant (split `runtime/panic.c`). Check: override test;
      test per error code *(RO.5 delivered hosted `@runtime::panic`, `std::panic::set_hook`, `E0810` exe-only &
      uniqueness checks; remaining hooks/freestanding split stay open)*
- [ ] H8.3 [O] QEMU harness (ctest label `freestanding`; QEMU absent -> skip with reason, skip != pass): x86-64
      serial via port-I/O asm, aarch64 virt PL011 via volatile; exit via isa-debug-exit / semihosting
- [ ] H8.4 [O] `uefi-x64`: PE32+ EFI app, `efiapi`, ConOut hello under OVMF. Check: QEMU output
- [ ] H8.5 [O] `none-riscv64` (rv64gc; per-target `direct_result_leaves`, P1 line). Check: QEMU virt UART run
- [ ] H8.6 [O] Spec M7 freestanding example: small kernel (IDT + `interrupt` timer, atomics in ISR, bump allocator
      via hooks, `new`); manual chapter "Bare metal" doc-tested under QEMU; security review (hooks); phase end
- [ ] H8.7 Two-ends gate (user 2026-11-21: one language from OS internals to user apps): every later phase end
      builds the H8.6 kernel (QEMU) + an app sample (HTTPS CLI now; GUI app after H9) from the same std, records
      size + build time + std modules linked; kernel links no OS / alloc tier; a feature that adds hidden runtime
      (allocation, executor, unwinding, static init) to the kernel build fails the gate

## H9 Native-app interop (after H8, before G) — design: `docs/architecture/native-interop.md`, spec: amendment §8.2-8.5

- [x] H9.0 [O] Design doc: varargs ABI per target, dylib API, COM + ObjC binding-tool modes, Block ABI (`h9-0-doc`,
      D-C65-D-C77; slices H9.1a-H9.5b in native-interop.md Steps, Win / Linux first; Rhift H9-1..H9-4 answered)
- [x] H9.1 [O] C variadic imports (E0870 / E0871; = R6 V1, D-C65). Check: printf / snprintf twins Win (UCRT) + Linux (glibc)
- [x] H9.2 [O] `std::dylib` (unsafe open / symbol, loans, safe search, E0872). Check: symbol outliving library
      rejected; load / call / close; no current-directory search
- [x] H9.3 [O] COM: binding-tool COM mode, `Com<T>`, HRESULT -> `fails`, Crux-implemented interfaces. Check (Win):
      WIC decodes a PNG via `CoCreateInstance`; WIC consumes a Crux `IStream`
      (h9-3: H9.3a overlays, H9.3b `bind-c --com`, H9.3c `Com<T>` / HResult / ole done, WIC PNG decode + D3D12 WARP
      pass; h9-6: Bstr done (bind-c-com IText twin: round trip, leak trace, NUL / null). Carried: H9.3d
      Crux-implemented objects + "WIC consumes a Crux IStream" -> after H6.1, row below)
      + (lead proposal 2026-11-22) `Bstr` owner type: length-prefixed UTF-16 from `SysAllocStringLen`, drop ->
      `SysFreeString`, null = empty, embedded NUL kept, borrows as `Utf16View`; [in] = caller-owned borrow, [out] =
      callee-allocated, caller frees (binding tool maps both). Check: BSTR round trip through a COM method, leak
      trace, embedded-NUL and null cases
- [ ] H9.3b [O] (lead proposal 2026-11-22, backlog: no G1 / Vortex need) COM automation types: `Variant` /
      `PropVariant` safe wrappers (VARTYPE tag checked on read, drop -> `VariantClear` / `PropVariantClear`),
      `SafeArray<T>` owner + scoped access guard (`SafeArrayAccessData` / `UnaccessData`, bounds from the descriptor),
      binding tool maps them; `IDispatch` late binding later. Check (Win): WMI query (`IWbemClassObject::Get`),
      Shell `IPropertyStore` read, SAFEARRAY round trip, VT mismatch -> error not UB, leak trace
- [ ] H9.8 [O] (backlog, user ask 2026-11-23; spec §14 lists C++ interop deferred; renumbered from duplicate H9.5 per D-GX.17) C++ interop via generated shim
      (cxx / autocxx model, not direct ABI): `[cpp-import.<name>]` in crux.toml -> bind-c C++ mode (libclang) emits a
      C++ thunk TU (`extern "C"` wrappers, compiled with clang, linked in) + Crux decls. Classes = opaque owners
      (ctor -> constructor fn, dtor -> drop; C++ objects never bitwise-moved: heap or pinned, since C++ moves run
      code), methods / overloads -> distinct names, exceptions caught in the thunk -> `fails CppException`,
      templates only for instantiations listed in config, std::string / vector / span bridged by copy or view.
      No direct Itanium / MSVC mangling, vtables or inheritance (needs clang inside the compiler: conflicts with
      D984 + build speed). Deps: R6a.9 + 9e, H9.3 patterns. Check: Jolt or similar C++ lib round trip, exception
      -> fails, dtor once (trace), both triples
- [ ] H9.4 [O] Objective-C runtime, generated sends, `Id<T>`. Check (macOS host): NSString round trip, Crux
      subclass method called by Foundation; stays open (never claimed) until a macOS host runs it
- [ ] H9.5 [O] Blocks ABI (stack / global / heap from `own Fn`). Check (macOS): `dispatch_sync` + NSArray
      enumerate with captured state
- [x] H9.3e [O] user overrule 2026-11-25 (lane C, before H9.6): D-C338 -> safe COM method calls on `Com<X>`
      (`com.Method()`, no `unsafe` block); close the forgery hole another way (interface structs not
      constructible / writable from safe code, only bind-c output + `Com<T>` hold them). Design note first.
      (h9-6: sealed structs + unsafe `com::Interface` + SAL / MIDL proofs, D-C352..D-C357; native-interop.md
      `### H9.3e safe`)
- [x] H9.6 [O] Win / Linux phase end (H9.1-H9.3; gate for HX2 / G1): security review (dylib search, binding
      inputs) + reviewer high + gates (h9-6: phase-end work done = std system-lib table, Bstr, one-over bound
      tests, manual ch. 25, H9.6 debt rows fixed / routed, gates; native-interop.md `### H9.6 Win / Linux phase
      end`. Tick after H9.3e lands (user overrule orders H9.3e first): re-review its delta + ch. 25 safe-call text)
- [x] H9.3d [O] Crux-implemented COM objects (D-C73, `com::Object<T>`, N25 / N26, WIC consumes a Crux `IStream`).
      Needs H6.1 (`extern <abi> fn` bodies in generics). Carried from H9.3 (h6-1b slice 1: generic body form +
      `f<T>` values done; slice 2 done h9-3d2: `com::Object<V, T>`, bind-c `--com-implement`, N25 / N26, WIC
      reads a Crux IStream; D-C398; native-interop.md H9.3d line; debt `## H9.3d COM slice 2`)
- [ ] H9.7 [O] macOS phase end (H9.4-H9.5): reviewer high (ObjC / Block ABI) after a macOS host run
- [ ] Rhift need H9-2: SAL annotations + vk.xml `len` / `optional` -> pointer contracts in the binding tool (rhift-design.md §7) **G1 gate** — native-interop.md D-C74, H9.3a; + D-C238 ownership pairs -> linear owners, error conventions -> `fails`, WinMD input (user 2026-11-23; G1 needs vk parts only) (H9.6 final: G1 parts met = SAL + vk.xml contracts in the manifest; open = typed wrappers H9.3a slice 2 + D-C238 slice 3, so row stays open)
- [x] Rhift need H9-3: library + symbols bundle (`Library.load_table<T>()` owning library + fn table) (rhift-design.md §7) **G1 gate** — native-interop.md D-C69, H9.2b
- [x] Rhift need H9-4: per-interface Share / Transfer in COM mode output (`unsafe impl` with SDK citation) (rhift-design.md §7) — native-interop.md D-C75, H9.3c (h9-3: overlay `[[interface]]` citations -> `X impl unsafe Share / Transfer`)
- Rhift G1 gate needs (P, already planned): H9-1 (rhift-design.md §7) — met h9-3 (D-C71 member form: C++ twin 8 B /
  56 B + D3D12 GetAdapterLuid / ID3D12Resource.GetDesc on WARP)

## GE Game-dev ergonomics (user 2026-11-22: "are we falling into Rust's borrow-checker trap?"; before HX2 / G1)

Goal: measure borrow-rule friction on real game patterns before Rhift G1, fix gaps in std / language, not by
convention. Design doc first: `docs/architecture/game-ergonomics.md` (problem, pattern list, scoring, file map).
Lane: design + corpus = lane C; std split ops = lane B (R5 core) or lane A (after R5 collections); [L] calls ->
user review.

- [x] GE.0 [O] Design doc + pattern corpus `tests/ergonomics/` (each pattern in Crux + Rust + C twins): ECS system
      (pos += vel over two stores), pairwise collision in one array (`a[i]` / `a[j]` both mut), scene graph via
      `Store<T>` + `Handle<T>`, event queue pushed by several systems, input -> camera -> render frame, particle
      pool (Uninit slots), asset cache (lookup-or-load), callback / system registry, double-buffered state.
      Score per pattern: compiles as natural code? workarounds (count + kind), `unsafe` needed?, lines vs Rust / C.
      Check: corpus builds where expected; friction table in doc; each friction -> row below or `docs/friction-log.md`
      Done `ge-0-corpus`: 10 patterns, ctest `ergonomics-corpus` 10/10 ok (7 natural.cx fail as recorded:
      E0202 x4, E0901, E0003 x2), friction table + fix rows in game-ergonomics.md, 7 friction-log entries, D-C117-D-C122
- [ ] GE.1 [O] Split-borrow std ops (spec §6 :327 'checked library operation explicitly splits'): `swap(i, j)`,
      `get_two_mut(i, j)` (fails / panics on i == j per call), `split_at_mut`, chunk / pair iteration, `Store<T>`
      pair / disjoint-handle mutable access. Check: corpus patterns 2 / 1 natural; aliasing negative tests (i == j);
      O0 + O2; sanitizer run. Lane C next after c-debt-batch12, before b2 (user 2026-11-22). One interior-mutability
      primitive (user 2026-11-22): this step lands `InteriorMut<T>` core (single-thread, not `Share`, no `noalias` /
      `readonly` through it; IR scan test) pulled forward from H4.1, and `Cell<T>` = std copy-in / copy-out wrapper
      built on it (no flag, no second primitive); manual explains both on one page. Flag statement (SR-b,
      D-C214): the one runtime borrow flag in std = `MainThread<T>` re-entry trap (R8 Globals; rules in
      game-ergonomics.md `### GE.1 interior mutability`); `Cell` / `InteriorMut` never have one. H4.1 keeps `Share` / `Transfer`
      inference. Check adds: double_buffer + pairwise_collision natural.cx flip to pass
      Slice a done `ge-1a-split`: `memory::swap<T>`, `slice::swap<T: Copy>(view, i, j)`, double_buffer natural
      (D-C123; game-ergonomics.md `## Implementation notes (GE.1a)`). Slice a2 BLOCKED (D-C124): `get_two_mut` /
      `split_at_mut` / pair + chunk iteration need `ref struct` (R4b b6-b7) + compiler-known disjoint view split.
      Slice b done (`ge-1b-cell`): `InteriorMut<T>` (std::memory, `interior` trait, no noalias / readonly on
      by-value params holding it, IR scan) + `std::cell::Cell<T>` (new / get Copy / set / replace / swap /
      into_inner; `take` -> R5) + manual ch 15; D-C125-D-C127 (game-ergonomics.md `## Implementation notes (GE.1b)`)
- [ ] GE.2 [L] Field-scoped method receivers (D-C118, user 2026-11-22, revised same day to one rule): callers in the
      method's own module see the fields `self` borrows inferred from the body (pub or not, no syntax); callers in
      other modules see only the signature: `self: &mut World` = whole value, or an optional written view
      `fn World.emit(self: &mut World.{events}, e: Event)` to export a narrower borrow (semver-stable). Adding `pub`
      never changes a same-module caller's verdict. LSP quick fix "write inferred view" on pub methods; lint when a
      pub method's written view is wider than inferred. Zero runtime cost. Steps: spec §6 amendment + design doc (view grammar, nested fields, inference
      fixpoint over recursive / mutually calling methods, interface methods, generics, LSP hover shows inferred view,
      diagnostics naming the conflicting field), then borrow engine + parser + formatter / grammars / LSP.
      General `RefCell`-like runtime flag: not planned; only if a corpus pattern still needs it after GE.2 (user review).
      The only planned runtime flag is `MainThread<T>`'s re-entry trap (D-C214, R8), not a general type.
      Check: ecs_two_stores + event_queue natural.cx flip to pass; reference model (`borrow-model`) unsound 0
- [ ] GE.3 [O] `ref struct` multi-scope pain (spec :365 one loan scope): measure in corpus; if friction, design note
      (ties to R4-14 multi-source `from a, b`). Check: system-with-3-borrows pattern scored
- [ ] GE.4 [O] Re-score corpus after GE.1-GE.3; summary table to user; remaining friction -> G1 risk list; also
      simplicity re-check of GE additions (one interior-mutability primitive, one receiver rule, split ops in std not
      language); any overlap -> simplicity-review.md; concept ledger check (D-C222): GE concepts added / retired,
      net count vs simplicity-review.md §4

## SO Std organization pass (user 2026-11-25: "just functions and files thrown about"; before G1 Rhift)

Why before G1: Rhift (then Ptah, self-hosted compiler, Vortex) is the first big std consumer; reorganize once now,
not after thousands of call sites. Nothing frozen (no compat shims). Today: 40 files, flat `std/*.cx` mixed with a
few sub-trees (`collection/`, `memory/`, `string/`, `sys/`, `win/`, `ffi/`), OS-specific code split across `os`,
`sys/*`, `win/*`, `dylib`, `process`, `env`.

- [x] SO.0 [O] **user reviewed 2026-11-25: D934-D941 accepted + time split, `std::os::windows`, gaps table,
      `main` exit-code rule** (so-0). Design doc
      `docs/architecture/std-organization.md` (planner): audit every std module + public item
      (what, who uses it, dupes, misplaced items); target tree (layers core -> alloc -> collections / text -> io / fs /
      os -> platform `sys::{windows, posix}`, `win::*`); naming rules (modules, types, methods: Guava + modern C#
      collection style, memory collections-api-style; std-standards.md quality bar); prelude / auto-import set;
      one-module-one-concept rule + module doc header rule; visibility (internal helpers not `pub`); compare
      Rust std / .NET BCL / Go std / Zig std; move map old -> new; user review list. Check: user review.
      **Call-site friction audit (user 2026-11-25):** scan every Crux call site (std, tests, examples, fmt-cx,
      manual snippets) by script for repeated conversions the callee could absorb: `.bytes()` / `.view()` /
      `.as_bytes()` / `.to_path()` / `.get()` / wrapper constructors (`PathView.posix(..)` around a literal) / `as`
      casts / `&` re-borrows / `Some(..)` wraps / `.len() as ..`; rank by count + per-API; for each: fix in the API
      (param takes `StringView` not `Slice<u8>`, small `PathLike`-style interfaces like Rust `AsRef`, literal-friendly
      overload-free constructors, return types that need no unwrap), or route a language rule to L / GE (only when
      cost stays visible: no hidden allocation, no lossy conversion; spec rule 11 filter). Before/after snippet per
      fix in the doc. Check: re-run scan after SO.2 -> counts drop, numbers in doc.
- [x] SO.1 [O] Mechanical moves by script (old -> new paths, imports, std-index, manual, tests, LSP / fmt fixtures);
      no behavior change; G1-G3 green, std-index regenerated. Done `so-1` (`scripts/std_move.py`, D942-D945, D-B1..D-B3);
      `std::win::*` move deferred to SO.1b.
- [x] SO.1b [O] `std::win::{com, ole}` -> `std::os::windows::{com, ole}` (add a row to `PATH_MOVES` in
      `scripts/std_move.py`, plus bind-c `--com` output / goldens) after lane C h9-6 merges. Done `so-2`
      (`bstr` moved too).
- [ ] SO.2 [O] API naming + dedupe + call-site friction fixes per SO.0 rules (renames, merge duplicates, hide internals); spec / manual /
      diagnostics hints (`import std::...` suggestions) updated.
      Slice 1 done `so-2`: D935 widening, D-B4 any-integer `main`, D-B5 `exit(i64)`, D936 `byte(i)`, fix 5
      (std-organization.md `SO.2 calls`, scan counts). Slice 2 done `rf1-h`: D938 `Text` + fix 7 shims, D-B8
      `&T` meets read-only bounds, D-B9 W0921 redundant-`as` lint + 37 std / tools casts dropped. Slice 3
      done `so2-h9`: D939 `pub(std)` (116 sys / internal decls, E0111), manual W0921 + 45 exit-code casts
      dropped (scripts/main_result_type.py). Left (slice 4): W0921 on tests' embedded Crux, renames / dedupe; D937
      `Bytes` blocked on compound + conditional conformance (L, D705).
- [ ] SO.3 [O] Module docs + std-index sections per layer; checker for the module doc header rule (ctest).
- [ ] SO.2b [O] Iterator adapters per std-organization.md `## Gaps` (map filter zip enumerate take skip chain
      fold collect rev; lazy, no alloc unless collect).
- [ ] SO.4 [O] Gaps pass per std-organization.md `## Gaps` (B-tree map / set, deque, heap, bitset, small-vector,
      math fns, `Instant` / clocks, fmt specs): design section first, then steps.
- [ ] SO sign-off: user reads std-index tree + one sample module.

## PK Packages + C dependencies (user 2026-11-23; after R6a.9 bind-c, before G1 Rhift) — design: `docs/architecture/packages.md` (stub)

Goal: no CMake. `crux.toml` declares Crux deps, C deps (SDK / source / recipe tiers) and build steps; cruxc builds,
caches, binds. Feeds Rhift deps (volk, Vulkan SDK, SDL-class lib, dxc shaders) and V Vortex rewrite.

- [ ] PK.0 [O] Planner expands stub -> full doc (steps + checks, trust boundary, perf gate)
- [x] PK.1 [O] Git deps + content-addressed cache + lock hashes + `--locked` / offline; workspaces
      (git deps + cache + lock checksum + `--locked` / `--offline` done RF2.c `r8-rest`; clean git
      config D-B18, `crux add --git`, `crux update` D-B19, workspaces D-B20 done `r8-end`; packages.md
      `## PK.1 Git dependencies`; checksum stat cache unmeasured -> debt row)
- [x] PK.2 [O] `[c-source]` C tier: cruxc C compile (triple + profile flags, depfile, `crux-cobj-1` cache), archive, headers -> `[c-import]` (VG G3a)
- [x] PK.2b [O] `[c-source]` C++ tier: `-fno-exceptions`, `-fno-rtti` default, static MSVC STL / libstdc++ / libc++ link (VG G3b)
- [ ] PK.3 [O] `[[build.step]]` declarative tool steps (inputs / outputs, cached)
- [ ] PK.4 [O] Recipe packages on the vendored C pipeline (prebuilt per triple, rename, notices)
- [ ] PK.5 [O] Registry (index, publish, yank, semver resolve)
- [ ] PK.6 [O] Escape hatches: `build.cx` + per-dep `cmake = {...}` (opt-in, cached, confined)
- [ ] PK sign-off: Rhift deps build from clean clone, zero CMake, Win + Linux; no-op rebuild gate; tampered
      lock / archive / path-escape fixtures rejected

## HX Hardening passes (user 2026-11-20: one before each milestone prototype)
- HX1: after R6a + S1 `crux fmt` (S1 landed first; HX1 joined all lanes on the merged tip). HX2: after H9 Win/Linux part, before G1 Rhift (light, see Order). HX3: after G2.
- [ ] HX1 / [ ] HX2: work `docs/hardening-debt.md` top to bottom: skipped gates (full G3 / G4 / G10 / fuzz on tip), review
  carries, RED proofs for soundness guards, test matrices for features built in fast mode. Planner splits into
  5-8 steps from the list. Exit: every line ticked or moved to a named later phase; concept ledger check
  (D-C222): features since the last pass state concepts added / retired, net count vs simplicity-review.md §4.
  HX1 plan: `docs/architecture/hx1-hardening.md` section 4 (one step per row; check = `scripts/debt_check.py`).
  - [x] HX1.1 [S] gates on tip (phase_end A1-B2) + debt tooling; cross-cutting tags ticked / re-tagged / moved
  - [x] HX1.2 [O] borrow soundness + RED (lane A)
  - [x] HX1.3 [O] borrow test matrices + oracle tiers (lane A)
  - [x] HX1.4 [O] checker / generics / closures soundness + matrices (lane B)
  - [x] HX1.5 [O] C interop / ABI / layout / unsafe for G1 (lane B after HX1.4)
  - [x] HX1.6 [O] std + runtime soundness + matrices (lane C)
  - [x] HX1.7 [O] tooling + untrusted input (lane C after HX1.6)
  - [x] HX1.8 [O] phase end + concept ledger + exit (all lanes merged) - G1 G8 G2 G5 + G3 Win green on tip; G4 = 7 pre-existing
    harness fails (fixed by g4-fix); G10 / B / B2 / T1-T3 not run (lead stopped reruns); HX1 exit box left open; D1017 = user call
    Exit benches (`pf1-b` 2026-11-26): T1 perf-gate-timed Win + Linux PASS; phase_bench record 2026-11-26b (10k noop x4 flag, contended);
    T2 / T3 no paired verdict: baseline 0.3.13 cannot parse the generated project (D1044) -> hardening-debt.md `## HX1 exit benches` rows (HX2)

## S Self-hosting (formatter first, then compiler; parallel lane to G; design doc first)

Needs R4 generics, R5 collections + owned text, R6 files/args/process + C interop. Bootstrap seed = C++ compiler
(stage0), kept building the Crux compiler until stage2 == stage3; then decide seed policy (frozen C++ stage0 vs
committed bootstrap artifact) in design doc.
Friction log: every S (and G) step records design pain points in `docs/friction-log.md` (what hurt, workaround,
proposed language/std change); reviewed per phase end -> spec amendments or std additions, never silent hacks.
- [x] S1 `crux fmt` in Crux: byte-identical output vs C++ formatter on whole corpus + fuzz differential; perf >= C++
  (`docs/architecture/crux-fmt-s1.md` Steps 1-9: [x] slice 1 doc + lexer skeleton `s1-fmt-doc` (ctest `fmt-cx-lexer`,
  34 files == C++ tokens, D-C42-D-C44); [x] slice 2 lexer complete `s1-fmt-2` (trivia + error codes + spans, 66 repo files + 44 snippets == C++, D-C45-D-C47); [x] slice 3 layout part 1 declarations `s1-fmt-3` (ctest `fmt-cx-layout`, 58 files + 4 snippets == C++ roles outside skips, E0002 cap, D-C48-D-C50); [x] slice 4 layout part 2 statements + expressions `s1-fmt-4` (skips gone, 59 files + 7 snippets == C++ roles (3616) on whole files, D560 scan, `T*` / `const T*`, depth cap + 17 refusal snippets, D-C80-D-C82; statement ends -> slice 5); [x] slice 5 Writer + render `s1-fmt-5` (ctest `fmt-cx-render`: 101 cases byte-equal `crux fmt` default options, 29 refusals equal, caps refuse, slice 4 carries + statement ends, D-C83-D-C86); [x] slice 6 options + safety net `s1-fmt-6` (render 74 files x 12 option sets == `crux fmt`, E0902 `failed` 6 + 3 forced trips, E0005 widths, slice 5 carries, D-C87-D-C89); [x] D-C85 fix `fmt-dc85` (annotation ends on interfaces / method-less impls, C++ + Crux); [x] 7 R5 tables `s1-fmt-7` (layout / writer / safety-net tables -> `ArrayList`, no capacity caps, load cases > old caps == C++, D-C249); [x] 8 CLI + fuzz differential `s1-fmt-8` (`fmt-cx` exe built by CMake, render 239 files x 12 option sets via the exe, CLI 27 checks, fuzz 1325 inputs 0 mismatches, E0106 place fix, D-C258); [x] 9 perf A/B + swap-in ([x] 9a `s1-fmt-9`: directive decode fix, A/B O2 fmt-cx 0.55-0.62x C++ wall, CMake O2 in Release, D-C261 swap design; [x] 9b `s1-fmt-9b` swap-in: `crux fmt` spawns fmt-cx, C++ for json / discovery / exit 2, stdin via file, `CRUX_FMT_ENGINE=cxx` oracle; size cap + write recheck; closure-capture scope fix; render 286 + fuzz 1350 0 mismatch; D-C263))
- [x] S1.8b [O] fmt-cx parse gaps (lead 2026-11-23, lane C right after S1 slice 8): `extern C fn(..)` types +
      `void*` / pointer type args (fmt-cx exit 6 today; debt R6a.4f). Then revert the R6a.4f workaround: stdout
      flush hook takes a typed `extern C fn()` instead of a `usize` via `memory::transmute` (stdlib/std/io.cx +
      runtime/stdout.c). Rule: a tool limit never shapes std. Check: fmt-cx formats io.cx + bind-c goldens == C++;
      grep 0 `transmute` in the stdout path; io tests + link-size unchanged
      ([x] slice 1 `s1-8b-parse-gaps`: type forms + scan, chained-comparison / inline / `distinct` gap fixes,
      io.cx hook typed, render 250 + fuzz 1325 0 mismatch, D-C259; [x] slice 2 `s1-8b-s2-annotations` built-in directives +
      embed, bind-c goldens in the render corpus, render 272 + fuzz 1325 0 mismatch, D-C260)
- [x] S1.9b fmt-cx dogfood cleanup (user 2026-11-23, lane D after R6a.9g, once lane C S1 slice 9b merged): `help_text()` in
      tools/fmt-cx/main.cx is one long `\n`-joined literal -> multi-line raw `"""` literal (same bytes; test pins
      `--help` output). Sweep tools/fmt-cx for other hand-rolled code std already covers (`same()` slice equality,
      byte compares, manual loops) -> use std or log the std gap in docs/friction-log.md + SX row. Rule: tools read
      like idiomatic Crux. Also (user 2026-11-23, lex.cx): text passed as `Slice<u8>` everywhere. Keep bytes only for
      unvalidated file contents + paths (may be non-UTF-8); after `check_utf8` use `StringView` for source, token text,
      names. Std first (SX): `StringView` starts_with / ends_with / find / split / byte_at / bytes, `Slice<T: Eq>` eq /
      starts_with / find (Rust `str` / `[T]` parity tests); then drop hand-rolled `starts` / `same` / `text_equals`
      loops. Std `u8` ASCII methods (Rust parity: is_ascii_alpha / digit / hexdigit / alphanumeric / whitespace,
      to_ascii_lower / upper) + R6a.9g `b'x'` literals -> no magic hex byte compares left in tools/fmt-cx.
      Also D-C263 follow-up (lead default): build fmt-cx in every config + install / package it beside `crux`, so
      shipped `crux fmt` runs the Crux engine (today only BUILD_TESTING trees have it -> C++ path).
      Check: fmt-cx tests + corpus diff 0 + fuzz 0 mismatch + fmt-cx perf no regression vs slice 9a numbers
      [x] slice 1 `s1-9b-clean` (D-C284): std slice / string / ascii free fns, fmt-cx same / starts / ascii
      sweep, help_text raw literal + `--help` pin, R6a.9g ids -> D-C280..D-C283. [x] slice 2 `s1-9b2`: D-C263
      ship fmt-cx (install beside crux, ctest `stage-install`), review nits. [x] slice 3 `s1-9b3` (D777): `string::split`
      iterator, lex / layout / writer source as `StringView` after `check_utf8` (`writer::format_bytes`). [x] slice 4
      `s1-9b4`: `word` params + main.cx names / config text as `StringView`, split line loops, @LIST / config UTF-8
      parity (crux-fmt-s1.md `### S1.9b slice 4`). Perf A/B vs slice 9a done `r6a-9ef` (PERFORMANCE.md "S1.9b check":
      0.89 / 0.81 wall, no regression). Carried to L1: drop `same` once `==` on `StringView` lands.
- [ ] S1.9d fmt A/B harness committed (scripts/, paired interleaved, perturbed-input + big-file rows) so PERFORMANCE.md
      "S1 slice 9" reproduces; S2 frontend design rule from the audit: tokens = spans into source (no per-token
      string), arena / reused buffers, lexer target >> 39 MB/s (C++ today). Lane any, after S1 slice 9b
- [ ] S2 = `## P3` (user 2026-11-27: pulled forward, data-oriented). Compiler frontend in Crux (lexer, parser, resolver, checker, borrow): diagnostics JSON identical vs C++
- [ ] S3 Lowering in Crux via LLVM C API (P1 in-process design carried over): `ir_snapshot` byte-identical vs C++
- [ ] S4 Bootstrap: stage0 (C++) -> stage1 -> stage2 -> stage3; stage2 == stage3 bytes; Win + Linux
- [ ] S5 Perf: self-hosted compiler meets P1 budgets, faster than C++ compiler on the large-project generator
- [ ] S6 LSP + project CLI in Crux; C++ tree retired to bootstrap-only (or removed per seed policy)

## DF Dogfood fixes (user 2026-11-23; lane A after R4 d6, before HX1 / H9; DF.6-DF.7 may run in lane C)

Goal: every R4d d5 friction entry (docs/friction-log.md `R4d d5`, 21 entries, 5 high) fixed or ruled out with a
reason, so the paper code (`tests/r4_paper/`) runs as the paper wrote it. Each item passes spec rule 11 first
(reuse an existing concept before adding one; feeds SA).

Design: docs/architecture/dogfood-fixes.md (calls D-DF1..D-DF9). Reviewer high + verifier on DF.1a, DF.2, DF.3a-c, DF.4a-c.

- [x] DF.0 [O] Design doc (planner): per entry -> rule 11 check, spec text, E-code plan, step; user-review calls
- [x] DF.1a [O] Arrays of non-Copy elements: storage, drop glue, store drops old, literal cleanup, `move a[i]` E0206,
      `[null; N]`, linear / result element rules
- [x] DF.1b [O] Views of any `T` + std `memory::replace` / `slice::swap` / ArrayList `as_slice` methods
- [x] DF.2 [O] Same-loan store (D128, D758) + model `store_through`
- [x] DF.2b [O] Exclusive view move-out + restore through `&mut self` (`self.rest = (move self.rest).slice(1, n)`)
- [x] DF.3a [O] `<ref T>` parse, admission + hint, storage limits, D123 `from`; deep-9
- [x] DF.3b [O] `ref type` + D124 contracts, K15, dropck K20, refs to borrow-carrying values + K8
  (slice 1 done: nits, `ref type` + D124 impl contracts + K15, D761; slice 2: K20, K8 + refs, gen, replace)
  (slice 5 done: `Fn..` implies `ref` D766-D767; slice 6 done: move-while-borrowed for any type D768;
  slice 7 done: `let rr = &r` locals D769; slice 8 done: `Self.X` loans D770; slice 9 done: `replace<ref T>` same-loan
  store at the caller D775; `&mut StringView` moved to "StringView to std source")
- [x] DF.3c [O] `slice::split_first` / `split_at` (std) + P1 / P1b as written + K16
      (slice 1 done: shared split_first / split_at D771, P1 iterators.cx as written, K16 caller rejects; slice 2
      done: unsafe split anchor `SliceMut.from_raw_parts_split` + split_first_mut / split_at_mut D772; slice 3
      done: K16a move-out across statements + restore before every exit D773, P1b `next` in iterators.cx; slice 4
      done: split items at the caller + K16b/d E0204 at the impl D774, P1b `bump_pair`, model seeds K16b-d)
- [ ] DF.3e [O] A field of a noncopyable rvalue moves out (`split_at_mut(v, 1).right`, today E0902;
      friction-log 2026-11-24 DF.3c slice 2)
- [ ] DF.3f [O] A result hint `T?` (`return f(..)`, `x = f(..)` into an optional) infers a generic `T` result as the
      payload: `return memory::replace(&mut self.v, null)` is E0102 (friction-log 2026-11-24 DF.3b slice 9)
- [ ] DF.3d [O] Owning closure bound (`F: own Fn(..)` or a no-`ref` opt-out, checked per instance) + fn pointer
      types over type parameters (friction-log 2026-11-24 DF.3b slice 5)
- [x] DF.4a [O] `linear struct` on the E0301 obligation engine + consumer rule + E0208 + spec §9; deep-12 (done `df-4a`, D-C319..D-C322)
- [ ] DF.4b [O] `<linear T>` body obligations, annotation instance bounds (debt :1283 / :1029), defer (errdefer cut, SA.8)
- [ ] DF.4c [O] Linear closures (D125, K19) + model `lin`; P4 as written
- [ ] DF.5a [O] Fn const params, `N` as value, inference from lengths, const-item args; deep-11
- [ ] DF.5b [O] Methods / impls / dtors on const-generic types + P2 as written; security review of const args
- [ ] DF.6a [O] lane C: int / char / bool methods + D126 fix, `&mut`->`&`, generic `&mut arr` -> `SliceMut<T>`
- [ ] DF.6b [O] lane C: static-call inference + message, `&expr` temp borrow, `own FnMut` callee
- [ ] DF.7a [S] lane C: `&&` split, full-type expression type args, E0101 / E0104 / E0205 notes, cheat sheet
- [ ] DF.7b [O] S1 lane after slice 8: Result `is_ok` / `is_err`, fn ptr over generic, fmt hugs last closure
- [ ] DF.8a [O] Paper without workarounds + P1b + paper rejected cases; friction outcomes filled
- [ ] DF.8b [O] Phase end: full gates, RECHECK, model gen, ASan, fuzz seeds, security review, sign-off

## SX Std developer experience pass (user 2026-11-23; lane C after R6a.9b, before HX1; std-standards.md rule 9)

Goal: every std module shipped so far is friendly and fast by default. New std steps meet rule 9 as they land;
this pass retrofits what exists. Language-level blockers -> DF / backlog rows, not std hacks.

- [ ] SX.0 [O] Common-tasks corpus `tests/std_dx/`: ~5-10 everyday tasks per module (alloc / Arena, ArrayList,
      String / StringView / utf16, fmt, io, env, path, fs, process) in Crux + Rust + Go twins; score line count +
      ceremony per task; ranked fix list (doc section in std-standards.md)
- [ ] SX.1 [O] Text + formatting fixes (String building, `$".."` into String / ArrayList<u8>, StringView ops)
      + rule 9(g): `Buffer.Writer.write` (fmt.cx:67), `Stdout.Write.write` / `Stderr.Write.write` (io.cx:121/129)
      -> short `fn T.write`; callers / docs / std-index updated
- [ ] SX.2 [O] Collections + allocators fixes (default-allocator one-call paths, iteration, common ops)
- [ ] SX.3 [O] OS fixes (env / path / fs / process beyond R6a.4e: readable errors, one-call read/write text)
- [ ] SX.4 [O] Re-score corpus; every task <= ~1.2x Rust lines or a logged language reason; perf rule 5 on the
      friendly paths; manual "common tasks" sections doctested

## SA Simplicity audit (user 2026-11-23; after S1 sign-off, before G1 Rhift)

Goal: keep the "C simplicity" half of the north star honest before Rhift locks patterns in. Feature count grew
fast (Fn / FnMut / FnOnce, `own Fn`, `&Fn`, fn-ptr thunks, `[move x]`, `params`, `unsafe interface`, multi-source
`from`); checker.cpp > 13k lines. Output = short report `docs/architecture/simplicity-audit.md` + follow-up rows.

- [x] SA.1 Concept inventory: every concept a user must learn (syntax, rules, E-codes), grouped; count vs Rust / C / Zig
      ([simplicity-audit.md](docs/architecture/simplicity-audit.md) SA.1: 129 landed, ~145 target)
- [x] SA.2 Special cases: list every std name / sealed list the checker knows (e.g. `Arena.create` `&mut` from `&`)
      -> general rule or justified exception each ([simplicity-audit.md](docs/architecture/simplicity-audit.md) SA.2: 19)
- [x] SA.3 Spec rule 11 filter over every feature added since R4; merge / cut / keep with reason (cuts = user calls)
      ([simplicity-audit.md](docs/architecture/simplicity-audit.md) SA.3 + top 5)
  Order (user 2026-11-24 "do all of the recommendations"): SA.5 lane A right after StringView slice 3;
  SA.6-SA.9 + SA.11 lane C after R5c.1 slice 3 (one lane after Thu: lane A order, before G1); SA.12 design
  first; SA.10 decided at R5d step 0.
- [x] SA.5 `CStr` / `WStr` to std source after "StringView to std source" (same template, SA.2 #2)
  (done sa-5, D785: leaf std::ffi::cstr, ref structs; dogfood-fixes.md "SA.5 done")
- [ ] SA.6 Name checks -> declarations: `fn Cell<T: Copy>.get`, `@builtin` marker for `std::memory` intrinsics +
      `Uninit` rule, handler-typed `print` rewrite (SA.2 #6, #8-#10)
- [x] SA.7 One `Describe` std interface for format holes (replaces D851 name match + `String` special path; SA.2 #7)
  (done sa-7, D-C304: `std::fmt::Describe`, String + io::Error conform; simplicity-audit.md Calls)
- [x] SA.8 (user approved 2026-11-24) Cut `errdefer` from spec §9 + grammar (unbuilt; cleanup = defer + drop + linear)
  (done sa-8, D-C307: `errdefer f();` = E0003 + note; also `crux migrate` cut, D-C305 update)
- [x] SA.9 (user approved 2026-11-24) Fn-pointer thunk restated as "`fn(A): R` conforms to `Fn(A): R`"; manual ch. 18 teaches
      `&Fn` under `&I`, one "unsafe conformance" rule (SA.3 merges) (done sa-7: `fn_conformance`, spec §11, ch. 14 + 18)
- [ ] SA.10 (user call) `params` vs R5d collection literals `f(&[a, b])`: keep one (decide at R5d step 0)
- [x] SA.11 (user approved 2026-11-24) Cut legacy `.crn` (E0115) + `impl` block (E0701) paths, drop retired E0843 row; one closure
      code split out of E0102 (done sa-7: impl block = E0003 + note D-C305, closure code E0423 D-C306)
- [x] SA.12 (user approved 2026-11-24) General "store into `&mut` param takes the value's loans" rule for `memory::replace` /
      `swap` / `Cell.replace` (SA.2 #4; borrow design first) (done sa-12, D-C314..D-C317: sa12-store-loans.md)
- [ ] SA.2b Lint (crux check warning or std test): qualified `fn T.I.m` where `T` has one conformance declaring `m`
      -> "use `fn T.m`" (std-standards rule 9(g)); std clean
- [ ] SA.4 checker.cpp split plan (modules by concern) -> refactor phase row if worth it

## G Games + graphics track: Rhift flagship (after R6 C interop + H9; design doc first)

Rhift (`C:/repos/rhift`, C3 GPU layer D3D12 + Vulkan, C ABI, hosts Ptah + ProjectVortex): rewritten in Crux (below).
Ships as standalone first-party Crux package, not in std.
Paused (user 2026-11-18): Rhift + Ptah (UI toolkit, GPUI fork, future bundled first-party package on Rhift)
development frozen until Crux is ready: R4 generics, H2 unsafe, H4 atomics, H7 SIMD, R5 allocators, R6 C interop, H9 COM, R8 concurrency, closures. G1 needs only the Order block's G1 subset (user 2026-11-21); H4 / H7 before G2.
Decided: native Crux rewrite, C3 code = reference only, use Crux features to improve the libraries.
Readiness check at every milestone end -> tell user when met:
- Rhift: R4 generics + H2 `unsafe`/raw ptrs, R6 C interop + header import (D3D12/Vulkan), H9 COM, H7 SIMD + H4 atomics, H3 `hlsl_cbuffer`/std430 checks, R5 allocators.
- Ptah (after Rhift usable): + closures/callbacks, traits, R8 concurrency, text/Unicode std, owned String.
- **Order (user 2026-11-24, lead plan approved): Rhift G1-G4 -> Ptah core -> Vortex, Ptah full driven by Vortex.**
  Ptah core (design doc first) = text, layout, input, base widgets: only what Vortex UI needs (menus, HUD, editor
  panels; scope from vortex-rewrite.md UI needs). V engine / world work (kiln, kiln_ecs, D-V2 / D-V7) starts in a
  parallel lane during Ptah core; V UI (D-V8) waits for Ptah core. Ptah full grows from real Vortex UI use.
- **Order update (user 2026-11-25, lead call): Rhift G1-G4 -> Ptah core -> S2-S6 self-hosting -> Vortex.** Ptah
  core lands the last big language features (closures / callbacks, traits, R8, text) -> language near-stable ->
  self-hosted compiler written once, not chased through churn; Vortex then starts on the faster S5 compiler + S6
  LSP. S1.9d = filler between Rhift phases. One lane from Thu 2026-11-26: V engine lane no longer parallel to
  Ptah core (runs after S6 unless lanes reopen).
- **Ptah now (user 2026-11-25):** Ptah engine rewrite in Crux starts now, parallel to Rhift G2-G4, run by its own
  agent in `C:/repos/ptah` (lead never edits it; compiler = `ptah-cc` worktree, lead refreshes). Framework design
  stays Ptah's `framework-direction.md` F1-F17: language-agnostic, versioned C ABI = only entry point, generated
  host veneers. Ptah renderer waits for Rhift G2 core. Ptah friction = P-0NN rows (RF1-style, cairn-side owned by
  lead; one lane from 11-26 -> Rhift rows first). RF2.a library output + RF2.b C header emit now serve Ptah's C ABI
  as well as Rhift G4 -> top of lane C after the G2 items.
- [x] (-> H7m H7.7-H7.10, `docs/architecture/simd.md`) Math lib (vec/mat/quat on `Simd<T, N>` from H7), float semantics + fast-math stance per spec
Takeover (user 2026-11-19): Crux owns the Rhift repo (`C:/repos/rhift`). Rewrite in Crux there; C3 tree = reference
only (goals, roadmap, design, test scenarios, sample output, perf baseline), never linked. G step 0: back up C3 state
(push its unpushed commits / tag `c3-final`), move C3 tree to `reference/c3/`, new Crux project layout + design doc.
- [x] G0 Rhift design doc (in rhift repo; lane C now, user 2026-11-21; output also = "language needs" list per
      H phase, linked from each H2-H9 design doc step 0): native Crux API on paper first (device, queues, swapchain, resources,
      descriptors, frame graph, shaders); what C3 Rhift taught (its docs/architecture, ROADMAP); no C3 API copy.
      General-purpose (user 2026-11-20): useful for any project (games, tools, viewers, compute, editors), no
      Vortex-specific types or assumptions. Inputs: Vortex RHI call inventory (`ProjectVortex/src/Simulation/VortexRHI`
      + Renderer use sites) as one real client among others (Ptah, sample apps); doc shows each Vortex need met by a
      general API and how V6 maps onto it; accepted 2026-11-21, decisions U1-U10 in rhift-design.md §11, branch g0-crux-layout
- [x] G1 Crux calls Vulkan + D3D12 directly (header import + H9 COM): window + triangle, Windows + Linux (done
      2026-11-25 in rhift repo, tip c994945: D3D12 + Vulkan 1.3 triangle, Win + Linux lavapipe, offscreen golden;
      friction F-001..F-011 in rhift `docs/crux-friction.md`, 0 blockers -> RF1 below)
- **G2 go (user 2026-11-25: Rhift G2 waits for friction fixes + needs):** lead tells user "go G2" when all done:
  RF1 a-m, R4-5 slices 2-3, H5.5, H7.4-H7.6 + H7m math (vec/mat), R8 rest (threads, scoped jobs, mutex, channels,
  R8-5 linear join), `Share` / `Transfer` impls for Rhift types (rhift-design.md G1 input) — then G1 G8 G2 G7 G3
  green on main + pushed; rhift-cc worktree refreshed to that tip.
- [ ] RF1 Rhift G1 friction (before Rhift G2; each row removes a Rhift `TEMP WORKAROUND`, then Rhift drops it):
  - [x] RF1.a [lane A] F-004 struct field defaults (const) pulled forward from "Destruction redesign" (R4b b4 part):
        `{ width: 1280, .. }` literals; design-bar "defaults for everything optional"
  - [x] RF1.b [lane A] F-005 module-level `@target::os(..)` before `module` (whole-module gating, rhift-design.md
        §4.2) + `crux test` loads only reachable / target-enabled modules
  - [x] RF1.c [lane A] F-007 static-lifetime borrows: `@build::embed` (and other static read-only data) usable as
        `pub const X: Slice<u8>` and returned from a fn without a borrowed input
  - [x] RF1.d [lane A] F-011 `memory::transmute<F>` on a type param: size check per instantiation, not at definition
  - [x] RF1.e [lane C] F-008 bind-c anonymous C unions -> synthesized named inner `c union` (D3D12_RESOURCE_BARRIER,
        TEXTURE_COPY_LOCATION, ROOT_PARAMETER, CLEAR_VALUE bound; method params no longer widened to `void*`)
  - [x] RF1.f [lane C] F-009 `c enum` from another module accepted as a `c struct` field (E0609 today)
  - [x] RF1.g [lane C] F-010 zeroed C out-structs with padding (`memory::c_zeroed<T>` or `Uninit<T>` out-params;
        E0832 today) ; F-006 identical `extern C fn` decls unify across modules (or std::ffi exposes C free / malloc)
  - [x] RF1.h [lane B] F-001 `tests/*.cx` import the root package by name; F-002 `crux build` on a library package
        checks / builds without `main`; F-003 CMake finds versioned `libclang-23.so.23` (done `rf1-h`: D-B6, D-B7
        in std-organization.md `SO.2 calls`; ctest project-tool + find-libclang)
  - [x] RF1.i [lane C, measure first] large-binding compile time: release O2 of Rhift triangle (48k-line `d3d12.cx`
        + 23k-line `win32.cx`) takes ~60-90 s (rhift-design.md §7 F-005 note): profile `--timings`, then lower only
        reachable decls of binding modules (unused C decls / COM vtables never lowered); A/B vs baseline (= F-012)
  - [x] RF1.j [lane A] syntax / checker nits: F-013 method chain on a qualified variant
        (`vk::E.V.raw()`) + `|` on C flag enums; F-015 `err(_)` wildcard only (lead pushback: block-arm `match`
        values + expression `unsafe { .. }` = implicit tail values, against the explicit-return rule; expression arms
        `true => 1` stay the way; user rejected both 2026-11-25); F-016 explicit
        `Slice<u8>.from_raw_parts(p.cast<u8>(), n)` (type args on static calls: shares lane C's fn-ref type-arg
        work; inline pointer anchor E0902); F-017 `(*self.ptr).field.m()` inside unsafe = same as via a local
  - [x] RF1.k [lane C] FFI nits: F-014 `ptr.cast<T>()` to a `c opaque` pointee (E0607 today); F-018 C out-params
        `Handle*` (`VkDevice*?` -> non-null handle) take `&raw mut` of a nullable local / `Uninit<T>` out-slot helper
        (pairs with RF1.g); F-019 bind-c `.bind-c.toml` `key` hashes header contents, not the temp umbrella path
  - [x] RF1.l [lane B, std] F-020 no `Box<T>` (lead pushback: `own T` + `new` already is the box): add fallible
        `try new` / allocator-taking form + stable raw address for C `pUserData` if missing, manual ch. shows the C
        callback pattern; zeroed heap buffer for C out-arrays; F-021 `unsafe CStr.from_ptr_bounded` + bounded eq /
        lossy ASCII; F-022 `Option.ok_or` only (lead pushback: no `map_err`; `fails E` + `x wraps AllocError` + `try`
        is the one mapping way, spec §8; docs example for the FFI case); F-023 method forms `SliceMut.copy_from` / `.fill`, `ArrayList.extend_from_slice` (free fns
        exist in std/slice.cx:173,185 + array_list.cx:309, Rhift missed them = discoverability) + `try_extend_from_slice`,
        `try_resize_zeroed`; F-024 overflow-checked `StringView.parse<u32/i64..>` (`io::println($"..")` already exists, spec
        §runtime print, Rhift missed it -> manual / std-index discoverability);
        F-025 `from_le_bytes` / `to_le_bytes` / BE on fixed ints; F-028 `Atomic<T*>` / `Atomic<extern C fn?>` +
        `sync::OnceCell<T>` (std-standards.md quality bar; follow SO.0 naming)
        Slice 1 done (`rf1-l`, D-B10..D-B12 std-organization.md): F-021 CStr bounded / eq / lossy, F-023 method
        forms + `try_resize_zeroed` (Plain), F-024 `StringView.parse<T>` (vectors), F-025 endian (vectors), F-028
        `Once.get` / `set` (Atomic fn ptr already worked), F-020 `&raw mut *owner` pUserData + manual 17 callback
        section, F-022 manual 09 FFI `wraps` example. Slice 2 done (`rf1-l2`, D-B13, D-B14): `try new T {..}`
        fails `AllocError` (spec §6, runtime `crux_try_allocate`), sealed `Option` owner + `std::option`
        `ok_or`, manual 09 FFI example with `ok_or` / `try new` / `wraps`
  - [x] RF1.m [lane C] F-026 bind-c emits `u64` (fixed width) for 64-bit macro constants (`VkFlags64`, `VK_WHOLE_SIZE`),
        not platform `c_ulong` / `c_ulonglong`; F-027 (lead pushback: `T**` -> `const T**` is unsound, C refuses it
        too) allow only `T**` -> `T* const*`, and fix bind-c if it emits `const T**` where the header says
        `T* const*` (ExecuteCommandLists); RED for the unsound direction
- [ ] PF1 Ptah friction (Ptah `docs/crux-friction.md`; P-001..P-006 = existing rows R4-5 / R8 / H7 / R9 / RF2 / H9.3d):
  - [x] PF1.a [first free lane, blocker] P-008 incremental build cache soundness: CGU of a generic instantiation
        (`ArrayList<NodeCache>`) reused after a private type-arg struct changed layout -> stale size -> heap
        corruption. Key = transitive layout / field hash of every concrete type arg (private too, nested generics,
        enums, field defaults per f9732de4) in `src/build_cache.cpp` CGU key; RED test on old code (add field to
        private struct in `ArrayList<T>`, incremental rebuild must miss + run clean); audit other key inputs for the
        same hole (inline fns, consts, drop glue, layout attrs); Rhift hits it too
  - [x] PF1.b [lane A after R4-5] P-009 arrays / slices of borrowed elements (`Slice<StringView>`, `StringView[N]`
        literal; E0901 at src/checker.cpp:3301): borrow region of the container = join of element regions; pairs
        with R4-5 containers of `ref` values — done `pf1-b` (D1036-D1039, `r4-rhift-spec-notes.md` `## PF1.b`,
        `test_borrowed_element_arrays`; SliceMut element stores stay E0204 = debt row)
  - [x] PF1.d (done `rf2e-a`: check on every OS, test_symbol_import_on_case_folding_mount, WSL `/mnt/c` RED->GREEN) P-010 module lookup on case-insensitive filesystems (WSL DrvFs `/mnt/c`, macOS
        APFS default, Windows if the Linux-path code runs there): `import std::time::Duration` probes
        `std/time/Duration.cx`, hits `duration.cx` -> E0112. Cause: `exact_case()` (src/modules.cpp ~368, SO.1
        D-B3) is compiled only `#if _WIN32 || __APPLE__`; Linux assumes case-sensitive FS (wrong on DrvFs, ext4
        casefold, FAT / exFAT, SMB / NFS). Fix: run the exact-case check on every OS (compare the directory entry
        name only when a probe hits); test on WSL `/mnt/c` + a case-folding temp dir; Rhift on `/mnt/c` hits it too
  - [x] PF1.c [any lane] P-007 composite constants in field defaults (`f32[4] = [0.0; 4]`, const struct literals;
        E0901 at src/checker.cpp:16255): array repeat / array / struct literals of const elements, also `const` decls
        (D-C383: checked late in dependency order; each use = a copy of the checked tree, no rodata global)
- [ ] G2 Rhift core in Crux (device, swapchain, resources, frame graph) with generated D3D12/DXGI/Vulkan bindings
- [ ] G3 Parity with C3 Rhift samples: frame-image compare + behavior tests ported from C3 scenarios; frame / CPU time
      vs C3 build
- [ ] G4 C ABI export (Ptah / Vortex hosts) + publish Rhift Crux package
  - **G4 go (lead 2026-11-25):** cruxc has no library output today (no DLL / .so / static lib, no exported C
        symbols). Cairn-side before G4: RF2.a library targets (`[lib] kind = "shared" | "static"`, DLL + import lib
        / .so, exported `extern C` fns with stable names, visibility, PDB / DWARF); RF2.b C header emit for exported
        API (structs, enums, fn decls; round-trip twin through bind-c + clang); RF2.c PK.1 git deps + lock [x] (`r8-rest`; Ptah /
        Vortex consume Rhift by git, registry PK.5 later); RF2.d new Rhift G2 / G3 friction rows. Lead tells user
        "go G4" when done + gated + pushed. G3 needs no cairn gate beyond its own friction rows.
        RF2.a / RF2.b design: `docs/architecture/library-output.md` (D-C379-D-C382, steps RF2.a1-RF2.b2).
  - [x] RF2.a1 [lane C] link captures + `--lib shared|static` + `dllexport` + no entry shim (library-output.md Steps)
  - [x] RF2.a2 [lane C] manifest `[lib]` + `crux build` + cache / no-op keys + debug info + manual
  - [x] RF2.b1 [lane C] C header emit (records, enums, opaque handles, callbacks, Simd fields, layout asserts)
  - [x] RF2.b2 [lane C] round-trip twin (bind-c + clang), C++17 compile, regression guard
  - [x] RF2.c2 [lane B] PK.1 rest: workspaces, `crux add --git`, `crux update`, clean git config (PK.1 row, `r8-end` + nits 924ffd0e)
  - [ ] RF2.d Rhift G2-G4 friction (Rhift `docs/crux-friction.md` F-029..F-042 filed by 2026-11-26; each row: RED
        repro from the entry -> fix -> Rhift drops its `TEMP WORKAROUND (F-0NN)`). One lane, this order:
    - [x] RF2.d.1 [blockers: miscompile / ICE] (`rf2d-1`: F-034 fbbaf097, F-033 f53d83d4, F-036 0317434e; F-042 no
          repro on tip, guard test + debt row) F-034 cross-package `Struct { .. }` lowers enum field default to -1
          (default metadata must carry resolved discriminant; never lower unresolved default); F-033 ICE `no leaves
          for [N x i8]` passing c struct holding `c union` by value (abi.cpp classifier on union bytes); F-036
          generic mangling hash collision `ArenaList<&Fn(&mut A)>` vs `<&Fn(&mut B)>` (hash full Fn param/return
          types; audit other type-key hashes); F-042 cross-package `pub const f32[4]` ICE (initializer type for
          float arrays; pairs PF1.c D-C383 copy rule)
    - [x] RF2.d.2 [language] F-030 struct type params in scope for `B.Assoc` projections in fields + methods;
          F-031 `type` alias transparent for static calls + contextual `.variant | .variant` on `Flags<E>`;
          F-041 `T? = null` field default for composite T; F-035 `fn` / `&Fn` types over generic params + generic
          type aliases; P-011 (Ptah) block arms incl. diverging `return` in value-producing `match`
          (slice 1 `rf2d-2`: F-041, F-031, F-030; slice 2 `rf2d-2b`: P-011 leaving block arms D1068,
          F-035; break / continue arms + debt: hardening-debt.md `## RF2.d.2 slice 1`)
    - [x] RF2.d.3 [linear] F-037 `<linear T>` on `memory::replace` / `swap`, `ArrayList` queries + indexing,
          `Store<T>` (spec §6) (`rf2d-3`: D1069-D1071; `Store<T>` not in std yet (R5), same rule when it
          lands; debt: hardening-debt.md `## RF2.d.3`)
    - [x] RF2.d.4 [bind-c / FFI] (`rf2d-4`: F-029 e1cd1f8b, F-033 c6782901, F-032 74b2ef4c; D-C386) F-029 D-C360
          taint through synthesized `c union`s; F-032 COM `HRESULT` positive status codes (existing `[[status]]`
          D-C72 now inherited by derived interfaces); F-033 follow-up union-holding structs through extern C /
          export C (clang twins)
    - [x] RF2.d.5 [library output] F-038 only root `[lib]` package's `pub export C fn` exported + in header;
          dependency C callbacks = non-exported C-ABI fns (`extern C fn` body, no export); F-039 header import
          macro `#if defined(_WIN32)` guard, byte-identical across OS; F-040 `crux check/build`
          `--deny-panic-from` / `--panic-allowlist` + `[lib]` fields, fold constant shift-count checks, OS-guarded
          allowlist entries
    - [ ] RF2.d.6 [adoption round 2] (`rf2e`, `rf2e2`; docs/adoption/rhift-veyl-2026-11.md `## Round 2 (2026-11-27)`;
          debt hardening-debt.md `## RF2.d.6`)
      - [x] F-030 `B.Device` instance fields across modules `a97fc7f1`
      - [x] F-035 bounded generic aliases + Fn-leaf instances `71dfcb39`
      - [x] F-046 await a generic operation instance `e3c7c398`
      - [x] F-045 associated type forwarding + `<B.T>` type args `95b92411`
      - [x] F-031 3+ flag chains + foreign alias static calls `f0c42cfb`
      - [x] F-044 linear optional fields under a `drop fn` (`Mutex<ArrayList<CmdSlot>>`; D1092 / D1093) `60764643`
      - [x] F-043 deny-panic-from: `export C unsafe fn` P0008, `check --profile release`, project allowlist
            names E0005, `?:` entries E0613, masked cast P0004 folding (D1094-D1096) `583f8242`
      - [x] quirks: `if let _ = opt` E0102 hint, `static_assert` const struct field, enum variant in const fn
            E0901, `///` before inline `impl unsafe Share` list E0863 (D1097-D1100) `81d4dad7`
        New F / P numbers -> new RF2.d.N rows at each merge; closes when Rhift G4 drops all workarounds
  - [ ] RF2.e (`rf2e-a`: L-6, L-3 done; L-7 done `l7-r9` / `l7-s2` / `l7-s3` / `l7-s4` / `l7-s4b` / `l7-s6`; R9 impl left; R9 design doc `docs/architecture/async.md` D1057-D1064) Rhift needs not gated at G1 (rhift-design.md §7), queued after current lanes: L-6 native flag sets,
        L-3 test skip, H9-2 SAL / vk.xml pointer contracts, L-7 `const fn` + `reflect`, R4-12 field iteration,
        R9-2 / R9-3 leaf futures + cancel on drop (R9 async design first; Ptah P-004 shares it), H7.4-H7.10
- [ ] Small game loop demo on Rhift (input, timing, arena/frame allocators); perf vs C on game-like workload
- [x] Hot reload of game module (shared library swap via `std::dylib`, H9) for fast iteration *(RO.7-RO.8:
      `--lib reloadable`, `std::reflect::layout_id<T>()`, `ReloadSafe`, `CruxHostRt`, `std::dylib::reload::Reloadable<Api>`)*
Next-gen tiers (V0b gap list, `docs/architecture/vortex-rewrite.md` §10.3; after G4, each = own Rhift step 0 + per-feature
cap token, conformance both backends, A/B vs fallback on lowest class):
- [ ] G-T2 Scale tier (V0b, D-V13): bindless heap + indirect count + BDA + async compute queue built and tested;
      `rhift::graph` multi-queue scheduling (cross-queue waits, per-queue barriers); A/B async vs single queue
- [ ] G-T3a Mesh + task shaders (V0b, D-V13): `MeshCap`, `draw_mesh` (+ indirect / count), Slang mesh +
      amplification targets; `VK_EXT_mesh_shader` / D3D12 MS
- [ ] G-T3b Hardware ray tracing (V0b, D-V13): acceleration structures (build / update / compact / instances, H3-3
      bitfields), ray query first, RT pipelines + SBT second; memory budget per AS
- [ ] G-T3c Variable rate shading (V0b, D-V13): `VrsCap` per-draw + shading-rate image, tile size query
- [ ] G-T3d Sparse / tiled resources + sampler feedback (V0b, D-V13): reserved textures, tile mapping, residency
- [ ] G-T3e 64-bit image atomics + device-generated commands (V0b, D-V13): visibility-buffer raster, GPU-built draws
- [ ] G-T4a Upscaler / frame generation / low-latency interop (V0b, D-V13): contract for wrapped SDKs (FSR / DLSS /
      XeSS inputs, native export state, present interposition, Reflex / Anti-Lag markers); SDKs live outside Rhift
- [ ] G-HDR HDR output (V0b, D-V13): display caps query (peak nits, gamut), HDR10 / scRGB pick, SDR fallback test
- [ ] G-PROF GPU timeline profiling (V0b, D-V13): calibrated CPU / GPU clocks, pipeline stats, per-queue timelines,
      labels visible in PIX / RGP / Nsight
- [ ] G-HOT Dev-build pipeline hot reload (V0b, D-V13): swap shader blobs, rebuild pipelines, retire old by epoch
- [ ] G-TIER Tier hardware matrix (V0b, D-V13): each bit's conformance + perf on the lowest class in the C3 min-spec
      table (verify classes first), A/B vs consumer fallback

## V Vortex rewrite in Crux (REDESIGN per user 2026-11-22; replaces "V Vortex adoption" of 2026-11-20) — design: `docs/architecture/vortex-rewrite.md` (D-V1-D-V12)

Side-by-side ground-up reimplementation of ProjectVortex (`C:/repos/ProjectVortex`, C++) in Crux; C++ Vortex =
baseline for behavior / perf / visuals, never linked or transliterated. Layers: general engine (working name `kiln`,
no voxel / building / world-format assumptions) <- voxel world package (`strata`: field, meshing, edits, streaming)
<- Vortex game; edges enforced by package manifests + CI edge check + non-voxel engine samples. World rethink:
hybrid density-field terrain (surface nets, 1/8 m facets) + cell pieces / face parts for building (decided by
experiments X1-X6). Old module-port plan: doc Appendix A. Position (user 2026-11-22, D-V6): after G4 as before (V2+ start once G4 full Rhift lands). C++ Vortex frozen
fully during the rewrite (D-V5). Hybrid world (D-V4) + monorepo with `strata` package (D-V1 / D-V3) accepted.
Engine `kiln` (D-V2), optional `kiln_ecs` (D-V7), UI = Ptah (D-V8). Perf: parity with C++ or better on every
budget = merge gate (user 2026-11-22, doc §4.2).

### Vortex go (user 2026-11-27: all ticked -> user starts the Vortex agent with the lead's kickoff prompt)
- [x] VG G1–G4 + G11 (`Instant`, `bench`, `std::random` + HashDoS key, `TypeId`/`TypeMap`, `source::Caller`)
- [x] PK.2 + PK.2b `[c-source]` C and C++ tiers (object cache, depfiles, `[c-import]` bridge, security bounds)
- [ ] L-7 const fn slices 4b + 5 merged (`VertexLayout.of<T>()` shape)
- [ ] H7.5 slice 3 -> H7.6, H7.8-H7.10 merged; H7m vec / mat / quat math
- [ ] R9 async (`docs/architecture/async.md` Steps) merged
- [ ] H9.3d COM slice 2 (Ptah P-006) merged
- [ ] Every open Rhift F-0NN / Ptah P-0NN friction row closed (RF2.d.N)
- [ ] Rhift + Ptah adoption prompts sent; both agents report workarounds dropped
- [ ] P2 compile speed targets met (user calls "satisfactory")
- [ ] Main gated (G1, G8, G2, G7, G3) + pushed; `vortex-cc` worktree built at that tip (Release crux.exe / cruxc.exe)
- [ ] Vortex agent logs build speed per phase vs C++ (kickoff prompt section "Build speed log")
- [x] V0 Design doc `vortex-rewrite.md` (evidence, layers, world options, strategy, steps, Calls D-V1-D-V12)
- [x] V0b Next-gen feature matrix + Rhift requirements + DX / robustness plans (doc §2.0 D-V13: game never held
      back by the engine; modern, robust, performant, excellent DX). Docs only; can run before G4. Done 2026-11-22:
      doc §10 (tiers, 14-row matrix, Rhift gaps -> G-* rows, DX + robustness plans), Calls D-V14-D-V21
- [ ] V1 Repo skeleton + layer check (after D-V1 / D-V2 / D-V3 calls); doc §5
- [ ] V2 Field core headless (after G4, D-V6): sections, density, palettes, brushes, op + inverse; doc §5
- [ ] V3 Meshing bake-off X1 + X2 (surface nets / DC / C++ greedy), OBJ dumps, user look call; doc §3.4
- [ ] V4 Collision X3: `ShapeSource` field + pieces, capsule motor subset, Win / Linux digests; doc §3.4
- [ ] V5 X4-X6: edit latency, bytes, LOD seams -> confirm D-V4; doc §3.4
- [ ] V6 Built matter: shape tables + face parts on one `CellGeometry` source; doc §3.2
- [ ] V7 Engine slice 1 (after R6a + H9 + G2): window / input / clock + Rhift device + camera; doc §5
- [ ] V8 Engine slice 2: mesh pool, drawables, glTF `samples/orbit` golden; doc §2.3
- [ ] V9 World on GPU: strata pages in a kiln mesh pool, streaming ring; doc §5
- [ ] V10 Build sandbox: aim / place / break / shape / undo, terrain + pieces + parts; doc §5
- [ ] V11+ Engine breadth, multiplayer, game systems: one phase per area, own design docs, rows added when V10 lands
- kiln next-gen owners (V0b, D-V13; doc §10.2 rows; each = own design doc + steps inside V11+, fallback path first):
  - [ ] V-NG1 GPU-driven rendering (V0b, D-V13): compute cull + Hi-Z + indirect count, bindless materials, cluster LOD
        chain for strata (D-V19), mesh-shader path on high, GPU particles, async compute schedule
  - [ ] V-NG2 Temporal upscaling + frame pacing (V0b, D-V13): own TAA + FSR, `kiln_upscale` DLSS / XeSS, frame
        generation + low latency (D-V16), VRS, HDR output
  - [ ] V-NG3 Ray tracing tier (V0b, D-V13): RT shadows / AO (high), reflections / GI (ultra); optional (D-V17)
  - [ ] V-NG4 Sparse / virtual texturing (V0b, D-V13): far-terrain clipmaps, large props (optional, ultra)
  - [ ] V-NG5 High-core job system scaling (V0b, D-V13): `kiln_jobs` scaling curve 4 -> 64+ cores = gate
  - [ ] V-NG6 GPU timeline profiling + debug views (V0b, D-V13): zones, overlay, Tracy viewer (D-V20)
  - [ ] V-NG7 DX + robustness checks (V0b, D-V13): doc §10.4 / §10.5 rows land in their owner steps; fault set in
        parity harness (D-V21)
- Crux gaps found (doc §6.3): package-internal visibility, workspaces, Git deps, owned interface values for hooks,
  QUIC wrap in R9, `crux api` snapshot

## R7 Applications

- [ ] JSON (`std::json` J.1/J.2/J.4/J.5 + `std::string::float` landed in `docs/architecture/std-json.md`; J.7 typed decode landed in UA; J.3/J.6/J.8 hardening deferred); compression (`std::compress::{lz4,zstd}`) + hashing & crypto (`std::crypto::{sha2,sha3,blake2,blake3,hmac,hkdf,aead,ed25519,x25519,kdf,password}`) landed as `experimental` (`docs/architecture/vortex-net-crypto.md` NC.1–NC.4); `zlib-ng` + Vortex asset packer remain open
- [ ] More collections, native integration

## R8 Concurrency I: threads + jobs (spec §12 staging, user 2026-11-18) — design: `docs/architecture/concurrency.md`
(steps R8.1-R8.8 + D-R8.1..14 there; rows below = scope, tick per doc step)

- [x] R8.0 [O] Concurrency design doc (`docs/architecture/concurrency.md`, planner; before G1, user 2026-11-23):
      thread spawn / join API, scoped jobs + borrow rules, Mutex / Condvar / channels, thread-local, stdout lock,
      TSan plan, Win + Linux OS layer, step list for the rest of R8 (after G1, before G2)
- [x] R8.1 [O] OS threads (concurrency.md Steps R8.1): slice 1 done (`thread::start` / join / detach / ids /
      sleep / yield / available_parallelism, `std::time::Duration`, D861 Transfer closure bound, D862); slice 2
      done (`Builder`, names, `ThreadId` D863, posix stack, sub-ms sleep, JoinHandle Transfer); slice 3 done
      (panic serialization + thread-named panic line D868, `main` name, hello no-thread pin); slice 4 done (D869
      `<linear T>` makes a type linear for a linear arg -> JoinHandle linear for linear R, entry-time main id,
      one stack_size rule, allocation-free panic label)
- [x] R8.2 [O] TSan (concurrency.md Steps R8.2): `--sanitize=thread` on Linux (link capture, `sanitize_thread`,
      tsan passes; ctest `sanitize-thread`: race reported, std thread + atomics clean, 10 s stress), E0816 elsewhere,
      D864 plain runtime C; slice 2 done (h4-4): litmus on Crux threads + under TSan, `_TSAN` runtime variants
      D883, ICF warning flood D884 (concurrency.md `## R8.2 implementation notes`)
- [x] R8.3 [O] Scoped threads (concurrency.md Steps R8.3): `thread::scope` + `Scope.start` (plain JoinHandle D870,
      linear for linear R), S1 strict body-capture borrows (D871), S2 hold to body end + sealed-by-path flags (D872),
      S3 markers, S4 via `&Scope` param; spin wait until R8.4 futex (D873); TSan clean program gains a scope
- [x] R8.4 [O] Locks (concurrency.md Steps R8.4): `std::sync` Mutex / Condvar / Once / Barrier on one futex
      word each (WaitOnAddress, Linux futex, macOS `__ulock`, D875-D876), `wait(&mut guard)` (D874), scope futex
      wait (D873 spin gone); uncontended lock 1.01x Rust; static Mutex -> R8.5 (statics)
- [x] R8.5 [O] Globals + stdout (concurrency.md Steps R8.5): struct / array literal + std lock statics (D878),
      `thread_local static` (D879 TLS model), `thread::MainThread`, stdout lock in std::io statics +
      `io::stdout().lock()` (D880: 8 x 10^5 println untorn, TSan clean, 1.10x unlocked twin), `--test` / Linux /
      macOS main-thread id (D881)
- [x] R8.6 [O] Channels + AtomicShared (concurrency.md Steps R8.6): `sync::channel` bounded MPSC (Mutex + 2
      Condvar ring; 4 x 10^6 ordered, backpressure, disconnect both ways, D882 surface), `AtomicShared` /
      `AtomicWeak` (differential vs `Shared`, clone / upgrade races, TSan clean); LSP lists statics
- [x] R8.7 [O] Job pool (concurrency.md Steps R8.7): `std::jobs` `Pool.new(n)` / `Pool.scope` /
      `jobs::scope` (shared pool on first use), `Scope.start` -> `jobs::Handle<R>` (linear for linear R,
      R8-5), S1-S4 via the sealed table, waiters run queued jobs (nested scopes, 0-worker pool),
      D-B15 one Mutex queue (19.5x on 32 threads); TSan clean on WSL Linux
- [x] R8.8 [O] Phase end (concurrency.md Steps R8.8): safety review done (`## R8.8 safety review`, 2 residual
      debt rows), manual `23-threads.md` jobs section done; G4 + G10 reds (all pre-existing on main) fixed, each rerun green
      (Linux perf-gate counters, bind-c `app` exe vs dir, 2 stale conformance expectations on main; TSan hang guards
      scale by CRUX_SANITIZER_CPU_FACTOR), phase_bench 2026-11-26 (contended host, no 2x flag)
- [x] R8.1 friction carry (done `r8-c`: arm / `if let` bindings capturable, pointer methods on explicit generic
      call results, std::sys::windows `((const u16*)?)*` out-param): `((T*)?)*` extern out-param leaves the value null + `transmute<P>(x).add(i)` E0102
      (friction-log 2026-11-24 R8.1 slice 2) -> spec `T*?` C layout or reject it in extern signatures; a closure
      cannot capture a match-arm binding (E0100, same date) -> pattern bindings are locals for capture lists
- [x] D860 carry (R8.1; done `r8-c`: AllocRef.shared over AtomicShared, std::sync::atomic_shared module, atomic
      testing allocators): std buffers (`ArrayList` / `String` / `Path` / `Map` ...) are neither Share nor Transfer
      because `AllocRef.shared` keeps a non-atomic `Shared` count -> after `AtomicShared` (R8.6) make
      `AllocRef.shared` take an atomic count + `A: Share + Transfer`, AllocRef both, restore the ArrayList
      opt-ins (memory-model.md D860; friction-log 2026-11-24 R8.1)
- [ ] Threads build on H4 (memory model, `Atomic<T>`, `static`, `Share` / `Transfer`): thread join / exit
      happens-before edges, litmus suite on Crux threads, TSan (`--sanitize=thread`, H1 plumbing)
- [x] OS threads, scoped worker jobs (structured join, borrows into scoped jobs), mutex, channels, transfer/share
- [x] Thread-safe std stdout / stderr (done R8.5 D880; lead 2026-11-23, from R6a.4f D852): the global 8 KiB stdout buffer has no
      lock today (single-thread). Lock per print call + `io::stdout().lock()` guard for batches (Rust model); keep
      the single-thread fast path cost ~0 (uncontended). Check: TSan multi-thread println, no torn lines, perf
      1M-line println within 1.2x of the R6a.4f number
- [ ] `AtomicShared<T>` / `AtomicWeak<T>` (atomic refcount on H4 `Atomic<T>`; `Share` only if `T: Share`; counts =
      ownership, not data-race safety, spec §667); differential vs `Shared<T>` single-thread tests + litmus-style
      clone / drop races under TSan
- [x] Globals (done R8.5; spec §4; `static` itself = H4): `Once<T>`, `MainThread<T>`, `thread_local static`. `MainThread` =
      closure API `with` + re-entry trap (D-C214, D-C128, D-C129; game-ergonomics.md `### GE.1 interior mutability`),
      safety review covers the two open items listed there
- [x] Rhift need R8-5 (done R8.3 + R8.7: thread + job handles): scoped job returns a linear value (linear join handle, `join` moves the result out) (rhift-design.md §7)

## R9 Concurrency II: async + networking (own design gate)

- [x] Generators `gen fn` + `yield` (core-ergonomics.md D652; `r9-3` step 8, D1090): reuse the async state-machine transform, no allocation
- [ ] Async I/O design (draft `rf2e-a`: `docs/architecture/async.md`, D1057-D1064, awaits gate review) BEFORE any network API: event loop (IOCP / epoll / io_uring) + integration of wrapped C
      engines' loops (curl multi, c-ares, nghttp2); cancellation; blocking + async API shapes
  - [x] async.md steps 1-3 (`r9-1`): std::task core, reactor hook + OsReactor (Win WaitForMultipleObjects, Linux
        epoll) + Sleep, `async fn` / `await` / `try await` check (E0920 / E0921, D1083; build E0901)
  - [x] async.md steps 4 + 6 (`r9-2`, D1084-D1087): async transform (frame, state switch, poll fn, locals across
        awaits; build works), cancellation = drop at every state, P0012 poll-after-ready, lldb-async debug test
  - [x] async.md steps 5, 7, 8 (+ step 6 stale-wake / TSan) (`r9-3`, D1088-D1090): borrows across await,
        LocalExecutor + Task slots, cross-thread / stale wake, `gen fn`; generic `async fn<B>` + Linux TSan run
        left (debt `R9 s5` / `R9 s6` rows)
  - [x] async.md step 9 (`r9-9`, D1091): Rhift FenceWait / PresentWait + Ptah timers as worked examples
        (`examples/async/frame_loop.cx`, async.md `## Worked examples (step 9)`); adoption guide
        `docs/adoption/rhift-veyl-2026-11.md`
- [ ] Then networking: `std::net::{addr,udp}` (non-blocking UDP, ECN, DF/PMTU, USO/URO) + `std::net::quic` (`Engine` + `Endpoint` over `ngtcp2` 1.26.0 + `AWS-LC`, `experimental`, `docs/architecture/vortex-net-crypto.md` NC.5–NC.8) landed; TCP sockets, DNS (c-ares), OS CA cert store, HTTP client (libcurl) + server (llhttp/nghttp2), and QUIC bulk overlapped IOCP/RIO + `io_uring` GSO/GRO datapath (`0.419x` vs `msquic` bulk follow-up) remain open
- [x] Rhift need R9-2 (`r9-1` step 1-2: std::task + OsReactor, D1080-D1082): awaitable leaf futures without executor dependency (leaf-operation interface + waker + native-handle reactor hook) (rhift-design.md §7)
- [x] Rhift need R9-3 (`r9-1` step 2: Registration drop deregisters; async-fn states = step 6): safe cancel on drop of a pending leaf operation (synchronous destructor, no async drop) (rhift-design.md §7)
- [ ] Rhift module ergonomics (proposal 2026-11-28, after 75-file split): (1) grouped imports `import a::{X, Y}`,
      (2) unused-import warning, (3) `pub(pkg)` (generalize `pub(std)` D939) -> lane C queue now; (4) package-local
      `fn T.method` (relax E0111 to defining package; cost: method sets need whole-package scan before call resolution
      -> summaries / incremental impact) -> design note, implement after P3.7; (5) `pub import mod::*` for facades only
      -> decide after (1) lands (lowers explicitness, LSP / summary cost)
- [x] if expression (user 2026-11-28, Vortex friction) (`if-expr`, D1107-D1111): `let x = if c { a } else { b };`,
      else-if chains, arm values without `;`, never arms; both parsers, fmt + fmt-cx, tree-sitter, spec section 7,
      manual ch 1 (docs/architecture/if-expression.md; carries hardening-debt.md `## if expression`)
  - [x] if-expr carry (`async-generic`, D1118-D1122): `await` in `if` arms, both-arms-leave message,
        `if let name =` expressions, nested control flow / `break` before an arm value (checker statement
        form), one-line short `if`s (fmt + fmt-cx); F-046 residual = regression test only (done in R9 s5)
- [x] float formatting + bit casts (user 2026-11-28, Vortex friction) (`float-fmt`, D1112-D1117, = R5.9b + R5.9c `F`):
      `{x}` shortest round trip (f32 own digits), `{x:F3}` exact half-even fixed, NaN / Infinity, Buffer
      `write_f64` / `write_f32` / `_fixed`; std::math `cast_unsigned` / `cast_signed` / `to_bits` / `T.from_bits`
      (scalar static calls, D1113); CPython vectors tests/vectors/fmt_float.json; manual ch 29 + ch 3
      (string-format.md `## R5.9b`; carries hardening-debt.md `## float holes`)

## N Rename Crux -> Corax (backlog, user 2026-11-22: name 'Crux' is taken; not urgent)

Precedent: `scripts/rename_to_crux.py` (cairn / coval -> crux) + `rename-crux:keep` markers. Do one atomic rename
step at a quiet point (no lanes mid-step), before any public release / package registry / VS Code marketplace entry.
- [ ] N0 Inventory + calls: language name, compiler binary (`cruxc` -> `coraxc`?), CLI (`crux` -> `corax`?), file
      extension (`.cx` keep or change), std / tool names, env vars (`CRUX_*`), cache dirs (`.crux/`), editor
      extension ids (VS Code, Zed, tree-sitter grammar name), GitHub repo name, docs + spec title. [L] calls -> user
- [ ] N1 Rename script (extend rename_to_crux.py -> rename_to_corax.py) + one commit; gates G1-G8 + G3; editor
      grammars + Zed pin re-check; old names -> clear error / alias only if user wants (default: no compat, early stage)

## Nice to haves (user 2026-11-23: way down the road; no lane, no schedule; promote to a phase only on user word)

- **Mobile: Android + iOS.** Needs H5 target conditions, H9 macOS (Mach-O + ObjC), R6a/R6b std, PK cross deps,
  Rhift Metal backend. Pieces: (1) targets `aarch64-linux-android<api>`, `aarch64-apple-ios`, ios-sim arm64 /
  x86_64; LLVM AArch64 backend; `--target` + sysroot + linker (NDK clang / lld, Apple ld64 via xcrun); cache key
  carries target. (2) std: Bionic (Linux path minus glibc-isms, API-level gating, emulated TLS), Darwin (shares
  macOS); iOS no fork/exec -> `std::process` cfg'd off, sandbox paths, no JIT / W^X; logcat / os_log.
  (3) app model: Android `.so` + NativeActivity / GameActivity `android_main` + JNI bindings; iOS static lib /
  xcframework + UIKit via ObjC runtime interop (`objc_msgSend`, selectors, blocks, ARC rules; also serves macOS
  Metal / AppKit); lifecycle (suspend, memory warnings, surface loss, main thread). (4) Rhift: Vulkan on Android,
  Metal on iOS; touch, audio (AAudio / CoreAudio), safe areas, DPI. (5) packaging: `crux build --target android`
  -> per-ABI `.so` + Gradle template or own aapt2 / zipalign / apksigner; iOS Xcode project gen or xcodebuild,
  Info.plist, entitlements, signing; iOS builds need a macOS host (Apple license). (6) debug / test: DWARF +
  dSYM, lldb remote, ndk-stack, HWASan / sim ASan, emulator + simulator runners, device smoke.
  Rough order: Android cross + std -> NativeActivity Vulkan triangle -> JNI -> ObjC interop -> Rhift Metal ->
  iOS sim -> iOS device + signing -> mobile game-loop sample.
- **IDE parity with Visual Studio (C# / C++ class)** (user 2026-11-24). No own IDE shell: plug into VS Code, Zed
  and Visual Studio via LSP + DAP + PDB. Pieces: (1) R3 LSP at Roslyn class (refactors: rename, extract fn,
  change signature, move to module, quick fixes per diagnostic; inlay hints; semantic search). (2) debugger:
  `.natvis` visualizers (Windows) + lldb / gdb pretty-printers for Optional, slices, enums, String, collections;
  Crux-syntax watch / conditional breakpoints; DAP adapter. (3) Visual Studio extension (language service on the
  LSP + native debug engine on PDB). (4) test explorer (`crux test` discovery + run / debug per test). (5)
  profiling: PDB / DWARF symbols for VS profiler, Tracy, Superluminal, perf; std allocation tracking view.
  (6) hot reload / edit-and-continue on the build cache (hardest; compiler patch-in-place support). (7) GPU:
  PIX / RenderDoc captures map back to Crux source (Rhift). Check: feature matrix vs VS (row per feature,
  Crux equivalent, test).
- **`std::mem::DropGuard<T, F>`** (Rust-style: value + cleanup closure, runs on drop, `dismiss()` disarms + returns
  value; movable / storable unlike `defer`). Low need: `defer` / `errdefer` / `drop` cover most uses. Trigger:
  friction-log shows >= 3 hand-rolled one-off guard structs (likely Rhift / Vortex), or panics ever unwind.
  Needs R4d d4 move closures + generic `drop` + `own T` Fn bounds.


## Open design questions (do not invent; ask user / amend spec)

- None open. Resolved 2026-11-16 -> `docs/archive/spec/Crux_Arrays_Text_Amendment.md`.
