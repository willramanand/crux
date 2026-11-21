# Hardening debt (fast mode, user 2026-11-20)

"Move fast, harden later": steps skip heavy checks and carry non-blocking review findings here. The hardening
phases (ROADMAP `HX1` before S1 fmt, `HX2` before G1 Rhift) work this list top to bottom. One line per item:
`- [ ] <area> | <what> | <file:line or doc section> | <step that deferred it>`.

## Skipped per-step checks (fast mode default, run at phase ends / HX)
- [ ] all | G8 tidy, G7 perf-gate, G3 full ctest, G4 Linux, G10 TSan per step -> phase end only | gates.ps1 | fast mode
- [ ] all | RED / mutant proofs for feature guards, seeded oracles, fuzz harnesses for new features | brief.md | fast mode

- [ ] debug | H1.1 lldb break / panic-site check not run on WSL Linux (G4 not run in fast mode; Linux lldb-23 + DWARF 5 path untested) | tests/test_debugger.py lldb | H1.1
- [ ] debug | G11 runs Windows `debugger-ext` only; Linux gdb case has no gate (D292) | scripts/gates.ps1 G11 | H1.1
- [ ] debug | CU `isOptimized` always 0 (LoweringOptions has no O-level); set from --release | src/codegen/llvm_sink.cpp debug_file | H1.1
- [ ] debug | `--emit-llvm` with debug != none writes TextSink text (no metadata), D75 wants the LLVM-printed module | src/main.cpp emit_llvm write | H1.1
- [ ] debug | no-op context + `crux` forward of --debug / remap (D76 rest, D294) | src/noop.cpp, src/project_main.cpp | H1.1 -> H1.3
- [x] debug | drop helpers + `main` shim carry no subprogram / `!dbg` (plan: every instruction) | src/lowering/module.cpp emit_drop | H1.1 (done H1.2a: artificial subprograms)
- [ ] debug | H1.2a lldb-vars not run on WSL Linux (DWARF path: typedef name, i8 as number untested) | tests/test_debugger.py check_vars | H1.2a
- [ ] debug | gdb / cdb variants of lldb-vars not written (debugger-ext, G11; cdb absent) | tests/test_debugger.py | H1.2a
- [ ] debug | failed-link case of PDB staging untested (no partial PDB after a link error) | src/main.cpp staged_pdb | H1.2a
- [ ] debug | no test that drop helper / shim subprograms are artificial (only post-pass verifier over corpus) | src/codegen/llvm_sink.cpp artificial_subprogram | H1.2a
- [ ] debug | O2 locals printing not checked ("optimized out" ok, never wrong) | tests/test_debugger.py check_vars | H1.2a
- [ ] debug | struct / alias DI nodes have line 0 + file scope (no decl line, no module namespace) | src/codegen/llvm_sink.cpp debug_type | H1.2a
- [ ] debug | `if let` / arm bindings + statement locals get no variable record (2b) | src/lowering/statements.cpp statement_local | H1.2a
- [ ] debug | same-scope shadowing (`let x` twice in one block) gives two same-name vars in one scope | src/lowering/debug_types.cpp | H1.2a
- [ ] debug | `char` DI type (DW_ATE_UTF) untested: no char literal syntax yet | src/codegen/llvm_sink.cpp debug_type | H1.2a
- [ ] debug | RED for key field (lines build must not reuse none objects) not shown failing on old code (fast mode) | src/build_cache.cpp cgu_keys | H1.1

