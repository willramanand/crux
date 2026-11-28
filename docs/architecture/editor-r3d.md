# R3d editor "feels fantastic"

ROADMAP R3d (after R3c, before H1). Builds on `editor-tooling-r3.md` (R3a-R3c, D201-D258); calls here D259+.

## Problem
R3c editor = correct + complete (diagnostics, nav, refs, rename, tokens, hints, actions) but "feels okay"
(`docs/editor-feedback.md`). Crux's edge = ownership + systems detail; editor hides both:
- Ownership invisible: borrow checker stops at the first error per body (`source.fail`), `Diagnostic::related`
  carries one note (E0202 `"<kind> loan taken here"`, borrowing.cpp `access`; moved field `"field moved
  here"`, `check_moved`). Plain E0201 / E0203 (`require_ready`) = no move site. No move / loan data leaves the
  checker.
- Systems facts hidden: `StorageLayout {size, align}` per nominal type exists (crux.hpp:942, checker layout pass),
  hover shows none of it; const values, active `@target` branch, `new T {}` sites not shown.
- Error codes = bare strings; manual ch.13 "Code index" table is the only explanation; no `crux explain`.
- No run / test entry from the editor; no `textDocument/typeDefinition`.
- Latency: completion p95 ~100 ms, signature ~26 ms vs D209 40 / 15 (D257): floor = one root recheck (~27 ms).
- Open decisions: D237 (hover `pkg::mod::Name` vs diagnostics `pkg::mod.Name`), D227 (`checks.types = not_run`
  after recovered syntax errors although what parsed was checked).

## Approach
- Latency first: probes (completion / signature) skip the borrow check and recheck only the function body that
  contains the cursor when the edit stays inside it; full root recheck otherwise (D259).
- Borrow export seam, not borrow internals: lane A rewrites the engine (borrow-sparse.md sp6). R3d adds one small
  header `src/borrow_facts.hpp`: `struct BorrowFacts { std::vector<MoveFact> moves; std::vector<LoanFact> loans; }`
  (`MoveFact {Span site; Span value; bool certain;}`, `LoanFact {Span taken; bool mut; std::vector<Span> live;}`),
  optional `BorrowFacts*` sink on the borrow-check entry. Engine fills it at its existing report points (move
  recorded, loan created, loan live at a point); null sink = zero cost. Diagnostics side: E0201 / E0203 gain a
  related `"moved here"` note from the same move record. Only these hooks touch borrowing.cpp; sp6 keeps them
  (one contract test both engines pass) (D260).
- Ownership in editors: move-site inlay hints (`moved` label, kind = custom, setting `crux.inlayHints.moves`);
  loan region for the reference under the cursor = `documentHighlight` ranges of the loan's live spans (works in
  Zed + VS Code with no custom request) (D261).
- Systems hover = extra markdown block under the declaration: `size N, align A` + per-field offset / padding for
  structs (from the layout pass, active target); `const` folded value; on a `@target` item which branch is active
  for the configured target; on `new T {}` -> `allocates own T (N bytes)`. Values for the active target only (D262).
- Error codes: `crux explain E0202` prints the ch.13 index row + the linked chapter section. Text compiled in from
  a generated table `src/diagnostic_index.inc` (`scripts/gen_diagnostic_index.py` from
  `docs/manual/13-diagnostics.md`; ctest checks it is in sync) (D263). LSP: diagnostic `codeDescription.href`
  = manual page anchor (site URL from M step 3; local file URI until published) + hover on a diagnostic range
  shows the explain text (D264).
- Quick fixes: one code action per common code with a mechanical edit (step 3 list); no guessing fixes.
- Run / test: VS Code `codeLens` (`Run` above `fn main`; tests = `tests/*.cx` files, one program each, so
  `Test` sits above `fn main` of a file under `tests/` and runs `crux test`; terminal task); Zed `runnables.scm` query + `tasks.json` with `crux run` / `crux test` (D265).
- Type definition: `textDocument/typeDefinition` -> the nominal declaration of the expression's type (through
  `own` / `&` / `?` / arrays to the element). Implementations wait for R4 interfaces.
- D237 default: diagnostics spell `pkg::mod::Name` like source + hover (D266). D227 default: new check value
  `partial`, diagnostics JSON schema 1.0 -> 1.1 (additive value) (D267).
- Polish pass: checklist = `docs/editor-feedback.md` rows + R3b / R3c sign-off notes; if the user has listed
  nothing by then, default list in step 7 (D268).
- DAP last: needs H1 debug info (PDB / DWARF 5); wraps `lldb-dap` / VS Code `cppvsdbg` config with Crux source
  maps, no own debug engine (D269).

## File map
- `src/lsp/documents.cpp` probe recheck (function-body scope, borrow skip); `src/lsp/worker.cpp` job kinds.
- `src/borrow_facts.hpp` (new seam); `src/borrowing.cpp` hook calls only; sp6 engine same hooks.
- `src/lsp/features_hints.cpp` move hints; `features_navigation.cpp` loan highlight + typeDefinition;
  `features_symbols.cpp` / hover renderer for systems block; `features_actions.cpp` quick fixes;
  `src/lsp/diagnostics.cpp` codeDescription + related; `src/lsp/server.cpp` capabilities.
- `src/project_main.cpp` `explain` subcommand; `src/diagnostic_index.inc` + `scripts/gen_diagnostic_index.py`.
- `src/source.cpp` D237 spelling; `src/main.cpp` + diagnostics JSON writer D227 `partial`.
- `editors/vscode/src/extension.ts` code lens + commands, `package.json` settings; `editors/zed/languages/crux/`
  `runnables.scm`, `editors/zed/` tasks; `docs/LSP.md`, `docs/manual/13-diagnostics.md`, `editors/*/README.md`.
- Tests: `tests/test_lsp.py`, `tests/test_compiler.py`, `editors/vscode/test/`, `scripts/lsp_bench.py`.

## Steps: R3d (FAST MODE, each < 1 h; slice if over)
1. [O] Latency (D257, D259; slice 1 done D270 / D271, slice 2 done D272 / D273): probe skips borrow check; edit inside one fn body -> recheck that body only (other
   bodies + declarations reused from `probe_base`), counter `probe_body_rechecks`. Check: `lsp_bench.py` Win
   Release 100k paired base/new, completion <= 40 / signature <= 15 ms p95 or new call with the floor measured;
   completion suite + `test_completion_probe_rechecks_match_fresh_probes` pass.
2. [x] (slice 1 done: explain, index, codeDescription, hover, `partial`; slice 2 done: D266 `::`, D276, D277) Error codes (D263, D264) + D266 + D267: `crux explain`, generated index + sync test, codeDescription,
   diagnostic hover; diagnostics `::` spelling (update goldens, reason in commit); `partial` check value.
   Tests: explain E0202 / unknown code, LSP codeDescription present, JSON `partial` after recovered syntax error.
3. [x] (done D278 / D279: E0201 / E0203 action has no mechanical case) Quick fixes + type definition: actions for E0108 (insert `return` stub), E0201 / E0203 borrow instead of
   move (insert `&` only when mechanical: the moving use is an argument whose callee parameter type is `&T` /
   `&mut T` of the moved value's type `T`; any other move site -> no action, decide-later note), E0101 (rename
   duplicate, triggers rename), E0110 (add import), E0102 literal width mismatch (cast suffix) - only where the
   edit is mechanical; `typeDefinition`. One test each.
4. [x] (done D280) Systems hover (D262): layout block (size / align / field offsets / padding), const value, active
   `@target` branch, `new` site. Tests: struct with padding on x64, const, `@target` item, `new`.
5. [x] (done D281; `live` spans + D279 action -> step 6) Borrow seam (D260): `borrow_facts.hpp`, hooks in borrowing.cpp, E0201 / E0203 `moved here` note.
   Coordinate with lane A (sp6 branch must add the same hooks; contract test `test_borrow_facts` in
   borrow-harness). Tests: facts for move + shared / exclusive loan, note on E0201. Reviewer high (borrow code).
6. [x] (done D282 / D283; D279 `&` action stays out: no mechanical case) Ownership in editor (D261): move inlay hints + setting, loan-region documentHighlight, related info
   already mapped (check both notes reach `relatedInformation`). Tests in test_lsp.py.
7. [x] (done D284) Run / test (D265) + polish pass (D268) + R3d phase end: code lens VS Code, Zed runnables + tasks; checklist
   fixes; version bump (0.3.19, extensions 0.4.0), docs, sign-off checklist in ROADMAP, phase-end gates.
   Default checklist: hover never empty on a name, no flicker of tokens / hints while typing, quick fix on every
   error with a mechanical edit, completion first item = right one in common slots, error squiggle narrow.
8. [O] DAP (D269), after H1.3 debug output: launch config (VS Code `crux` debug type -> lldb-dap / cppvsdbg),
   Zed debug adapter config, breakpoints / stepping / locals on a sample; scripted debugger test (H1 rule).
   May run inside H1; R3d sign-off does not wait for it.

## Verification
- Per step: build + targeted tests above; exit gate `gates.ps1 -Gates G1,G2` on the rebased tip.
- Step 1 keeps its own measurement (paired, `scripts/host_lease.py`, CPU time). Phase end (step 7): G1 G8 G2 G7 G3,
  fuzz_lsp replay, security review (new request schemas: typeDefinition, codeLens, explain args; caps in bounds.hpp).
- Sign-off (user, both editors): moved-value markers, loan highlight, hover layout, explain link, run / test lens,
  quick fixes, completion feel at 100k.

## Calls (planner defaults; user may overrule)
259. D259: probes skip borrow check (borrow errors come from the edit analysis, not probes) + function-body-only
     recheck when the change stays inside one body; root recheck otherwise.
260. D260: borrow export seam = `src/borrow_facts.hpp` POD facts + optional sink; no LSP reads of engine state.
     Both engines (dense + sp6 sparse) fill it; contract test guards it. Facts for the first failing body stop at
     the error (fail-fast stays).
261. D261: loan region via `documentHighlight` (no custom request, works in Zed); move markers = inlay hints.
262. D262: systems hover values for the configured target only; padding listed per gap, not per byte.
263. D263: `crux explain` text generated from manual ch.13 (single source), committed `.inc` + sync ctest.
264. D264: `codeDescription.href` -> manual page anchor; until the site URL exists, a local `file://` URI of
     `docs/manual/13-diagnostics.md` when inside the repo, else omitted (hover text still works).