## Review carries
- [ ] lsp | D277 `::` respelling skips loader-phase diagnostics (E0110 / E0112 paths) and warnings; a local / field named like a module or import alias (`d.n` with alias `d`) is respelled | src/checker.cpp spell_item_paths | R3d.2b
- [ ] lsp | polish: inlay hints / borrow facts inside a function with a syntax error drop until it parses (other declarations hold; needs statement-level recovery or last-good per-declaration reuse) | src/lsp/documents.cpp, features_hints.cpp | R3d.7
- [ ] lsp | polish: mechanical quick fixes not yet offered for E0311 (remove the unreachable arm) and E0006 (close the block comment) | src/lsp/features_actions.cpp | R3d.7
- [ ] editors | runnables.scm not compiled locally (no tree-sitter-cli in the worktree); editor-grammars ctest compiles it where `npm ci` ran | editors/zed/languages/crux/runnables.scm | R3d.7
- [ ] editors | run / test lens untested in a VS Code host (test/host covers server start only); `crux test` has no per-file filter, so `Test` runs the whole suite | editors/vscode/src/extension.ts runTask | R3d.7
- [ ] editors | lens `fn main` scan is text-based: a `fn main(` inside a multi-line string starting a line gets a lens | editors/vscode/src/runnables.ts findMain | R3d.7
- [ ] lsp | manual_uri cache never invalidates (docs/manual created / removed while the server runs keeps the old answer) | src/lsp/diagnostics.cpp Server::manual_uri | R3d.2b
- [x] lsp | R3c.2 shoulds + nits carried as R3c.3's first commits (refusal-rule tests, import stamp race) | editor-tooling-r3.md ### R3c.2 | R3c.2
- [ ] lsp | workspace build on the worker thread not run under G10 TSan (preempt / cancel / await paths) | src/lsp/features_workspace.cpp, src/lsp/workspace.cpp | R3c.3
- [ ] lsp | G8 tidy not run on new workspace files | src/lsp/workspace.cpp, src/lsp/features_workspace.cpp | R3c.3
- [ ] lsp | whole workspace rebuild per change, no per-file reuse (R3c.7 if D209 `references` budget misses) | D246, src/lsp/workspace.cpp | R3c.3
- [ ] lsp | `.cx` whose `module` name does not match its path is skipped from the index, only noted | D249, src/lsp/workspace.cpp | R3c.3
- [ ] lsp | disk edits outside watchers / didSave never refresh the index | D246 | R3c.3
- [x] lsp | workspace scan + symbol query = untrusted input: no fuzz yet (fuzz_lsp at R3c.8) | src/lsp/workspace.cpp | R3c.3
- [ ] lsp | fuzz_lsp 1 h per host (Linux ASan + a Windows run) not done; 15 min Linux only at R3c.8; Linux Debug + TSan suite not rerun at the R3c phase end | tests/fuzz/fuzz_lsp.cpp, LSP.md Limitations | R3c.8
- [ ] lsp | Windows libFuzzer build aborts on C++ exceptions thrown on the main thread (static CRT clang_rt.fuzzer) -> CRUX_FUZZ Linux-only; find a fix (ASan + /MD runtime, or -fsanitize=fuzzer with /EHsc) for Windows fuzzing | CMakeLists.txt CRUX_FUZZ | R3c.8
- [ ] lsp | fuzz_lsp: fixed one-package workspace; no disk mutations, manifests, multi-package or lockfile inputs; raw mode reads files its URIs name | tests/fuzz/fuzz_lsp.cpp | R3c.8
- [ ] lsp | review nit: completion probe base weak_ptr miss path (base restored when the probe did not consume it) untested | src/lsp/features_completion.cpp:683-690 | R3c.7
- [ ] lsp | review nit: cancelled / pre-disk-event probe recheck (probe_base dropped) untested | src/lsp/documents.cpp:812-828 | R3c.7
- [x] build | G8 clang-tidy fails on main in lane-A borrow files (shadow, sign-conversion, unnecessary-value-param, use-std-move; gate fix: plus 16 hidden behind them in src/lsp, src/source.cpp, src/doc/check.cpp, and G3 test_package_integrity schema pin stale since 26fb563); seen at R3c.8, not from that branch | src/borrowing.cpp, src/borrow_view.hpp, src/borrow_sparse.hpp | R3c.8
- [ ] build | G8 clang-tidy red after rebase onto aaa383c (~32 errors from lane B/C code landed since f4d38c7, FAST MODE skips G8). Fixed: src/doc (html, markdown, model, doc tests) at M phase end, features_actions.cpp + root_references at R3d.4, src/project_main.cpp:591. Left (lane B only): src/lsp/documents.cpp:361 (~Hold may throw) + :379 | src/lsp/documents.cpp | gate fix, M phase end
- [x] test | test_borrow_work_budget nested-loops CPU cap (10 s) (gate fix: no regression after sp3, cap 15 s for that case, D181) fails at 11.9-12.8 s CPU on the R3c.8 base (also run alone, host 26% load); branch touches no borrow code -> borrow cost regression or cap too tight on this host; bisect lane-A borrow commits | tests (conformance, ir-sink-equivalence) | R3c.8
- [x] lsp | review should: local module named like a dep alias (src/vortex_common.cx + dep vortex_common) resolved by synthetic import, local dropped | src/lsp/workspace.cpp:170, src/modules.cpp:57-75 | R3c.3
- [x] lsp | review should: `workspaceFolders: null` (no folder open) falls back to rootUri and indexes it | src/lsp/features_workspace.cpp:154-164 | R3c.3
- [ ] perf | review nit: same_spellings allocates std::set per top-level call; add fast path | src/checker.cpp:287-290 | R3c.3
- [ ] lsp | rename collision check file-granular (qualified `m::newName` in an affected file refuses); no real scope index | D250, src/lsp/features_rename.cpp | R3c.4
- [ ] lsp | rename: builtin type names (`i32` ...) not refused; no `changes` fallback when client lacks documentChanges | D250, src/lsp/features_rename.cpp | R3c.4
- [ ] lsp | rename: edit cap (100001 sites) + outside-folder edit site untested; G8 tidy / G10 not run on features_rename.cpp | src/lsp/features_rename.cpp | R3c.4
- [x] lsp | review should: local-scope collision assumes units[0] = document module; only fn/struct/enum starts, impl blocks missed (no `impl` in the language: consts / aliases / globals added) | src/lsp/features_rename.cpp:218-244 | R3c.4
- [x] lsp | review should: alias detection needs every SymbolReference.declaration span = exact name bytes (fields, variants, methods, consts?) -> possible wrong edit (spans verified per kind by test; resolver fallback to a whole-item span now refused) | src/lsp/features_rename.cpp:146 | R3c.4