265. D265: run / test via VS Code code lens + Zed runnables / tasks, both shelling out to `crux`; no LSP
     `workspace/executeCommand` runner.
266. D266 (closes D237): diagnostics switch to `pkg::mod::Name` (source + hover spelling); goldens re-recorded.
267. D267 (closes D227): new check value `partial` (types checked on what parsed); JSON schema 1.1, additive.
268. D268: "feels great" checklist = editor-feedback.md + sign-off notes; default list (step 7) if empty.
269. D269: DAP = config over existing adapters (lldb-dap, cppvsdbg), no own adapter; after H1.3.
270. D270 (R3d.1): body scope = a probe recheck re-runs the root's declaration phases + checks only the root
     function body holding the cursor (`ResolutionIndex::probe_focus`); other root bodies are skipped, not
     reused (a probe reads none of their results). Applies to every probe recheck (edit inside or outside a
     body: declarations rerun anyway). Full probes (first after open / disk event, fallbacks) check every body,
     so they stay the reference the chained-vs-fresh test compares against.
271. D271 (R3d.1): measured floor of a probe recheck at 100k = disk revalidation of the base in
     `base_blocker` (237 `inputs_log` probes incl. 23 `fs::canonical` + 22 import stamps, ~20-60 ms Win,
     host-load dependent) + copying the other units' references (~4-8 ms); checking itself ~0.06 ms. D209
     completion 40 / signature 15 still MISS -> slice 2 cuts revalidation (below).
272. D272 (R3d.1 slice 2): a probe recheck trusts its base's disk view (skips base_blocker's
     file-system probes + disk stamps; open documents' texts still compared) while no disk event
     (watch / save / forget_bases) arrived after the job that last checked it and the same set
     of documents is open. Edit analyses never trust: an external write with no watch event is
     read by the next edit (test); probes see it at the next watch event. Probe rechecks move,
     not copy, the other units' references (the base is the probe's alone).
273. D273 (R3d.1 slice 2): completion p95 40 still MISS at 100k (73 ms) only from full probes:
     the first probe after open and a `module`-line position (`module name` fallback) = 2 of
     30 samples, ~73-84 ms; the other 28 = 3-8 ms. Default: accept for R3d (D209 kept); a
     later slice may warm the probe base at idle after the first diagnostics.
274. D274 (R3d.2): `crux explain` prints the index row + each linked chapter (number, title, the `##`
     section where the code is first shown, `docs/manual/<file>#anchor`); it does not embed chapter
     text (the manual site, M step 3, owns rendering). Codes without a chapter point at the index.
     Lives in `crux` (project_main), not `cruxc`. Anchors are GitHub-style slugs of the heading.
275. D275 (R3d.2): `codeDescription.href` = first linked chapter section (else the index row) under the
     repo's `docs/manual` (nearest ancestor of the file holding `13-diagnostics.md`), always emitted
     when found (not gated on the client's `codeDescriptionSupport`: clients ignore unknown fields).
     Hover on a compiler diagnostic range = explain markdown; with a symbol under the error it is
     appended after the symbol's own hover (separator `---`).
276. D276 (R3d.2): D266 (`pkg::mod::Name` in diagnostics) moves to slice 2: internal names are
     `p_<id>.mod.Name` (with a plan) or `mod.Name` (single file, no plan), so the `.` -> `::` rewrite
     needs a module-aware token rule at the output boundary (`user_text`) plus golden churn across
     test_compiler / test_lsp; D237 mix (hover `::`, diagnostics `.`) stays until then.
277. D277 (R3d.2 slice 2): the `::` respelling runs when the checker / borrow phase merges its
     diagnostics (`spell_item_paths`, it knows the program's items), not in `user_text` (which only
     knows package identities); `user_text` then spells `p_<id>::`. Rule: a dotted run whose shortest
     prefix is an item (struct / enum / fn / const / alias) -> `::` up to that item, later dots stay
     (`lib::Point.create`, source spelling, not hover's `lib::Point::create`); a run equal to a module
     -> all `::`; `alias.X` (import alias) -> `alias::X`. Loader-phase (E0110 / E0112) text unchanged.

278. D278 (R3d.3): quick fixes beyond the plan text: E0108 `return` stub (zero value of an integer / float /
     `bool` / optional result, inserted before the body's `}`; no action for other result types), E0101 =
     client command `editor.action.rename` (no edit, D265: no `executeCommand` runner; Zed shows it but
     cannot run it), E0110 `import X;` when a workspace module spells exactly the written path, E0102
     numeric mismatch -> `as T` after a whole primary expression (name / member / call) that is the entire
     right-hand side or argument. A binary operand gets no action (its span is the operand only, `as` there
     changes the arithmetic). `typeDefinition`: the first struct / enum named in the value's type (through
     `&`, `own`, `?`, `Result`) from the hover detail; a type name goes to its own declaration; builtins none.
279. D279 (R3d.3): E0201 / E0203 "borrow instead of move" has NO mechanical case, so no action: a `move x`
     argument to a `&T` parameter is a type error (E0102) before ownership runs (`expected &(T), found own
     (T)`), and the diagnostic sits on the later use, not the move. The plan's condition cannot hold. Needs the
     step-5 `moved here` note to find the move site; then "replace `move x` by `&x`" where the callee takes
     `&T` is never reached either. Decide later: offer `&x` at a later use (read-only use of a moved value)
     is not equivalent. User review.
280. D280 (R3d.4): systems hover details. Layout block = size / align + one line per field (offset, size,
     align) + a padding line per gap and for the tail, from the checker's `nominal_layouts` (same offsets as
     lowering: declared order, natural alignment, no reorder); enums show size / align only; structs over the
     storage limit, poisoned, or with a field lacking a layout get none. Constant value only when the checker
     folded it (`Expr::constant` / `floating_constant`): integers decimal + hex from 10 up, bool, f64 shortest
     round trip. `@target` state: an active item lists its `@target::pred("value")` conditions + the target;
     a compiled-out item (`inactive` span, no symbol) hovers "Inactive: compiled out for target ...". `new T`:
     the checker records no link for the type of a `new`, so hover on the `new` keyword resolves the spelled
     path with `resolve_type_reference` from the root unit and answers `allocates own T (N bytes)`. The block
     appears at every use of the name, not only the declaration (same hover). User review.
281. D281 (R3d.5): seam details. Sink = optional `BorrowFacts*` 4th arg of `check_borrows`, thread-local
     while it runs, deduped per site after the fixpoints (bodies revisit); facts of every checked body, a
     failing body's stop at its error. `MoveFact.certain` is always true (a move expression always moves);
     `LoanFact.live` stays empty until step 6 fills it for documentHighlight. The whole-local move site
     lives in `Local::move_site` (`MoveSite`, == always true: state equality / fixpoints unchanged); a join
     keeps either side's site. Note text "moved here" (field moves keep "field moved here"). User review.
282. D282 (R3d.6): `LoanFact.live` = the reads of a holder that keep the loan live, not a flow region. New
     hook (8) `record_loan_use(source, loan.span, loan.mut, e.span)` in the `Expr::Name` read of
     borrowing.cpp: every loan in the read local's `references[].permits` (reborrows keep the origin
     loan). Raw `BorrowFacts::uses` are folded into `loans[].live` (sorted, unique) by `dedupe_borrow_facts`.
     Not live: writes through a holder (`*w = ..` is a place, no Name read), reads through a member path
     that never evaluates the Name. The LSP keeps the facts of the last full borrow check in
     `Analysis::facts` (probes skip the check, a syntax error stops before it: no facts, no hints). User review.
283. D283 (R3d.6): editor surface. Hint `moved` (no kind, padded left, tooltip "`x` moves here: later uses
     are errors") at the end of each moved value, setting `crux.inlayHints.moves` default on. Loan region =
     `documentHighlight` with the cursor on the `&` / `&mut` characters of a borrow (the operand keeps the
     symbol highlight; implicit argument borrows have no `&` and no region): the borrow + `live` spans,
     kind Read for `&`, Write for `&mut`. Both notes ("moved here", "field moved here") already reach
     `relatedInformation` (test). D279 action stays unbuilt. User review.
284. D284 (R3d.7): run / test lens is client-side (VS Code `CodeLensProvider` over a text scan for a free
     `fn main(` at line start, block / line comments skipped, documents over 8 MiB skipped), project =
     nearest `crux.toml` above the file (64 levels), `Test` only for `<root>/tests/*.cx` (direct children,
     like `crux test`), one lens per file, `crux test` runs the whole suite (no per-file filter in `crux
     test` yet). Zed: one tag `crux-main` with both tasks, cwd `$ZED_WORKTREE_ROOT` (Zed tasks cannot look
     up `crux.toml`). Polish probes = D268 default list as tests. User review.
285. D285 (R3d review carry, supersedes D284's Zed cwd): Zed tasks run with cwd `$ZED_DIRNAME`; `crux run` /
     `crux test` walk up to the nearest `crux.toml` themselves, so a project nested in the worktree works
     like the VS Code lens. VS Code `findMain` also skips same-line `@...` annotations and the modifiers
     `pub export inline noinline unsafe async` before `fn`; the lens refreshes on `crux.toml` create /
     delete. Dev `npm test` needs node >= 23.6 (type stripping), documented; bundle stays node 20. User review.
D-C90 (c-lsp-interp): `$"` / `$"""` hover keeps the type `StringView` (the plan said `string`; Crux has no
     `string` type, a text literal is a `StringView`) and adds the folded value + byte_len only when the
     checker folded the literal (D607); builtin hover sizes are the 64-bit layouts (every target today), no
     `string` row. User review.
D-C91 (c-generic-editors): a builtin type under a diagnostic (e.g. `i32` in a runtime `$"` hole, E0901)
     hovers its doc first and the explain text after it (like a generic parameter), not the explain text
     alone. User review.
D-C92 (c-fmt-generics): VS Code scopes `T.Name` (associated type) by shape: a capitalised member of a
     capitalised name not followed by `(` / `<` is a type (TextMate cannot see type parameters). User review.
D-C93 (c-fmt-generics2): the D-C92 rule fires in type slots only (after `:` `<` `,` `&` `*` `as` `own` `mut`
     `const`) and only when the member has a lowercase letter, so `Limits.MAX` (UPPER const) stays a value.
     Single-letter / all-caps associated types lose the type scope. User review.
D-C94 (c-fmt-generics2): `T.Name` hover lists the resolved type per impl of the bound interface in the
     current module (checker-resolved `type Name = X`), not per call-site instance (the LSP has no per-call
     instance map). User review.
D-C95 (c-generic-methods): hover on a method of a generic struct at a call site keeps the template signature
     in the code block and adds "At this call: `Pair<u8, u64>.swap(..)`" with the receiver's args substituted
     word by word (args from the written `<..>` or the receiver local / field type; call-result receivers
     get no line). User review.
D-C96 (c-generic-methods): tree-sitter `&raw &x` = `(&raw) & x` and `&raw { a: 1 }` = borrow of an
     initializer of a type `raw`, as the compiler's raw_address_follows reads them (a +2 dynamic precedence on
     binary `&`, a `raw { .. }` struct-expression variant above postfix). User review.
D-C97 (c-static-assert-ed): tree-sitter `static_assert` = a keyword (`static_assertion` node, module item +
     block statement, annotations allowed), per spec section 5 "module item or block statement"; a user
     `fn static_assert` / local of that name no longer parses in editors (compiler still accepts it, debt row
     H2.3a review SHOULD). User review.
D-C98 (c-static-assert-ed4): go-to-def on a bound call `x.m()` (`x: &T`, `T: I`) returns a Location list:
     I's requirement `fn m` first, then every `impl I for X` method `m` in the program (rust-analyzer goes to
     the trait method only, impls via go-to-implementation; one list = both without a second request).
     Hover shows the requirement. User review.
D-C99 (c-raw-mem-ed3): "why not Plain" is checker-sourced and lives in the E0832 message itself
     (`... is not Plain: padding at offset 1 (3 bytes before field `b`)`), which every editor already
     shows on hover of the squiggle; the `Plain` bound hover stays the static rule (a bound has no
     concrete type to explain). One level deep: the failing field names its own reason. User review.
D-C100 (c-raw-mem-ed4): `drop fn Holder(..)` nests under its struct in document symbols as `drop`
     (detail `drop fn Holder`), not as a top-level `$drop.Holder` function; `Self` / the drop target
     word resolve LSP-side (token + enclosing fn -> owner) and hover the owner with a note (`Self`
     here is `Pair<A, B>`; destructor of generic `Holder<T>` runs per instance), not a per-instance
     layout. User review.
D-C101 (c-c5g-ed): const params count as checked only on structs / enums (D484): their uses hover
     `const N: usize` + readonly typeParameter tokens; fn / alias const params keep the E0901 note.
     A bare generic literal hovers its inferred instance in the code block (`struct Pair<u8, i32>`)
     without a layout line (the instance hover with written args keeps size / align). Enum
     destructors nest under their enum as `drop` like struct ones; enum methods stay top-level
     `Opt.m` (unchanged). User review.
D-C102 (c-unsafe-ed): no `--unsafe-checks` editor setting / LSP init option: `crux lsp` only
     checks (never lowers or builds), and the Run lens runs `crux run`, whose checks come from the
     build mode until the manifest `unsafe_checks` setting lands (raw-memory.md H2.5 Left, debt
     HX). Add it to the Run task once the manifest has it. User review.
D-C103 (c-unsafe-ed): the `unsafe { }` hover's SAFETY hint looks only at the `//` comment lines
     directly above a block that starts its line (no blank line between, any line holding
     `SAFETY:`); a trailing same-line or doc comment does not count. The `unsafe { }` completion
     (snippet clients only, kind Snippet) inserts `// SAFETY: ..` above the block. User review.
D-C109 (c-debt-batch4, widens D-C103): the SAFETY hint reads the comment lines above the line
     holding the block, also when the block is an expression (`let v = unsafe { .. }`), and a
     `/* .. */` comment ending the line above (starting its own line) counts. Blank-line
     separation still ends the search. User review.
D-C110 (c-debt-batch5): the E0310 fill-arms action binds each result-bearing payload field of
     a missing variant (owned scrutinee) and discards it: `.got { r } => { discard r; }`. A value
     match with such a variant missing gets no action (an arm expression has no statement to
     discard in; `{ discard r; v }` block arms not assumed). User review.
D-C111 (c-fmt-newline, batch5 nit BUG): rename refuses ("'<file>' has errors that hide its
     uses; fix them first") when the workspace index lost a file to a failed load (syntax error,
     E0003 misplaced import: its import in the synthetic entry fails, `WorkspaceIndex::degraded`):
     the document itself, or for a declaration any such file whose text spells the name. Other
     errors (checking errors) keep the file indexed and do not block a rename. Old: an E0003
     document or caller renamed only the other files -> the broken file kept the old name.
     Alternative: rename from the last clean index. User review.