## Borrow engine (lane A)
- [ ] perf | Linux perf-gate borrow_work pin stale since sp2 (+ sp3 per-reference charges 2.67x on Win) -> re-record at next G4 | tests perf-gate | R4a+ sp2/sp3
- [ ] borrow | CLOSE_CHECK hook-only depth scaling fails (no gate runs it) | borrow-sparse.md Notes ### sp3 | R4a+ sp3
- [ ] test | nested-loops budget case cap 15 s (D181) -> back to 10 s once sp7 recalibrates forward units (~1.1 us / unit Debug) | tests/test_compiler.py test_borrow_work_budget | R4a+ sp7
- [ ] borrow | review nit: RefSet def() / check() / message() all return const LoanSet&, so a wrong-tag use compiles; distinct view types when sp6e+ give tags meaning | src/borrowing.cpp RefSet | R4a+ sp6a
- [ ] borrow | a body failing before `analyse()` sizes `replaces_parameters` -> E0210 destructor pass indexes [0] out of range (Debug assert hang); only the sp6b fault hook could, now moved after analyse; guard the index | src/borrowing.cpp check_borrow_functions E0210 loop | R4a+ sp6b
- [ ] borrow | borrow-diff-slow (slow model tier --oracle) not run in sp6b; G2 fast `borrow-diff` only | CMakeLists.txt borrow-diff-slow | R4a+ sp6b
- [ ] borrow | D182 dense replay on every sparse reject: revisit at sp6j flip (dense engine goes test-only; sparse needs own first-error order or keep dense for diagnostics); "sparse first error differs" 26 on fast corpus, info only | src/borrowing.cpp check_body | R4a+ sp6c
- [ ] borrow | D186 unite mask: a subtree only b has is shared in whole (no join), so b's stale refs on x become effective if a indexes x without holding it; check / test when sp6d4 makes stale refs live | src/borrow_view.hpp Dense::unite | R4a+ sp6d3
- [ ] borrow | D401 A coverage measured on the fast corpus only (0 misses); slow tier / ctest corpus not counted; other implicit loan sites (method receivers, scrutinee reborrows) rely on the guard + dense rerun | src/borrow_cfg.cpp Builder, src/borrowing.cpp add_loan | R4a+ sp6d3
- [ ] borrow | CLOSE_CHECK hook :1892 (dense index ⊇ holders with refs) not adapted to stale refs yet (no stale refs until sp6d4); sp6d4 must allow stale iff sparse + not in A | src/borrowing.cpp prune close_check | R4a+ sp6d3
- [ ] borrow | AddressedMiss rerun not combined with CLOSE_CHECK / CROSSCHECK in a test; D189 extra sparse runs only listed on the shapes corpus (0) | tests/test_borrow_harness.py | R4a+ sp6d3
- [ ] borrow | sp6c: slow-tier --oracle not run (fast mode); a sparse reject at the error limit (recover's E0002 note) or a dense-replay E0002 refusal untested | src/borrowing.cpp check_body | R4a+ sp6c
- [ ] borrow | sp6d D184: a replay that runs out of budget keeps the partial replay's borrow facts (sparse facts already cut); slow-tier --oracle not run (fast mode) | src/borrowing.cpp check_body | R4a+ sp6d
- [ ] borrow | sp6d2: A set (`Graph::addressed`) has no direct test (completeness guard = sp6d3 `add_loan` miss); canonical-point purity of `Arm` with bindings untested; slow-tier --oracle not run (fast mode) | src/borrow_cfg.cpp address_root, src/borrow_ssa.cpp canonical | R4a+ sp6d2
- [ ] borrow | sp6c review perf nit: nested-loops CPU A/B Debug, 3 runs, no host lease, vs sp6base 735f079 (not main tip; same code at the 3 sites) | src/borrowing.cpp store / match arm / capture | R4a+ sp7
- [ ] borrow | sp3 fix verified by builder evidence (borrow_diff hard 0 on 127k bodies, CLOSE_CHECK sweep), no re-review | src/borrowing.cpp branch_if / Binary | R4a+ sp3

- [x] lsp | review should: inlay call skipped when callee name end outside range though args inside | src/lsp/features_hints.cpp:309 | R3c.5b
- [ ] lsp | review nits: receiver skip assumes value.method(); refreshSupport path untested | src/lsp/features_hints.cpp:355, tests/test_lsp.py:688 | R3c.5b

- [ ] lsp | bug-carry review nits: hints walk every call before range end (perf on big files); no-imports placement matches identifier `module` w/o module decl; modules.cpp:63 dep path probed twice | src/lsp/features_hints.cpp:71, features_actions.cpp:287, src/modules.cpp:63 | r3c-bugs-1

## Tooling (lane C)
- [ ] bench | T1.5 part 2 publish: Linux T1/T2 CPU + T3 wall rows not finished (stopped fast mode; Windows CPU json kept C:\repos\tmp\t1-timed-keep); T1 phase end gate + push -> HX1 | phase_end.ps1 -Only B0,T1,T2,T3, gate-speed-t1.md ### 5 | T1.7
- [x] tests | C bench 2: full `conformance` + `lsp-incremental-full` not run after the hang-guard scaling (closed C bench 4: 232 OK 69 s / 300 seq 0 fail 147 s, gate-speed-t1.md `### G2 load flake`; mid-run load residual stays D337) (FAST MODE: only conformance-smoke / lsp-incremental in G2); load starting inside one long harness process unseen (D337) | tests/test_compiler.py, tests/host_timing.py | C bench 2
- [x] lsp | C bench 3: D209 rows (D338) measured Windows only, one leased run; no Linux Release build in WSL -> paired Win + Linux `--check` still owed (closed C bench 4: leased pair Win + Linux Release, editor-tooling-r3.md `### C bench 3` "C bench 4 pair"; only miss = completion -> next line) | scripts/lsp_bench.py, benchmarks/lsp/2026-11-21 | C bench 3
- [ ] lsp | C bench 3 D209 rows: completion p95 still misses on both OSes (Win 76.5, Linux 58.9 vs 40 ms; D257; p50 5.0 / 2.2 -> a slow tail) -> measure -> profile -> fix | src/lsp completion, scripts/lsp_bench.py | C bench 4
- [ ] tests | C bench 3: cap test ~10 s Debug (1 MiB doc) in a G2 lsp shard; not shown failing with the cap removed (FAST MODE) | tests/test_lsp.py test_semantic_tokens_cut_at_the_cap | C bench 3
- [x] tests | G2 load scale (closed C bench 2, D337: per-process sample, guards scaled, Stopwatch fallback logged, ctest gates-timeout-scale; residual: load starting inside one long harness process unseen): sampled once before ctest (load arriving mid-run not seen); test_lsp.py `timeout=60` `crux new` / `timeout=30` tcp runs + other harnesses (lsp-incremental, conformance) not scaled; Stopwatch wall fallback when no CPU reading; no unit test of Get-TimeoutScale | tests/host_timing.py, scripts/gates.ps1 Get-TimeoutScale | C bench 1
- [ ] doc | `](#get)` with item `get` + heading `## get`: no doc-check warning (D335, doc-only rule) | src/doc/html.cpp rename_headings | C bench 1
- [x] docs | T1.8 nits (closed C bench 2: filters anchored to the sharded names): borrow_diff.py:19 docstring ctest filter; editor-tooling-r3.md:624 lsp-incremental now 50 fast / 300 full; native-utf8-core.json:221 substring regex also hits shards | tests/borrow_diff.py, docs | T1.8

- [ ] manual | doc-test runner: no Linux run (G4 not run; cache already private via `--cache-root WORK/cache`); no timeout / multi-file negative tests beyond `file=../`; block count not capped | tests/test_manual.py | M step 1
- [ ] manual | `expect-output` only stub-tested: activate with a real chapter block once a print / stdout builtin lands | tests/test_manual.py check_block | M step 1
- [x] manual | `expect-panic` matches `: TEXT` anywhere in stderr -> a compile diagnostic message could match; anchor to the `P0001:` panic line | tests/test_manual.py:185 | M step 1 review (done C nits 1)
- [x] manual | a failing file= group counts as one failure (N blocks); blocks with an unknown attribute are not counted in `blocks` | tests/test_manual.py:217-233 | M step 1 review (done C nits 1)
- [x] manual | contradictory attrs accepted: `compile run`, duplicate `file=` path inside one group (later block overwrites) | tests/test_manual.py parse_attrs / mode_of / run_group | M step 1 review (done C nits 1: also `ignore` + a mode)
- [x] manual | `--docs` as last arg without a value -> IndexError, not usage text | tests/test_manual.py:278 | M step 1 review (done M phase end)
- [ ] manual | invalid-annotation blocks (12-targets E0120 / E0121) cannot pass `crux fmt --check` (FMT0003, unformattable by design); runner has no fmt check anyway | docs/manual/12-targets.md | M step 2 slice 3
- [x] doc | doc_comment: no CRLF fixture, no BOM-first-line module doc test (was a bug: BOM bytes counted as code before the `///`, module doc orphaned; fixed), no tag-inside-indented-fence case; block size / tag count not capped (done C nits 2: tests + BOM fix; no caps by design, D333: every pass is linear in the held source) | src/doc/doc_comment.cpp, tests/doc_comment.cpp | M step 5
- [x] doc | W0701 only returned by attach_doc_comments, not reported by cruxc yet (step 2 `--doc-check`) | src/doc/doc_comment.cpp attach_doc_comments | M step 5 (done M step 6)
- [ ] doc | doc checks: dependency / std units not checked; no std / `--deny-missing-docs` error promotion (W0700 / W0707) | src/doc/check.cpp check_docs | M step 6 -> step 8
- [ ] doc | doc checks: `@fails` on alias of an enum untested (methods, `@target` orphan filter, two-module project, source-order sort done C nits 2) | src/doc/check.cpp, tests/test_compiler.py test_doc_checks | M step 6
- [ ] doc | links: no tests for `@target`-dropped targets (method `Type.method` + module-alias `alias::Item` tested C nits 2) (dropped items do not resolve: link to a windows-only item fails on linux); links not visibility-checked; `{@link` split over two `///` lines not joined | src/doc/model.cpp resolve_link / doc_links | M step 7
- [ ] doc | JSON: signature = declaration source text (whitespace folded), not a type model with resolved type ids; field signature lacks `pub`; package version null outside crux (D319, D328); no schema file / validator; no size cap on output | src/doc/json.cpp | M step 7
- [ ] doc | markdown: non-ASCII = word char / never space (D322; Python uses Unicode classes, ` ` / `—*x*` differ); differential fuzz done C nits 3 (D334, 0 divergences in ~60k cases; D322 chars left out of the alphabet, not fuzzed); no size cap on input | src/doc/markdown.cpp, tests/doc_markdown_diff.py | M step 8
- [ ] doc | links: dependency-package modules not linkable by alias path (`{@link dep::x}` without import; resolver has no source plan) | src/doc/model.cpp resolve_link | M step 8
- [ ] doc | `Source::warnings` reported only by cruxc check; LSP does not surface doc warnings | src/crux.hpp Source, src/lsp/diagnostics.cpp | M step 6
- [ ] doc | markdown fuzz: no tables-in-lists / quote-in-list / deep nesting shapes, no coverage feedback; HTML site (render_site) not fuzzed | tests/doc_markdown_diff.py | C nits 3
- [ ] doc | markdown `repr`: non-ASCII non-printable code points pass through (Python escapes them, e.g. `\xa0`) | src/doc/markdown.cpp repr | M step 9
- [ ] doc | site anchors: (member / free-item / heading-id clash fixed C nits 2: `#Owner.member`, `doc-<id>`; heading ids duplicated across two bodies on one page still unchecked) placeholder text lands in heading ids (lowercased marker, never swapped) | src/doc/html.cpp detail / body | M step 9
- [ ] doc | site signatures: type linking by identifier scan (same module -> id -> unique name), no resolved type ids in JSON; ambiguous names unlinked | src/doc/html.cpp signature | M step 9
- [ ] doc | site: no interface impls on type pages (no interfaces in the language until R4d, D329); pages of dependency packages not built; stale pages in DIR not removed | src/doc/html.cpp, src/project_main.cpp | M step 10
- [ ] doc | `crux doc --open`: untested (tests never launch a browser; no opener seam); opener exit / missing opener ignored silently; detached spawn (slice 2) not run on Linux / macOS | src/project_main.cpp open_detached | M step 10
- [ ] doc | `@example`: (no fence = W0711 done C nits 2, D333; no count / size cap by design) examples cannot import the documented package (no module root in JSON); no Linux run | src/doc/doc_comment.cpp doc_examples, tests/test_manual.py run_doc_json | M step 10 slice 2
- [ ] doc | std pass: `doc-examples-std` ENTRY = `examples/imports` fixture (retarget to `stdlib/` in R2); `--deny-missing-docs` flag not built; raw HTML / image (W0708) not reported so not promoted; ~~std = module name only~~ (D332: `--std-root`, M phase end); no selftest for `--module-root` (ctest only) | tests/test_doc_examples_std.py, src/doc/check.cpp promote_std | M step 11
- [ ] doc | `--std-root` accepted (ignored) on `cruxc build` / `run`, not an E0005 like `--doc-check`; `crux doc` passes no std root (no std package until R2: bake the shipped std root in then) | src/main.cpp, src/project_main.cpp | M phase end
- [x] doc | markdown: `[[[[...` with no `]` (and `[x]` without `(`) rescans to the end per `[` (quadratic like the old emphasis; input = own entry-package docs only) | src/doc/markdown.cpp match_link | M phase end (done C nits 1: LinkScan right-to-left tables, also `[a](bb[a](bb` without `)`)
- [ ] doc | site page stems: ~~Windows device names (`con`, `nul`, `aux` ...) as module / type stems not renamed~~ (done C nits 1: `_con`, per segment); page-path containment check in `cruxc doc` has no direct test (claim sanitizes first) | src/doc/html.cpp claim, src/main.cpp doc html writer | M phase end
- [ ] doc | `test_manual.py --doc-json` runs examples = arbitrary code by design (trusted repo JSON only); no example count / size cap | tests/test_manual.py run_doc_json | M phase end
- [x] doc | phase end: search.js never run with JS on (closed C bench 2: tests/doc_search_harness.js node + fake DOM in doc-site; a real-browser look stays in the M user sign-off) | src/doc/html.cpp search_script | M phase end
- [ ] doc | phase end: commit 023f6fb not built alone (built with d4bf787 on top, independent hunks) | src/doc/html.cpp search_script | M phase end
- [x] doc | render_site JSON validation only checks type ids; duplicate ids / member ids not under their owner still render (last url wins) | src/doc/html.cpp render_site | M step 10 slice 2 (done C nits 1)
- [ ] doc | page stems (D327): case fold ASCII only (non-ASCII type names differing in case can still clash on macOS / NTFS); `-2` order depends on JSON order, so URLs can shift when a clashing type is added | src/doc/html.cpp claim | M step 10
- [x] doc | search: no browser test of search.js (closed C bench 2: doc-site test_search_js_runs, node harness) | src/doc/html.cpp search_script | M step 10
- [x] doc | search: summaries are raw Markdown text in rows (closed C bench 4: `plain_text` in src/doc/editor.cpp for search + all.html rows; doc-comment + doc-site tests) (`{@link Point.x}` shows literally) | src/doc/html.cpp entries | M step 10
- [ ] doc | search: no cap on index size (rows = documented items, linear in source; a cap would be a source-tree limit, so left open: size it lazily / shard if a big std makes it slow) | src/doc/html.cpp search_script / search_index | M step 10
- [ ] doc | `crux doc`: no test for a dependency-package project (only entry docs built), `--error-limit` passthrough untested, protects_input pre-check has no test (pages are `.html`, inputs `.cx`) | tests/test_project.py | M step 10
- [ ] doc | site tests: no JS-off / offline browser check, no multi-directory source paths, no CRLF source page case | tests/test_doc_site.py | M step 9
- [ ] manual | `--target` / packages (`crux` + crux.toml) shown only as `text` / `ignore` blocks: runner has no flags or multi-package mode | docs/manual/10-modules.md, 12-targets.md | M step 2 slice 3

## Parked
- (none yet)
- [ ] lsp | semantic tokens: no random-edit delta == full oracle (one example edit only) | tests/test_lsp.py test_semantic_tokens_delta_matches_full_after_an_edit | R3c.5
- [ ] lsp | semantic tokens: import module prefixes + receiver type of `fn T.m` untokenized; field uses lack `public`; `defaultLibrary` unset | src/lsp/features_tokens.cpp semantic_data | R3c.5
- [x] lsp | semantic tokens: 200000-token cap untested; (closed C bench 3: test_semantic_tokens_cut_at_the_cap + 2k row 5.6 / 0.98 ms) D209 20 / 5 ms measured on a ~500-line doc only (1.5 / 0.4 ms), no 2k-line case | src/lsp/bounds.hpp max_semantic_tokens, scripts/lsp_bench.py | R3c.5, R3c.7
- [ ] lsp | review nit: token tests ASCII-only, utf-16 default; no multibyte / text-before-token case | tests/test_lsp.py test_semantic_tokens_full_golden | R3c.5
- [ ] lsp | review nit: cap hit -> showMessage on every full/delta/range request (spams per keystroke) | src/lsp/features_tokens.cpp:313 | R3c.5
- [ ] lsp | inlay hints: 5000 cap + `workspace/inlayHint/refresh` on settings change untested; no multibyte case | src/lsp/features_hints.cpp inlay_hints | R3c.5b
- [ ] lsp | inlay hints: type hint uses hover display (`main::Inventory`, module-qualified); no short form / hint tooltips / clickable label parts | src/lsp/features_hints.cpp binding_type | R3c.5b
- [ ] lsp | inlay hints: call args scanned lexically per call (`scan_text` once per request, whole doc even for a small range); no hints on unclosed calls / stale analysis | src/lsp/features_hints.cpp inlay_hints | R3c.5b
- [ ] lsp | inlay hints: `from p` placed by backward whitespace skip from the body; a comment between result type and body puts it after the comment | src/lsp/features_hints.cpp borrow sources | R3c.5b
- [ ] editors | VS Code host test not run (`tsc --noEmit` passed on a scratch copy); Zed `cargo check` only, no live Zed / VS Code check of hint settings | editors/vscode/src/extension.ts, editors/zed/src/lib.rs | R3c.5b
- [ ] borrow | sp5 crosscheck not run on full ctest / borrow_diff slow corpora / model slow (fast only) | tests/borrow_diff.py --tier slow --candidate-env CRUX_INTERNAL_SPARSE_CROSSCHECK=1 | R4a+ sp5
- [ ] borrow | sp5 libFuzzer borrow stage with the crosscheck (a8 run count) not run | tests/fuzz_frontend.cpp stage 3 | R4a+ sp5
- [ ] borrow | sp5 crosscheck never shown to fire (no mutation proof that a missed def -> E9000) | src/borrow_sparse.hpp Shadow::check | R4a+ sp5
- [ ] lsp | code actions: E0310 arms omit payload fields (result-bearing payload -> E0301 after apply); value-match arm copies another arm's expression; no arms for `ok`/`err` matches | src/lsp/features_actions.cpp E0310 | R3c.6
- [ ] lsp | code actions: E0100 import path from `display_name` + package entry heuristic; not checked that the doc's package depends on the candidate's package; import line placement is textual | src/lsp/features_actions.cpp E0100 | R3c.6
- [ ] lsp | code actions: E0111 parses checker message text (`'NAME' is private to module M`); methods / fields / enum payload privacy get no action; `pub ` inserted at line start (attribute on same line -> wrong spot) | src/lsp/features_actions.cpp E0111 | R3c.6
- [x] lsp | review should: E0100 import placement without imports used text.find("module ") -> header comment hit | src/lsp/features_actions.cpp E0100 | R3c.6
- [x] lsp | review should: E0104 `if let` / `while let` check lacked an identifier boundary (`motif let`) | src/lsp/features_actions.cpp E0104 | R3c.6
- [ ] lsp | code actions: no tests for refusal outside roots, multibyte positions, range filtering, 20-candidate cap | tests/test_lsp.py code_action | R3c.6
- [ ] lsp | auto-import completion: no tests for 50-item cap, type-slot path, probe-imports fallback, `#`/`@` labels | src/lsp/features_completion.cpp auto_imports | R3c.6 slice 2
- [ ] lsp | call hierarchy: outgoing scans all index references + `enclosing` linear per site (perf at 100k); no cap / multibyte / method tests; no open-doc overlay newer than index | src/lsp/features_hierarchy.cpp | R3c.6 slice 2
- [ ] lsp | review nit: E0204 ` from NAME` placed by whitespace walk back from `{`; comment before `{` -> wrong spot | src/lsp/features_actions.cpp:316 | R3c.6 slice 2
- [x] lsp | review nit (carried to R3c.7 first commit): auto-import offers `import m::x;` when `import m;` already present (should offer `m::x`) | src/lsp/features_completion.cpp auto_imports | R3c.6 slice 2
- [ ] lsp | qualified auto-import: alias read textually from the import span (`as NAME`); no test for multi-segment module import (`import a::b;` -> `b::x`) or a module + symbol import of the same path | src/lsp/features_completion.cpp auto_imports | R3c.7
- [ ] lsp | bound map symbol-import skip: no failing-on-old test (needs a module and a symbol sharing one import path) | src/lsp/features_completion.cpp auto_imports names_symbol | R3c.7 slice 2
- [ ] lsp | probe recheck (D256): no differential edit+probe sequences in test_lsp_incremental.py (only 7 chained-vs-fresh completions); cancelled probe recheck untested | tests/test_lsp_incremental.py, src/lsp/documents.cpp Server::probe | R3c.7 slice 2
- [x] lsp | D209 rows import-set change (500 ms) + importing-docs refresh (1 s) unmeasured; (closed C bench 3, D338: rows measured Win Release leased; Linux pair -> new line) no leased paired Win + Linux `--check` run (host lease held) | scripts/lsp_bench.py | R3c.7 slice 2
- [ ] lsp | completion D209 p95 miss left (D273): first probe after open + `module`-line probe run full (~75 ms); warm probe base at idle? | src/lsp/documents.cpp Server::probe / job_for | R3d.1 slice 2
- [ ] lsp | D272 trust: no test for didOpen/didClose of another document between probes (overlay key change -> untrusted), none for a disk event during a probe; focus fix has no failing-on-old test (no observable wrong answer found) | tests/test_lsp.py | R3d.1 slice 2
- [ ] lsp | body-scoped probe (D270): no test with the cursor moving to another body between probes, none for a declaration-position probe recheck, signature body scope untested beyond rechecks counter | tests/test_lsp.py | R3d.1 slice 1
- [x] lsp | lsp_bench R3c rows: no smoke assertion on values (closed C bench 3: counts, bounds, p50<=p95<=max, warm 1 per start + run; numbers leased 2026-11-21) (only metric names), workspace warm one sample per run, R3c.7 slice 1 numbers unleased + Windows only | scripts/lsp_bench.py run_case | R3c.7
- [ ] borrow | sp5 slice 2 sparse-work still quadratic on chain / nloops3 / breaks (loan-set growth; needs regions, D158) | src/borrow_sparse.hpp Shadow::enter | R4a+ sp5 slice 3
- [ ] borrow | nloops3 sparse-work above 4.4 (14.65; slice 5 not built: needs static def set on Forward + sharing exactness condition, borrow-sparse.md Notes sp5 Slice 5) | src/borrow_sparse.hpp Shadow::enter / phi | R4a+ sp6 decides
- [x] borrow | sp5 Steensgaard may-defs (D174) built in sp5 slice 6 (MayDefs, crosscheck per Assign) | src/borrowing.cpp MayDefs | R4a+ sp5 slice 6
- [ ] borrow | sp5 slice 6 may-defs checked only on Assign steps (not `&mut` call args -> reinstate, returned-borrow stores in Binding / Expression) and only one example test; no fuzz run with crosscheck | src/borrowing.cpp may_def_check | HX1
- [ ] borrow | sp5 slice 4 non-head phi own-among-operands now grows subs (defensive; no program found that reaches it, no test) | src/borrow_sparse.hpp:420 Shadow::phi | HX1
- [ ] borrow | sp5 slice 3 copy hint only on whole-local `x = y` assign (not `var x = y`, arm binds, field copies, call returns) -> those stay base regions | src/borrowing.cpp copy_source | R4a+ sp6
- [ ] borrow | sp5 slice 3 references crosschecked only at block entries after the fixpoint (per-step = non-reference facts); stale dead / erased versions trusted via liveness, no test of a dead-then-redef-by-field path | src/borrow_sparse.hpp verify / finish | HX1
- [ ] borrow | sp5 slice 3 no slow corpora / full ctest / libFuzzer run with the crosscheck (fast tier only) | tests/borrow_diff.py | HX1
- [ ] borrow | sp5 Facts trie fixed depth 8 x 16-way (8 node copies per def, no empty-node pruning) | src/borrow_sparse.hpp Facts::set | R4a+ sp7
- [ ] lsp | explain: no embedded chapter text, no `cruxc explain`, codeDescription not gated on client codeDescriptionSupport, diagnostic_hover scans all diagnostics + stats the manual dir per hover | src/diagnostic_index.cpp, src/lsp/diagnostics.cpp | R3d.2
- [ ] lsp | cancelled-probe test has no failing-on-old symptom (invariant only); PROBE_STALL hold is timing based (sleep 0.4 s inside 1.5 s hold) | tests/test_lsp.py | R3d.2
- [ ] check | D267 partial: only example pins (four partial expectations); `cruxc doc` JSON schema_version stays 1.0 (not a check report) | tests/test_compiler.py | R3d.2
- [ ] lsp | typeDefinition parses the type out of hover detail text (no Type on SymbolReference); aliases / variants / generic args beyond the first struct or enum give no result | src/lsp/features_navigation.cpp detail_type | R3d.7
- [ ] lsp | E0102 `as` fix only for a whole primary expression; binary operands, literals with suffix, `?` / reference targets get none | src/lsp/features_actions.cpp E0102 | R3d.7
- [ ] lsp | E0101 fix is client command `editor.action.rename` without arguments (VS Code only; renames the symbol under the cursor); E0110 import offers only an exact path match, no alias; E0108 stub only for scalar / bool / optional results | src/lsp/features_actions.cpp | R3d.7
- [ ] lsp | D279 E0201 / E0203 borrow-instead-of-move action not built (no mechanical case; `moved here` note now exists, step 6 / user call) | src/lsp/features_actions.cpp | R3d.5
- [ ] lsp | loan region = holder reads only (no flow region: reads through member paths / writes through a holder are not marked); region only from the `&` / `&mut` characters, not from a holder variable or an implicit argument borrow; facts vanish while the file has a syntax error (hints blink off) | src/borrowing.cpp Expr::Name hook, src/lsp/features_workspace.cpp loan_region | R3d.6
- [ ] lsp | move hints / loan region: no test for imported-unit facts, a file with a borrow error (facts stop at the error), nor `moves` in the Zed settings round trip | tests/test_lsp.py | R3d.6
- [ ] borrow | facts seam: `LoanFact.live` now = holder reads (D282), E0206 / field-move E0201 note unchanged ("field moved here"), facts dedupe = sort per check (no meter charge), sink not fuzzed | src/borrow_facts.hpp, src/borrowing.cpp check_borrows | R3d.5
- [ ] lsp | `new mod::T` hover says `allocates own T` (display name, not the spelled `mod::T`); hover on the type name inside `new T {` is empty (checker records no link) | src/lsp/features_systems.cpp new_allocation | R3d.5
- [ ] lsp | typeDefinition matches a word against display_name of struct / enum keys; user generics do not exist yet (M4), so `Box[i32]` instantiations are untested: match on the generic declaration when generics land | src/lsp/features_navigation.cpp type_definition | R3d.4
- [ ] lsp | E0108 stub: methods are plain module functions (`fn Point.sum`), so they are covered; only non-scalar results (struct, array, Result) get no action | src/lsp/features_actions.cpp | R3d.4
- [ ] doc | editor `link_text` duplicates the html.cpp `{@link}` scanner (fence / code-span rule); share one scanner | src/doc/editor.cpp link_text, src/doc/html.cpp body | crux-doc 4
- [ ] doc | unnamed `@fails text` (non-enum fails) shows its first word as a code name in editor Markdown (DocTag.argument) | src/doc/editor.cpp editor_markdown | crux-doc 4
- [ ] lsp | `////` no longer shows as docs: no LSP test; VS Code extension.ts manifest watcher not type-checked (no node_modules in worktree), test:host not run | src/lsp/docs.cpp, editors/vscode/src/extension.ts | crux-doc 4
- [ ] lsp | Docs::entry byte budget counts lines but no longer cuts them (parse_doc_comment copies whole `///` lines) -> one huge doc line bypasses max_completion_doc_bytes | src/lsp/docs.cpp:30-38 | crux-doc 4 review