D-C112 (c-fmt-newline, audit #11; spec silent): the `newline` setting (D206) never rewrites
     the bytes of a raw `"""` / `$"""` string: its line ends (CRLF, LF, mixed) are literal
     content, like block comments. `lf` on a CRLF file keeps CRLF inside raw strings (output
     mixed, idempotent). C++ `crux fmt` and fmt-cx agree. User review.
D-C113 (is1-c4-grammar, c-fmt-newline nit): `WorkspaceIndex::degraded` keeps listing every
     file of a root whose whole load threw (no program): nothing of that root is indexed, so a
     rename touching it must refuse (not over-cautious). A package entry file outside the
     root's module list is never indexed nor degraded (rename never edits it), as before.
     Alternative: load each file alone to find the failing import. User review.
D-C114 (is1-c4b-docs, debt r4c-c2e; spec silent): `cruxc capabilities` lists `interfaces`,
     `conformance_lists`, `conformance_statements`, `associated_types`,
     `qualified_conformance_members`, `interface_bounds` under "features"; "unsupported" keeps
     only `dynamic_interfaces` (`&Interface`, R4d) with an `unsupported_details` line naming E0701
     for the legacy block. Alternative: one `interfaces` feature, no sub-keys. User review.
D-C115 (is1-c4b-docs, c-debt-batch6; compiler = reference): TextMate: a `//` comment inside a
     single-line `$"` hole carries the hole (and its literal) to the next line, up to the first
     `}` the continuation reaches (nested `{ }` via `$self`); an unclosed hole without a comment
     still ends at the line end (typing safety). Alternative: end at the line end always and
     accept the mis-scope. User review.
D-C116 (c-debt-batch7): TextMate: the D-C115 continuation also stops before a line-ending `;`
     (a statement end; a hole's expression never ends a line with one), so an unclosed hole after
     a `//` comment ends there instead of scoping the rest of the file. The next line's end alone
     cannot be the stop (a comment-only line inside the hole must carry it on). Alternative: stop
     at the next line's end and accept a broken multi-comment hole. User review.

## Notes (filled per step)
### c-debt-batch12 (branch `c-debt-batch12`, base `main`)
- First commit (ge-0 nits; the batch9-11 rows the brief listed were already ticked): corpus
  runner `natural_problem` drops severity "warning" diagnostics, so a warnings-only natural.cx
  reads "promote it"; `self_test()` runs before the corpus and fails on the old logic. Blank
  line before `## Parked`.
- VS Code `offset_of<T>(` operand may span lines: the `(` opens a nested rule (field path, then
  `$self`), the call ends after its `)`. Path match takes leading blanks (the leading-dot variant
  rule matches from line start; earlier match wins). static_assert.cx multi-line case fails on old.
- No C++ touched (no tidy run needed). No D-numbers (lane C next free stays D-C123).
- Left (batch 13): auto-import probe-imports fallback (only reachable before the idle analysis,
  timing-dependent test) + `#` / `@` labels; VS Code `T.Name` heuristic (710, needs semantic
  tokens, TextMate cannot tell enum variants); tree-sitter bare `offset_of` (749: keyword
  extraction would break `offset_of` identifiers, parser.c regen needs tree-sitter npm ci);
  `new T {` hover / block static_assert / offset_of fold links (checker.cpp, lane A/B);
  c-lsp-interp nested scans (parser.cpp); IS1 C3 requirement references / completion probe.
### c-debt-batch11 (branch `c-debt-batch11`, base `main`)
- First commit (batch10 nits): spelled `std::string::StringView` type hover needs an import from
  std.string (or the shipped std), like `std::memory::name`; fails on old. E0110 comment now
  scoped to the `.from_utf8_unchecked` receiver. Alias walk-back steps over a `{` after `::` /
  `.` (brace import lists are E0003 today, no subtest); begin() was already examined.
- `let p: Po;` (no initializer) completion: cause = parser E0901 (uninitialized locals) is not a
  recoverable code, so every probe text failed to load. The type-slot probe text appends ` = 0`
  to such a `let` / `var` (textual statement scan); test fails on old.
- Test-only: `memory::` completion (Uninit + compiler byte ops), `Uninit<u32>.new`; Plain /
  Uninit editor rows closed (corpus / scopes / formatter fixtures + hovers existed).
- clang-tidy 0 findings on features_builtins / features_completion .cpp. No grammar edits.
- Left (batch 12): auto-import probe fallback / `#` `@` labels, VS Code `T.Name` heuristic rows
  (705 / 716 / 730), tree-sitter bare `offset_of` (744), `new T {` type-name hover + block
  static_assert / offset_of links (need checker.cpp, lane A/B), c-lsp-interp nested scans
  (parser.cpp), IS1 C3 requirement references / completion probe.
### c-debt-batch10 (branch `c-debt-batch10`, base `main`)
- First commit (batch9 nits): StringView type hover skips the alias name an import declares
  (`import .. as Text;` -> walk back from `as` to `import` before `;` `{` `}`; fails on old); a
  `StringView:` field label already resolves to the field (pinned); duplicate ticked rows from
  batch9 deleted (originals kept); call hierarchy astral test exact name + len.
- Hover: spelled `std::string::StringView` (import path's last segment, qualified type) shows the
  type hover; `x::StringView` / `.StringView` not matched. Fails on old.
- `new mod::T` allocation hover spells the written path (`allocates own geo::Pair`);
  new_allocation(.., spelled). test_systems_hover_edges pin changed (fails on old).
- Test-only: type-slot auto-import (param slot: struct + enum, no same-prefix fn), incoming call
  hierarchy 1000 cap + showMessage (1001 callers).
- clang-tidy 0 findings on features_builtins / features_systems / features_navigation .cpp. No
  grammar edits.
- Left (batch 11): `let p: Po;` (no initializer) gets no completion items (unchecked),
  auto-import probe fallback / `#` `@` labels, c-lsp-interp nested scans (parser.cpp), IS1 C3
  requirement references / completion probe, VS Code `T.Name` heuristic rows (705 / 716 / 730),
  Plain / Uninit editor coverage, static_assert / offset_of editor rows, `new T {` type-name hover.
### c-debt-batch9 (branch `c-debt-batch9`, base `c-debt-batch8`)
- Completion: builtin_types + `i128` / `u128` (type slots; test fails on old).
- Hover: `StringView` type name (same receiver rule as the from_utf8_unchecked contract: import
  alias of std.string.StringView or bare in shipped std); alias shows `type Text = ..`; import
  path segment / `std::string::StringView` spelling still none. Fails on old.
- Test-only: E0111 make-pub refused outside folders until the file opens, code action range
  filter, E0100 20-candidate cap (none preferred), auto-import 50 cap, method call hierarchy
  item + UTF-16 fromRanges after U+1F600, `+%` / `-%` / `*%` / `+%=` tokens / hover / completion.
- Stale open rows ticked (done earlier): is1-c4 SAFETY one-line (batch6), is1-c4b stub owner +
  TextMate hole (batch7), batch7 stub nits (batch8).
- clang-tidy 0 findings on features_completion.cpp, features_builtins.cpp. No grammar edits.
- Left (batch 10): c-lsp-interp nested scans (parser.cpp), IS1 C3 requirement references /
  completion probe, VS Code `T.Name` heuristic rows (705 / 716 / 730), Plain / Uninit editor
  coverage, static_assert / offset_of editor rows, auto-import type-slot / probe fallback /
  `#` `@` labels, call hierarchy cap, `new mod::T` hover spelling.
### c-debt-batch8 (branch `c-debt-batch8`, base `c-debt-batch7`)
- First commit (c-debt-batch7 nits, rows copied from main): E0412 statement stub needs the text
  before its target to end a line or an item (`;`, `}`, `*/`), not the target to start its line:
  `interface Hash {..} u32 impl Hash;` gets `fn u32.hash` (fails on old); recovered tails
  (`[4]u8` -> `u8`) still none; an annotation on the same line (`@..(..) u32 impl I;`) gets none
  (conservative). `a :: B impl Hash;` -> `fn a::B.hash` pinned.
- Docs::entry: parses at most 2x max_completion_doc_bytes of the block (UTF-8 cut, "..." kept);
  seam = crux-doc-tests links src/lsp/docs.cpp, huge_doc_line_is_bounded fails on old (body
  500001 bytes).
- check_cpp.py: tidy loop -> tidy_files(command, ..); tests/test_check_cpp.py (ctest
  check-cpp-tests, fast) with a fake tidy, 2 seeded failures both named.
- Test-only: inlay 5000 cut + warning, inlay / code action UTF-16 positions after U+1F600.
- clang-tidy 0 findings on features_actions.cpp, docs.cpp, tests/doc_comment.cpp. Slice-range
  fmt row rechecked: `t[1..3]` still E0003.
- Left (batch 9): c-lsp-interp nested scans (parser.cpp), IS1 C3 requirement references /
  completion probe, VS Code `T.Name` heuristic rows (705 / 716 / 730), Plain / Uninit editor
  coverage, static_assert / offset_of editor rows, code action refusal outside roots / range
  filter / 20-candidate cap tests.
### c-debt-batch7 (branch `c-debt-batch7`, base `is1-c4b-docs`)
- First commits (is1-c4b nits): E0412 statement stub only for a plain / `a::B` path target that
  starts its line (blanks dropped); `[4]u8 impl Hash;` parses as E0003 + a recovered `u8`
  statement, old stub `fn u8.hash` (test fails on old); generic instance targets get E0901, no
  E0412. TextMate unclosed hole: D-C116, scope test `invalid_interpolation_hole.cx` (excluded
  from check-grammar.mjs like other invalid*), fails on old grammar.
- capabilities: features generic_functions / generic_structs / generic_enums, unsupported
  "generics" -> "generic_const_parameters" + detail; test fails on old.
- Test-only: `////` hover (no docs) pinned; VS Code `tsc --noEmit` 0 errors (junctioned
  node_modules from c-generic-editors); astral char row stale (vscode-textmate matches code
  points), scope case in text.cx.
- clang-tidy 0 findings on features_actions.cpp, main.cpp.
- Left (batch 8): Docs::entry huge-line budget (cost only, output already capped: needs a unit
  test seam), c-lsp-interp nested scans (parser.cpp), IS1 C3 requirement references / completion
  probe, VS Code `T.Name` heuristic rows (705 / 716 / 730), Plain / Uninit editor coverage,
  static_assert / offset_of editor rows.
### c-debt-batch6 (IS1 C4 slice 2 branch `is1-c4b-docs`)
- First commit: is1-c4 SAFETY nit -> test_lsp safety hint occurrences 6 (one-line
  `/* SAFETY: x */ unsafe {` counts) + 7 (comment after code = none). Row c-lsp-interp
  (nested `$"` rescans) not taken: the scans live in src/parser.cpp (lane A).
- capabilities (D-C114): test_capabilities_list_interfaces_as_supported fails on old.
- VS Code (D-C115): report_0590 = test_interpolated_hole_comments; hole-only `//` rule,
  check-grammar.mjs carries the string balance while a hole stays open; scope case in
  interpolation.cx fails on the old grammar (run from a neutral cwd: inside editors/vscode
  vscode-tmgrammar-test also loads package.json's grammar). check-editor-grammars --vscode
  0 problems (was 2).
- LSP: E0412 stub on statements (owner = statement target_span text, stub after the
  statement); lsp-incremental shape "statement qualified" (`fn u64.Tick.tick`).
- Debt: stale duplicate fmt-cx S1 slice 2 row closed (fixed s1-fmt-3); new row: capabilities
  "generics" still unsupported. clang-tidy 0 findings on main.cpp, features_actions.cpp.
- Left (batch 7): c-lsp-interp nested scans (parser.cpp, lane A or HX), requirement references
  to bound-call sites (IS1 C3), completion probe / slot detection (IS1 C3), Plain bound heuristic
  (vscode), static_assert / offset_of / Plain / Uninit editor coverage rows, capabilities generics.
### c-fmt-newline (batch5 nits + audit #11 CRLF / `newline` + R1c grammar check)
- Nits: E0003 rename probe asserts ranges -> showed partial edit (helper only) -> rename refuses
  files the index lost to a failed load (D-C111). SAFETY scan = text before the block's line; truncated -> no claim.
- Audit #11 already shipped in R3b.3 (D206: C++ `newline` key, Writer terminator, auto detect,
  `--check`, LSP CRLF edits) and S1 slice 6 (fmt-cx `newline` option, render-crlf + newline
  option sets). Added: byte goldens `tests/formatter/newline_{crlf,mixed}.*.cx` (`-text` in
  .gitattributes, compared exactly), fmt-cx render snippets mixed CRLF-first / LF-first + raw
  CRLF content (each under every option set, all match `crux fmt`), raw strings rule D-C112.
- Perf: no formatter code changed (src/formatter*.cpp, tools/fmt-cx untouched) -> no A/B run.
- R1c grammar check: tree-sitter 0 ERROR/MISSING on 1222 gated sources (`--compiler` oracle 0
  demoted), R3b.4 corpus `views.txt` pins `[v; N]`, const-expr lengths, SliceMut, `type`;
  `x.slice(s, e)` = plain method call; LSP alias hover/definition test (R3b.4). TextMate
  `--vscode`: 2 problems in one extracted fixture (string literal, not R1c) -> debt row.
### c-debt-batch5 (rename "hang" + batch4 nits + R3c.6 E0310 payloads)
- "Hang" (batch4 review): no server loop. Repro: the const-above-import subtest in
  test_rename_to_a_name_only_qualified_elsewhere -> 10 failures, 250 s; the rename itself
  answers in ~20 ms. Cause: `assertEqual(recheck(..)); version+=1` skipped the increment on a
  failed assert, the next didChange reused the version, the server ignores a non-newer
  didChange (documents.cpp:1087), every later wait ran TIMEOUT. Fix (test side): versions step
  before the assert, `recheck` refuses a non-newer version at once (injected failure: 1 failure,
  0.4 s); E0003 case pinned (E0003 reported, rename answered).
- Nits: stub `.member` skip pinned (`Self.T` kept; old `Self.i64`),
  test_stub_keeps_member_named_like_generic. SAFETY hint walks TextScan comment tokens (old
  rfind("/*") took `src/*.c` inside the comment); a text ending `*/` is no comment.
- E0310: result-bearing payloads bound + discarded (D-C110),
  test_code_action_match_arms_discard_result_payloads (old: `.got => {}` -> E0301).
- Left: E0310 value-match arm copies another arm's value + no `ok`/`err` arms (R3c.6 row); tag
  removal on a whole `///` block (C batch 20 row); TextMate generic call nesting, tree-sitter
  raw `"""` N >= 6 / `$"""` holes (external scanner), `offset_of` bare import, TextMate astral
  char, is1-c12 nesting; checker-owned rows. Time box: 3 fixes + 1 test pin.
### c-debt-batch4 (is1-c3b nits + batch3 left list)
- Nits: E0412 stub substitutes interface parameters on the requirement tail before `owner.`
  goes in, type positions only (`name:` and `.member` skipped) -> `struct T impl Into<u8>`
  gives `fn T.f(self: &T, T: u8): u8`; item matched on c.span (`unsafe I<A>`: unreachable
  today, E0102 first). Test `test_is1_c3b_stub_generic_named_like_struct`.
- SAFETY hint: block comments + expression blocks (D-C109). Test
  `test_unsafe_safety_hint_block_comment_and_expression_block`.
- Unreachable (annotated, kept open): D362 alias receiver (`Spot.pick` = E0110 in the
  checker), rename text-literal `/*` above an import (imports precede items, E0003), slice
  range fixture (`t[1..3]` still E0003).
- Left: E0310 result-bearing payload arms (needs bindings that handle the Result), plus the
  batch3 left list (TextMate generic call nesting, tree-sitter raw `"""` N >= 6, `$"""` holes,
  `offset_of` bare import, TextMate astral char, is1-c12 nesting) and checker-owned rows.
- Time box hit after 2 fixes (75 min); no grammar change, no perf claims.
### c-unsafe-ed (H2.4b / H2.5 editors: ch. 14 links, unsafe hovers, SAFETY snippet; c-c5g-ed nits)
- Nits: inferred-literal hover built from `instance_args` (`index_initializer`, display_type per
  arg); nested `Pair<Holder<u8>, i32>` test passes on old too (the first-`<` splice was right,
  the change is structural). plain_rule perf number was already in `### c-c5g-ed`.
- Links: lane B's ch. 14 regen already pointed E0830-E0836 / P0008 at ch. 14 (hover table
  `features_builtins.cpp` too); E0902 row gains `[14]` (Views from raw parts, raw-view escape).
  `test_explain` pins the four anchors (E0902 fails on old).
- Hovers (`builtin_site`): `unsafe fn` / `unsafe { }` split (was one keyword line) + SAFETY hint
  (D-C103); `<alias>.from_utf8_unchecked` = contract + E0830 / E0902 + ch. 14 link (a user method
  of that name resolves first). Completion: `unsafe { }` snippet (D-C103). `--unsafe-checks`
  setting: none (D-C102).
- No grammar change (unsafe already a keyword in tree-sitter / Zed / VS Code) -> no Zed re-pin.
  Impl blocks / interface syntax untouched (IS1 in flight).

### c-c5g-ed (c5 slice 7 editors: plain_rule perf + nits, const params, literal inference, enum dtors)
- plain_rule (src/checker.cpp): reason / `shown` / field label are lazies run only when `why` is
  set. Debug `cruxc check`, generated 2000-struct Plain-heavy file (zeroed / bitcast / bytes_of /
  `T: Plain` instances): 4379 -> 4217 ms median of 5 paired runs (-3.7%). Type::Parameter resolves
  the first non-const param of its name (resolve_type_shape's rule); duplicates / method params
  shadowing the type's are E0101 first, so no observable fail-on-old (tests pin the E0101 guard,
  test_plain_byte_ops). index_qualifiers comment fixed.
- D-C101: `GenericSite::const_checked` (struct / enum sites) -> generic_uses + hover + tokens for
  `N`; checker index_initializer appends the inferred args to a bare literal's Structure detail;
  features_symbols builds enums before functions so `drop fn Opt` finds its owner. Test
  `test_c5_slice7_const_params_literal_inference_enum_dtors` (probe on old: `N` E0901 note, `T[N]`
  `N` no hover, literal `struct Pair`, no enum `drop` symbol).
- Editors: highlights for `const N: usize` already in tree-sitter / Zed / VS Code (D559) and
  corpus `generics.txt` + scopes `generics.cx`; no grammar change -> no Zed re-pin. Tree-sitter
  CLI / vscode node_modules absent in worktree -> corpus / check-grammar not run (debt row).
- Impl blocks / interface syntax untouched (IS1 revert in flight).

### R3d.1 slice 1 latency (D259, D270, D271)
- Probes skip `check_borrows` (full + recheck path, `src/lsp/documents.cpp`). Probe recheck sets
  `ResolutionIndex::probe_focus` (cursor byte: probe identifier, or the callee start for signature help via
  `Server::probe(.., focus)`); `Checker::run` (checker.cpp) skips root bodies not holding it and counts them.
  `crux/stats` `probe_body_rechecks`. Test `test_completion_probe_rechecks_match_fresh_probes` asserts every
  chained recheck is body-scoped and still equals a fresh full probe; completion + signature suite 13/13.
- Measured (Win Release 100k, 30 samples, 10 edits, leased, paired base/new/base/new, CPU busy), p95 ms:
  completion 91 / 104 / 94 / 76, signature 27.5 / 74.5 / 26.3 / 26.2, edit diagnostics 29 / 44 / 30 / 29
  (run 2 noisy). No gain: temp timers (removed) put the recheck at parse ~1.2, context ~1, base_blocker
  22-70, references copy 4-9, check 0.06 ms -> D271.
- Slice 2: probe rechecks reuse the base's disk validation while no disk event arrived (`disk_event_ticket`
  epoch; overlays still compared) or cache the loader answers per epoch for edits too; references of other
  units shared, not copied. Then paired run + `--check`.

### R3d.1 slice 2 probe disk trust (D272, D273)
- `Analysis::disk_checked` (ticket of the job that loaded / revalidated the program's disk view) +
  `overlay_keys` (open documents then), set by `Server::probe`; a trusted recheck inherits its base's ticket.
  `job_for` sets `AnalysisJob::trust_disk` when `disk_checked > disk_event_ticket` and the keys match ->
  `base_blocker(.., trust_disk)` skips `inputs_log` probes + stamps. crux/stats `probe_disk_trusted`.
  References: probes move `base.index.references` (root's erased), `Hold` moves them back on cancel / rerun.
- Review carry: `Server::probe` takes the focus from callers (inserted offset; slot probe = after the alias's
  `= <qualifier>`), no `text.find`. Differential test `test_completion_probe_body_scope_matches_unscoped_rechecks`
  (`CRUX_INTERNAL_PROBE_ALL_BODIES=1` turns D270 off). `test_completion_probe_trusts_disk_until_an_event`.
- Measured (Win Release 100k, 30 samples, 10 edits, leased, paired base(main 4699a78)/new/base/new), p50 / p95 ms:
  completion 28.2 / 169 (noisy), 4.55 / 73.2, 28.4 / 82.7, 4.55 / 73.0; signature 0.23 / 25.9, 0.18 / 3.4,
  0.19 / 26.3, 0.20 / 2.8; edit diagnostics 33.2 / 30.3 / 30.2 / 30.6 p95 (unchanged). 34/34 rechecks trusted.
  `--check`: signature PASS (2.8-3.4 <= 15), completion MISS 73 > 40 = the two full probes (D273).



### R3d.2 error codes (D274, D275, D276, D267)
- Review carry: probe recheck `Hold` (documents.cpp) saves the root references it erases and restores them with the other units on cancel; `CRUX_INTERNAL_PROBE_STALL=file:ms:poll` holds the first probe recheck only. Test `test_cancelled_probe_recheck_leaves_a_complete_base` (cancel inside the held recheck, next probe + references still right; no observable symptom on old code, invariant only).
- `scripts/gen_diagnostic_index.py` (+ `--check`) -> `src/diagnostic_index.inc` -> `src/diagnostic_index.{hpp,cpp}` (`explain_diagnostic`, `explain_text`, `explain_markdown`, `run_explain`). ctest `diagnostic-index` = `tests/test_explain.py` (output, unknown code exit 1, usage exit 2, every manual code, .inc in sync).
- LSP: `diagnostics.cpp` `codeDescription` + `Server::diagnostic_hover`, merged into `hover` (features_navigation.cpp). Test `test_diagnostic_code_description_and_hover_explain`; `test_hover_after_a_semantic_error` now expects the E0100 explain text on an unresolved name (new feature, was None).
- D267: `main.cpp` sets `checks.types = partial` when syntax recovered and types passed; diagnostics JSON `schema_version` 1.1 (schema accepts 1.0 + 1.1, enum gains `partial`); four test_compiler pins not_run -> partial, test_project pins compiler report 1.1.
- Slice 2 (D266, D276, D277): review carry first: `manual_link` (diagnostic_index) picks the href (chapter file without a fragment when the chapter shows the code under no section; E0005 had `02-toolchain.md#code-index`), ctest `diagnostic-index-links`; `Server::manual_uri` caches the manual dir per parent directory (hover no longer stats per move); test_explain pins the generator's section / anchor / slug pick. Then `spell_item_paths` (checker.cpp) at the checker + borrow merges; `user_text` accepts `p_<id>::`. Pins changed only by the spelling: test_project `test_diagnostics_spell_packages_by_name` (3), test_lsp vortex dependency + own-package (3). New `test_diagnostics_spell_item_paths_with_colons` (dependency type, own type, alias, text + JSON).
### R3d.3 quick fixes + typeDefinition (D278, D279)
- Review carry first: `spell_item_paths` (checker.cpp) builds `ItemPaths` lazily, on the first diagnostic text with a dotted run (it copied every item name per merge run); new `test_code_action_makes_pub_in_a_nested_module` (E0111 on `a::b`).
- `features_actions.cpp`: E0108 / E0101 / E0110 / E0102 branches + `action_command` (a command-only quick fix). `features_navigation.cpp` `Server::type_definition` (capability `typeDefinitionProvider`, request in `server.cpp`): reads the type out of the hover `detail`, looks the struct / enum up by `display_name(key)`, resolves with `resolve_type_reference`. Tests: `test_code_action_return_stub` / `_duplicate_name_starts_rename` / `_imports_module_for_unknown_alias` / `_numeric_conversion` / `_makes_pub_in_a_nested_module`, `test_type_definition`.
### R3d.4 systems hover (D262, D280)
- Review carry first: `documents.cpp` Hold dtor catches (marks the base unreusable), `root_references{}`; E0102 `as` scan allows `::` (test `test_code_action_numeric_conversion_qualified_name`); features_actions.cpp tidy errors fixed. E0108 methods: no impl blocks exist, methods are module functions, already covered; typeDefinition generics: none in the language yet (debt line).
- `src/lsp/features_systems.cpp` + `systems.hpp`: `systems_block(analysis, found)` (layout / const value / `@target` conditions, found by declaration containment in the target unit), `new_allocation`. `features_navigation.cpp`: hover inserts the block between the code block and the `///` docs; `Server::new_site` (the `new` keyword) and the inactive-span note run only when no symbol / explain text is under the cursor. Tests: `test_systems_hover_layout_const_new`, `test_systems_hover_target_branches`.
### R3d.5 borrow seam (D260, D281)
- Review carry first: `new_site` reads `Analysis::layout.tokens` (no comment / string hits), const bool from the checked expression type (alias of bool), `<array>` include. Test `test_systems_hover_edges` (imported struct no padding, `new geo::Pair` -> note says `Pair`, negative const, aliased bool, `new` in a comment).
- `src/borrow_facts.hpp`: `MoveFact` / `LoanFact` / `BorrowFacts`, `borrow_facts_sink()` (thread-local), `record_move`, `record_loan`, `dedupe_borrow_facts`. Test-only dump `CRUX_INTERNAL_BORROW_FACTS=<file>` (main.cpp `write_borrow_facts`, JSON lines, also on failure).
- **Hook points sp6 must keep** (borrowing.cpp; `FactsTests.test_hooks_stay_in_the_engine` pins the text): (1) `#include "borrow_facts.hpp"`; (2) `check_borrows(.., BorrowFacts* facts)` + its `Sink` guard; (3) `record_move(source, e.span, e.args[0]->span);` in `Expr::Move` whole-local branch, next to `move_site = {e.span}`; (4) the same call in `move_field` before the moved-field insert; (5) `record_loan(source, loan.span, loan.mut);` in `add_loan`; (6) `Local::move_site` + the `join_local` keep-either-side line; (7) `fail_local_moved` at both whole-local E0201 / E0203 sites (`require_ready`, `place_paths` Name). A sparse engine that reports moves / loans itself calls (3)-(5) at its own points; `test_facts_same_under_sparse_crosscheck` compares facts with the shadow on.
- borrow_diff fast vs `C:\repos\tmp\r4ap\sp6base`: 2175 bodies, hard 0, units differ 0, soft 105 = all `related [] -> [moved here]` (the new note; no verdict / code / span change).
- Left to step 6: `LoanFact.live`, LSP consumers (inlay hints, documentHighlight), D279 `&` action (needs a user call: a later read-only use of a moved value is not equivalent to borrowing at the move).
### R3d.6 ownership in editor (D282, D283)
- Review carry first: `Server::new_site` picks the token that holds the offset (hover on `new` right after `(`; test `test_systems_hover_new_right_after_a_token`, fails on the step-5 binary); `check_borrows` Sink restores the previous thread-local sink.
- Hook (8) for sp6, pinned by `FactsTests.test_hooks_stay_in_the_engine`: `record_loan_use(source, loan.span, loan.mut, e.span)` where a local is read (`Expr::Name`), once per loan in `references[].permits`. A sparse engine reports holder reads at its own read points (same calls (3)-(5) rule). `test_move_and_loan_facts` pins `&n` live = 1.
- LSP: `Analysis::facts` (both `check_borrows` calls in documents.cpp, root-only recheck too); `features_hints.cpp` move hints; `features_workspace.cpp` `Server::loan_region` (called first in `document_highlight`); VS Code `crux.inlayHints.moves` (package.json, extension.ts), Zed README, docs/LSP.md. Tests: `test_move_inlay_hints_and_setting`, `test_loan_region_highlight`, `test_moved_here_notes_reach_related_information`.
- D279 `&` action: kept in debt (no mechanical case; the diagnostic sits on the later use, replacing the earlier `move x` by `&x` is a semantic change).
### R3d.7 run / test, polish, phase end (D265, D268, D284)
- Review carry first: `Server::loan_region` (features_workspace.cpp) ends the exclusive-loan cursor range at the `mut` token after `&` (parser tokens, so `& mut x` works; test `test_loan_region_highlight_spaced_mut`, fails on the step-6 binary); borrowing.cpp facts-hook comment above its `if`.
- VS Code: `editors/vscode/src/runnables.ts` (vscode-free: `findMain`, `projectRoot`, `runTarget`; checked by `test/check-runnables.mjs` under plain node, run from ctest `editor-manifests`); `extension.ts` CodeLens provider + `crux.run` / `crux.test` (process task, trusted workspace, `crux.toml` dir check), setting `crux.codeLens.enabled`, task type `crux`. Zed: `languages/crux/runnables.scm` (tag `crux-main`, `!receiver`) + `tasks.json`.
- Polish (D268 default list, `test_polish_*` in test_lsp.py): hover non-empty on every name, tokens / hints of other declarations hold while one function is half-typed, completion first filtered item (field / local / type), E0102 / E0100 squiggle = the expression. All passed on the step-6 server; misses -> hardening-debt.md (hints inside the broken function drop; E0311 / E0006 have mechanical fixes not yet offered).
- Security review 3: LSP.md `### Security review 3 (R3d phase end)`; fix: `crux explain` argument bound (diagnostic_index.cpp).
- Bumps: 0.3.19, VS Code + Zed extensions 0.4.0 (lockfiles).

### Last-good inlay hints per declaration (C batch 18, D375)
Problem: one syntax error anywhere -> no borrow check for the file (D227) -> `moved` / `from p` hints of
every function drop, not only the broken one's; hints inside the broken function drop too.
Approach (features_hints.cpp `inlay_hints`, Document::hint_memo):
- Good analysis (`Analysis::syntax_failed` false): per root-unit function the requested range touches,
  the memo stores its borrow-derived hints (`moved`, inferred `from p`) inside the requested range, the
  function's text and offsets relative to its start. Key = kind (`fn` / method) + name (a method's name
  already carries its owner, `Point.sum`); a second function of one key (target_conditions twins) gets
  `#2`, `#3`. The range is never widened: the memo keeps the covered sub-range and merges a new request
  adjacent to / overlapping it while the text stays identical (else it restarts at the new range).
  Functions gone from the unit drop from the memo.
- Syntax-failed analysis: per function touching the range, a memo entry with the same key and byte-identical
  text supplies that function's borrow-derived hints inside its covered range, shifted to its new start.
  Binding / parameter hints always stay current (C batch 19: a callee parameter rename while another fn is
  broken relabels the caller). Text changed (the broken function, or any edit inside it) -> no reuse.
- Remap = text identity + start shift, not an edit-delta log: an edit outside the function only moves its
  start; an edit inside it changes the text and drops the entry. Same outcome as "apply deltas since that
  version, drop on overlap", without tracking incremental didChange ranges.
- Stale risk: only borrow facts lag (a kept `from p` reflects the last good check). Bounded: one memo per
  open document, one string per function (<= document size).
Verification: test_lsp `test_hints_last_good_per_declaration` (break fn A's body -> fn B's `moved` and
`from` hints kept at shifted positions; A's own moved hint dropped; fix -> fresh hints),
`test_hints_last_good_keeps_fresh_parameter_labels`, `test_hints_last_good_same_name_methods`.
### c-lsp-interp (`$"` holes, builtin hover, D-C90)
- Parser exports `interpolation_holes(Source&, start)` + `lex_interpolation_hole(Source&, from, to)` (crux.hpp; `InterpolationHole` moved there). LSP calls them on a scratch Source copy (scans report into the Source they read: never the analysis one), nested `$"` read by span (opener-only token text, r2-7-end).
- Tokens (`features_tokens.cpp`): `$"` literal parts = `string` per line (`{{` stays text), hole code = checker references, text literals in holes = strings, nested `$"` via a work list (no recursion: nesting bound = parser stack limit).
- Hover (`literal_site`): descends into the hole under the cursor to its literal; `folded_text` walks the root module (functions + constants) for the outermost node with the literal span: folded Text -> value (quoted, cut ~77 bytes, in a code block) + byte_len; unfolded join (runtime hole, E0901) -> type only. Names in holes already had checker references (hover / definition worked; now tested).
- `features_builtins.cpp`: one table (ints, floats, bool, char, void, never, `unsafe`, `raw`), `*` after a resolved type path = raw pointer doc (`const` read-only), `&raw` contextual like the VS Code rule. Manual link via `manual_uri` (none outside a repo with docs/manual).
- Tests: `test_interpolated_text_hover_and_tokens` (expectations changed: old whole-line `a{"b"}` token), `test_interpolated_hole_names_hover_definition_tokens`, `test_builtin_type_and_keyword_hover`, `test_signature_help_ranges_unsafe_and_never_fn`; scope cases `&raw as` / `&raw else` (raw_memory.cx, failed on old grammar).

### c-generic-editors (review fixes, `&raw` names, generic types, D-C91)
- Review fixes: `folded_text` seeds global initialisers (globals are E0901 in target.cpp, never checked: test pins
  no fold); `builtin_site` descends `$"` holes (nested too) to the hole word; `T*?` star = optional pointer doc;
  hover order: builtin under a diagnostic = doc + `---` + explain (D-C91).
- Tree-sitter (D595): `raw` = also a plain name in `_scrutinee` (`prec(PREC.unary, alias(raw_specifier, identifier))`,
  same static prec as `raw_address_expression` -> GLR conflict `[_scrutinee, raw_address_expression]`); dynamic prec
  picks: raw_address +1 (`&raw *p` raw), `variant_expression` / `parenthesized_expression` -2 (`&raw.f` member,
  `&raw(x)` call on the name). `&raw as T` was `&(raw as T)` here; since CX-463 (fric-fix) prefix operators bind tighter than `as`
  (spec 20 `cast_expr = unary_expression "as" type`, both grammars): `(&raw) as T`, `(*p) as u64`.
  Zed `rev` re-pinned in its own commit (merge with a merge commit).
- Generic types: c5 syntax already parsed in both grammars; now pinned (corpus `generics.txt`, scope test
  `generic_types.cx`). LSP: struct / enum `GenericSite::braced` scope = uses up to the declaration's closing `}`
  (hover "Type parameter of `Pair`." + typeParameter tokens); `instance_hover`: name + `<args>` tokens -> code
  block `struct Pair<u8, u64>` + `Instance ...: size, align (target)` from `nominal_layouts` (key = template key +
  `<args>`, matched by suffix among the template's instances).
- Tests: `test_builtin_hover_optional_pointer_and_hole`, `test_interpolated_text_folded_in_global`,
  `test_generic_type_parameters_and_instances`, `&raw as` / `&raw else` cases in `test_builtin_type_and_keyword_hover`;
  corpus `Borrow of a name raw vs raw address (D595)`, `Generic type instances ... (R4c c5)`.
- Left (time box): tools/fmt-cx roles (debt H2.1a), go-to-def on struct generic param uses, nominal-arg instances.

### c-fmt-generics (`&raw` token set, aliases / `T.Name`, fmt-cx roles, D-C92)
- `&raw` = compiler raw_address_follows everywhere: tree-sitter -2 dynamic prec on operand forms starting with
  another token (unary, array, array repeat, initializer list; variant / parenthesized had it); VS Code lookahead
  excludes every keyword but the operand ones; fmt-cx `raw_address_follows`; `(` = raw everywhere (D661, rebased
  onto H2.2c: parenthesized -2 dropped). Zed `rev` re-pinned (merge commit).
- LSP: struct / enum generic sites get the real scope end (`declaration_end`, closing `}`), aliases theirs (`;`),
  so alias params hover as checked + get typeParameter tokens. The `[u8; 4]` nit was invalid (`u8[4]`).
- fmt-cx: `T.Name` in types for the current fn's params (byte range of its `<..>`, cleared after the body).
- Tests: `test_generic_alias_params_and_array_instance`; corpus `Raw address token set ...`, `Generic aliases and
  associated types ...`; scope `generic_aliases.cx`; formatter fixture `generic_types`; fmt-cx snippets
  `raw-address-tokens`, `associated-types`, 5 `reject-*`.
- Left (slice 2): `T.Name` hover with resolved type per instance, alias-param go-to-def, debt rows c-fmt-generics.

### c-fmt-generics2 (review nits, `T.Name` hover, generic param go-to-def, D-C93-D-C94)
- Nits: parser + fmt-cx clear a requirement's `<T>` after its signature (`T.Item` after the interface = E0003,
  was E0110); fmt-cx `type_parameter` tracks `<..>` depth (unreachable today: bounds take no args, both reject
  `Into<Foo>`); VS Code `T.Item` in type slots only (D-C93).
- LSP `generic_at` (one lookup for hover + definition): declaration, use, or the `Name` of a use `T.Name`.
  Hover on `Name` = projection, bound interface declaring it, per-impl resolved type (D-C94). Go-to-def on any
  fn / struct / enum / alias param use -> declaration (was nothing).
- Instance hover: key `main.Pair<main.Opt<u8>, u32>` vs written `Pair<Opt<u8>, u32>` compared with module
  prefixes (`x.` / `x::`) dropped -> layout found.
- Tests: `test_projection_hover_and_generic_param_definition`; fmt-cx `reject-requirement-param-dot`; compiler
  `test_generic_associated_types` E0003 case; scope `generic_aliases.cx` (`Limits.MAX`, `Map<K, T.Item>`).
- Left: tree-sitter `&raw &x` / `&raw {..}` (grammar untouched: no Zed re-pin); references on generic params.

### c-generic-methods (c5 slice 3 editor coverage, review nits, D-C95-D-C96)
- Nits: `T.Name` hover says "Unknown associated type" unless a bound declares it (`bound_declaring`); go-to-def
  on `Name` -> the bound's `type Name;`; instance keys compared qualified (written args qualified like the
  checker: local nominal -> `main.X`, imported symbol / `dep::X` -> its module); VS Code `T.Item` lookbehind
  takes 0-4 spaces / tabs and `?` `[` `fn(`.
- Tree-sitter (D-C96, Zed `rev` re-pinned in the next commit): `&raw &x` / `&raw {..}` per raw_address_follows.
  Methods on generic types, `Pair<u8>.make()`, alias literal / variant paths, struct / enum bounds parsed
  already; corpus `generic_methods.txt` pins them.
- VS Code: leading-dot variant rule skipped a called name, so `Pair<u8>.make()` is a member call (was enum
  member); scope test `generic_methods.cx`.
- LSP: "At this call" hover line (D-C95, `method_instance_note`); checker `index_call` links the member after
  `>` of on-type args (`on_type_member`), so go-to-def / hover reach `fn Pair.make` from `Pair<u8>.make()`.
  Completion after `p.` and `fn Pair.m` nesting in document symbols already worked (pinned).
- fmt-cx: fixtures `generic-type-methods`, `raw-address-amp-brace` byte-equal with C++ (no fmt-cx change).
- Tests: `test_projection_unknown_name_definition_and_qualified_instances`, `test_generic_type_methods_navigation`.
- Left: `T.Name` hover across imported modules (bounds match current-module interfaces only; `ImportedSymbol`
  has no interface kind) -> debt row stays open.

### c-static-assert-ed (slice 1: c-generic-methods nits, static_assert grammar, D-C97)
- Nits: tree-sitter `match raw {` / `if let a = raw {` (raw = local) parsed ERROR: the `raw {` initializer
  variant of struct_expression had static prec above the scrutinee name -> same static prec (PREC.unary) +
  GLR conflicts, dynamic +1 keeps `&raw { a: 1 }` an initializer. (`if raw {` is no Crux: `if` takes parens.)
  LSP `bound_declaring` walks all units (bounds stored `src.Source`) -> `T.Item` hover + go-to-def across
  imports; "Per impl" list walks all units; `method_instance_note` strips `<U>` (defensive: detail omits it).
- Tree-sitter (D-C97, Zed `rev` re-pinned next commit): `static_assertion` item + statement; `static_assert`
  highlights as keyword (tree-sitter + Zed queries). `memory::size_of<T>()` + `impl I for Holder` on generic
  types (implicit params, c5 slice 4) parse already; corpus `static_assert.txt` pins all three.
- Tests: corpus `static_assert.txt` (raw case ERROR on old), `test_generic_method_own_params_and_imported_bound`
  (fails on old).
- Left (slice 2): VS Code scopes (`static_assert` keyword, `memory::size_of<T>()`) + scope test; LSP hover on
  size_of / align_of (folded value per target), static_assert (condition value), document symbols for
  static_assert items, go-to-def from a bound call on a generic type via `impl I` -> impl method, "At this
  call" for more receiver forms; fmt-cx + C++ formatter fixtures (static_assert item / statement, generic impls).

### c-static-assert-ed2 (slice 2a: review nits, offset_of grammar, VS Code scopes, fmt-cx)
- Nits: LSP `interface_named` resolves a bound / impl path like the checker's exact_module (own logical
  name, import alias, import path); `bound_declaring` uses it (alias of nested module `geo::Show`), "Per
  impl" compares interface identity (same-named `Show` elsewhere no longer listed). Test
  `test_projection_bound_nested_module_and_interface_identity` (fails on old: other module's impl listed).
- Tree-sitter (Zed `rev` re-pinned next commit; merge with merge commit): `offset_of<T>(.a.b)` operand =
  `field_path` node (`offset_of` contextual keyword after `::`, GLR conflict keeps `a::offset_of(3)` a
  call); static_assertion = exactly 2 operands, `string_literal` message. Corpus `static_assert.txt`.
- VS Code: `static_assert` keyword.other; `size_of` / `align_of` / `offset_of` before `<` =
  support.function.builtin; offset_of operand `.s.b` = property accesses (was enum members). Scope test
  `static_assert.cx`; generics.cx size_of expectation moved to the builtin scope.
- fmt-cx: module-level static_assert parsed (was refused); fixtures `static-assert-offset-of`,
  `generic-impl-bound` byte-equal with C++ (annotated static_assert item differs -> debt row).
- Left (slice 2b): LSP hover on size_of / align_of / offset_of (folded value per target) + static_assert
  (condition value), static_assert document symbols, go-to-def on offset_of path fields (checker
  index_member), go-to-def via `impl I` on generic types, more "At this call" receivers; annotated
  static_assert formatting (C++ + fmt-cx).

### c-raw-mem-ed4 (slice 4: nits, block static_assert inner hover, generic dtor / Self / alias call)
- Nits: `plain_rule` (src/checker.cpp) = the one Plain rule list; plain_type calls it without a
  reason, plain_failure with one (parametric instance now says so; a field with no layout says
  "has no layout here", padding walked only when every field laid out). Test
  `test_plain_failure_reason` (Holder<T> case; old "has no layout here").
- Block static_assert keeps its checked condition (`static_assertion(e, true)`; lowering reads only
  the constant) -> size_of / offset_of inside hover their value. Test
  `test_layout_query_hover_and_static_assert_symbols` (`offset_of<Outer>(.c)` **8**).
- D-C100: `drop fn Holder` target + `Self` in methods: `owner_word` (features_navigation.cpp) ->
  resolve_at fallback (type path `Self` falls through) + hover note; checker links a `Self`
  qualifier of a rewritten static call (index_qualifiers) and the spelled alias segment of
  `Twin<u8>.make()` (index_generic_type_path). Symbols: `drop` child of its struct. Test
  `test_generic_dtor_self_and_alias_call_navigation` (all empty / unlinked on old, probe run).
- Editors: no grammar change (D480 / D482 / D483 add no syntax; corpus `drop fn File` covers the
  form) -> no Zed re-pin; tree-sitter / VS Code tests not run (debt row).
- Impl blocks untouched (interface syntax revert pending).

### c-raw-mem-ed3 (slice 3: nits, checker why-not-Plain detail)
- Nits: `src/memory_ops.hpp` = one table of the 15 compiler std::memory ops (checker
  `memory_intrinsic_name` + LSP `memory::` completion); test_memory_module_completion asserts all
  15. VS Code Plain lookbehind `[^:]:|\+` (an earlier path rule already scoped `m::Plain` as a
  type: no visible change, scope line guards it). check-editor-grammars --vscode: 0 problems on
  main 3f036955 (report_0590 fail gone), row closed.
- Why not Plain (D-C99): checker `plain_failure` (src/checker.cpp, beside plain_type) names the
  first failing D672 rule: padding gap via `lowering::field_offset` (fields sorted by offset,
  first gap or trailing bytes), non-Plain field + its reason, bool / char / pointer / reference /
  owner / optional / result, destructor, Uninit, unbounded parameter. Appended to all three E0832
  sites. Tests `test_plain_failure_reason` (compiler), `test_plain_failure_reason_diagnostic` (LSP).
- --unsafe-checks (H2.4a): LSP runs check only (no codegen), so no setting passthrough; P0008
  already in manual ch.13 + diagnostic index. No editor change.
- Left (slice 4): block static_assert inner hover (size_of inside a block assert); generic dtors in
  editors (hover per-instance note on `drop fn Holder(..)`, symbols list drop fns, D480); `Self` in
  generic bodies hover / go-to-def (D482); `Twin<u8>.make()` alias static call go-to-def (D483).

### c-debt-batch1 (is1-c12 nits + tooling debt rows)
- is1-c12 nits: `from_utf8_unchecked` contract hover mirrors checker `retype_primitive` (root unit
  `builtin_types` alias or bare `StringView` in shipped std; `::` path receiver = E0110, no hover);
  SAFETY scan: only exact `///` / `//!` are doc lines (`////` plain); fmt-cx `statement_start` ports
  parser `conformance_statement_start` (`Word {:: Word} [<..>] impl`; main ec69fbe3), so `c fn`,
  `c struct`, `union U`, `u8* impl` keep the declaration path (old fmt-cx accepted `u8* impl Hash;`).
- ` from NAME` (E0204 fix + borrow-source hint) placed before comments between result type and
  body: `TextScan::code_end_before` (whitespace + scanned comments).
- char constant systems hover `value U+0061 (97)` (was `value 97 (0x61)`).
- E0311 remove-arm also takes a one-line `/* note */` above the arm (same indent rule as `//`).
- Rows ticked in hardening-debt.md: 3 is1-c12 nits, R3c.5b `from p` comment, R3c.6 E0204 comment,
  C batch 12 E0311 `/* */`, R2.C char const hover (StringView type-name hover left open).
  No D-ids (no open calls).

### c-debt-batch3 (batch2 nits + grammar / editors rows)
- Nits: rename `qualified()` steps back over comments found by a lexer-order forward scan
  (`comment_holding`: `// see a */` is a line comment, line comments between segments step
  too); owner-word hover params count parser tokens (comments skipped; a declaration list keeps
  `>>` joined, so each leading `>` closes one level).
- Grammar (one commit + Zed re-pin): tree-sitter `Vec<u8>::new()` / `m::Pair<u8, i32>::make(1)`
  = `scoped_identifier` with a `generic_expression` path (hidden `_generic_scoped_identifier`,
  only in expressions: widening `scoped_identifier` itself broke annotation paths);
  `const T[N]*` (const_pointee takes an array) -> editor-grammars gate green again (2 raw-memory
  fixtures were MISSING `*` on main). VS Code: `+%` / `-%` / `*%` one wrapping operator,
  `+%=` one compound assignment. Corpus: generic path calls, const array pointee, generic struct
  / enum `drop fn`. Scope test `wrapping.cx`.
- Stale (ticked): static_assertion operands (3a29a944), raw scrutinee (803e765e; `if raw {` is
  no Crux: conditions need parens), check-grammar 3 problems (0 on f804055e), runnables.scm
  compiled (90 captures), tree-sitter / Zed wrapping ops.
- Tools without install: tree-sitter CLI + vscode node_modules from the c-generic-editors
  worktree; check-editor-grammars.py run through a wrapper that swaps `tree_sitter_binary`
  (no `--vscode`: it needs node_modules in this worktree; check-grammar.mjs run directly).
- Left: TextMate generic call regex one nesting level (row 518 rest), tree-sitter raw `"""`
  N >= 6 (external scanner), `$"""` holes, `offset_of` bare import form, TextMate astral char,
  is1-c12 tmLanguage nesting; plus batch2 list 3 (checker-owned, IS1 C3, unmeasured perf, HX).
- No perf claims, no D-ids.

### c-debt-batch2 (c-debt-batch1 nits + lsp / editors / fmt rows)
- Triage (hardening-debt.md open `lsp` / `editors` / `editor` / `fmt`, ~100 rows), ranked:
  1. wrong result, small LSP-only fix (done here): owner note nested bound `>`; raw `"""` hover cut at
     `\`; E0111 `pub` before `@target`; rename import walk over `/* */` between segments; import
     prefix tokens vs a comment holding `import`; signature help in an open `unsafe {` block.
  2. stale on main (ticked, sha): projection_hover / bound_declaring nested + imported (abf0c34d,
     3bddd955), method_instance_note `<U>` (3bddd955), layout_site cut / tag / tests (de5c4e27),
     focused-probe test red (323ee6f1).
  3. left: checker-owned (`new T {` link, block static_assert operands, offset path links, variant
     literal inference), IS1 C3 (`T.Name` impls across modules, conformance hovers), grammar rows
     (no tree-sitter CLI / node_modules on host: raw_specifier, static_assertion args, `Vec<T>::new`),
     perf rows without a measured miss (whole-workspace rebuild, call hierarchy, `$"` rescans,
     Docs::entry huge line: output already cut at 4 KiB), test-gap / fuzz / host-test rows -> HX.
- c-debt-batch1 nits: `names_string_view` also rejects a `.` member receiver; E0204 `from NAME`
  scans the text once per request, floored at `function.span.start`.
- No perf claims (no hot path changed: E0204 scan is per code-action request). No D-ids.

### c-raw-mem-ed2 (slice 2: nits, Uninit expr hover, memory:: completion, editor fixtures)
- Nits: byte-op hover accepts the full `std::memory::op` path (std::memory imported under any
  alias); `Plain` builtin hover needs a real bound slot (`plain_bound_slot`: bound list back to
  `T:` whose enclosing bracket is `<`). Test `test_full_memory_path_and_plain_bound_slot`.
- Uninit in expression form: checker `index_generic_type_path` links the module + type segments
  of `m::Pair<u8>.make()` (path_spans stops at `<`, index_qualifiers never matched) ->
  `memory::Uninit<u32>` hovers / goes to std/memory.cx. Test `test_uninit_type_hover_in_expression`.
- Completion: `memory::` adds the compiler-provided ops (layout queries, byte ops, raw copies,
  provenance) with signature detail (`memory_operations`). Test `test_memory_module_completion`.
- Editors: tree-sitter corpus `memory_ops.txt` (grammar already parses `.new` / Uninit / bitcast:
  no grammar change, no Zed re-pin). VS Code: byte ops after `memory::` = support.function.builtin;
  `Plain` before `>` / `+` / `, U` = support.type.builtin (heuristic: next type param uppercase);
  scope test `memory_ops.cx`. Formatter fixture `tests/formatter/memory_ops.*` + fmt-cx render
  snippet `memory-plain-uninit` (byte-equal; std/memory.cx already in the render corpus). fmt-cx
  code unchanged.
- Left (slice 3): checker "why not Plain" detail (padding at offset N / char / pointer field,
  D672-D674) on `T: Plain` / E0832 hover; block static_assert inner hover.

### c-raw-mem-ed (slice 1: ed4 nits, Plain bound hover, Uninit hovers pinned)
- Nits: `Analysis::import_aliases` (bound name -> import path); byte-op hover needs the qualifier
  to name `std.memory` (unresolved `memory::` no std doc, `import std::memory as mem` gets it;
  test `test_user_memory_module_keeps_own_hover`, std doc on old). Active-target annotated
  `static_assert(false)` still E0835 (`--target macos-arm64`). Default-body nit moot: requirements
  end in `;` (parser), so every impl overrides; `test_requirement_definition_lists_every_impl`.
- Hover: `Plain` in a bound slot (token before is `:` / `+`) = builtin doc (rule, not-Plain list,
  E0832); never inside `$"` holes. Uninit<T> methods already hover their std/memory.cx docs.
  Test `test_plain_bound_and_uninit_hovers` (Plain empty on old).
- Left (slice 2+): `memory::Uninit<u32>` type name in expression form (`.new()` call) has no
  hover (no type reference recorded); per-type "why not Plain" detail from checker; completion
  after `memory::`; tree-sitter `.new` / Uninit corpus; VS Code scopes; fmt-cx / C++ fixtures for
  Plain / byte ops / Uninit; block static_assert inner hover.

### c-static-assert-ed4 (slice 2c: ed3 nits, offset_of / bound-call go-to-def, annotated static_assert, byte op hovers)
- Nits: layout hover cut backs off to a UTF-8 scalar start (old cut killed the server); checker tags
  folded size_of / align_of / offset_of (`Expr::layout_query`, copied for instances); test for failing /
  non-constant assertion hovers + focused probe rechecks (`test_static_assert_hover_cut_failing_and_focused_probe`).
- Go-to-def: checker `index_offset_path` links each `.f` of an offset_of path to its field; bound calls
  link to the interface requirement (`bound_requirements` map of synthesized bound methods), LSP
  `interface_impl_methods` appends the impl methods (D-C98). A direct call on a generic instance
  (`bx.score()`, `impl Score for Holder`) already went to the impl method. Test
  `test_offset_of_path_and_generic_impl_definition` (bound call None on old).
- Annotated module static_assert: root cause = parser dropped its `@target` conditions (never gated:
  inactive false assertion = E0835). `Module::static_asserts` = `StaticAssertion {expr, span,
  target_conditions}`; select_target filters; formatter + lex probe record annotation ends -> own line
  like fn in C++ and fmt-cx (fmt-cx code unchanged, already broke there). Fixture `static-assert-annotated`.
- Hover: `memory::bitcast` / `transmute` / `bytes_of` / `bytes_of_mut` / `zeroed` / `read_from` (builtin_site,
  only after `memory::`). Test `test_memory_byte_operation_hovers`.
- Left: block static_assert inner hover (debt row), VS Code / tree-sitter scopes for the byte ops (next
  step), more "At this call" receivers.

### c-static-assert-ed3 (slice 2b: shared bound resolution, layout hovers, static_assert symbols)
- Review SHOULD (imported-name bound): not reachable. Interfaces are not importable by symbol
  (`import geo::Show;` = E0110) and the checker resolves bounds (resolve_bounds) and impl interfaces
  through exact_module only. The checker now exports `exact_unit` (crux.hpp; exact_module delegates)
  and LSP `interface_named` calls it instead of a copy. `GenericHit` carries the declaring unit;
  `bound_declaring` / `projection_hover` take it (was units[0]).
- Hover: `memory::size_of<T>()` / `align_of<T>()` / `offset_of<T>(.f)` -> "`usize` constant **N** for
  target 'x'" (Server::layout_site: smallest checked expr under the word; size / align stay a
  PointerMethod with `constant`, offset_of folds to an Integer); generic `T` -> "answered per
  instance"; `static_assert` -> condition holds (a failing one shows its E0835 diagnostic first).
  Checker keeps a module static_assert's checked condition (module items are never lowered) so
  queries inside it hover; block assertions still clear it (lowered as `true`) -> no inner hover there.
- Document symbols: module static_assert items, name `static_assert`, kind Constant, detail = message.
- Test `test_layout_query_hover_and_static_assert_symbols`.
- Left (slice 2c): go-to-def on offset_of path fields (args cleared by the checker: needs the root
  type kept or a token walk + structures lookup), go-to-def via `impl I` on generic types, more "At
  this call" receivers, annotated module static_assert fmt (C++ joins, fmt-cx differs), inner hover
  in block static_asserts, H2.3b memory::bitcast / transmute / bytes_of / zeroed / read_from hovers.
