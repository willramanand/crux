# R3b / R3c editor tooling: recovery, E2, E3, incremental analysis

ROADMAP.md `## R3` (user bar 2026-11-18: rust-analyzer / clangd class; E2 + E3 inside R3). Seams cite branch
`r3a-editors-lsp` @489d968. Calls D201-D221. Two sub-phases of 8 steps each; each step <= 2 commits, one builder.

## Problem
- Semantic checking stops at the first error. `Source::fail` throws `Stop` (source.cpp:26-29). Every driver loop
  rethrows: checker.cpp:2966-2973, :2989-2996, :3157-3164, :3252-3259, :3359-3366; borrowing.cpp:2072-2079;
  modules.cpp:459-466. The parser already resyncs at statement / declaration level with a cap (parser.cpp:210-235,
  `--error-limit`, default 32 at crux.hpp:70). But the driver (main.cpp:505-507) and the LSP (lsp_server.cpp:552-554)
  never check a file that has syntax errors, so typing in one fn turns off hover / definition everywhere.
  Audit #3 (docs/audits/2026-11-16-project-audit.md:12).
- The formatter turns CRLF into LF (FORMATTING.md:50). There is no `newline` setting (formatter.hpp:6-13). Audit #11.
- R1c syntax is missing from the grammars: `scripts/check-editor-grammars.py` fails on 24 of 547 gated files.
  r1c-array-view.md:268-275 has the checklist. `SymbolReference::Kind` (crux.hpp:940-950) has no alias kind.
- No E2 / E3. Capabilities are limited to hover, definition, symbols and formatting (lsp_server.cpp:1115-1122).
  The request set is fixed at :1444-1446. `resolve_at` does a linear scan (:1236). The index has no scopes, no
  mutability kinds and no stable declaration identity beyond (target file, declaration span) (crux.hpp:939-959).
- Every analysis is a full reload. `analyze` (lsp_server.cpp:526-579) runs `project_context` (cp::resolve, :470-525),
  `load_program`, `check` and `check_borrows`, all synchronously on the main loop (:1541-1574). Each open document
  owns a whole `Program`. Cost is the P1c 100k one-body frontend: Linux 418-428 ms (load 215, check 111, borrow 94;
  archive/fast-builds-p1c-plan.md:132-136, D72) per keystroke, and requests queue behind it (LSP.md:112).
- No latency harness or budgets. LSP.md:116: hover on text that fails early returns null.

## Approach
- **Recovery = per declaration** (D201). The check / borrow / loader drivers become per-unit phase functions with
  try/catch around each declaration. A failed declaration is *poisoned*: any use of it aborts the using body
  silently, so there are no cascades. The parser marks fns whose bodies it had to resync, and keeps a poisoned
  placeholder for each declaration it dropped. Any diagnostic -> no lowering, as today.
- **Formatter**: `\r\n` counts as one line end. Output uses `newline = auto|lf|crlf` (D206).
- **E2 without a second semantic implementation** (D207): completion re-analyzes the text with a probe identifier at
  the cursor. When the checker fails to look up the probe (name / member / `::` / variant / initializer field), a
  hook records the context (scope, base type, module) and stops. A scope index (block spans plus bindings with
  `mut`) is recorded next to `index_binding` (checker.cpp:2690). Docs come from `///` lines above the declaration,
  scanned server-side (D208).
- **Incremental = root-unit recheck** (D211). In a per-document `Program`, the open document is `units[0]`, and no
  unit in that program imports it (cycles are rejected). So any edit that leaves the import set, the imported texts,
  the target and the plan identity unchanged only needs `units[0]` re-lexed, parsed and checked against frozen
  imports. Its own memo entries are dropped by module prefix, and type interning is not reset (source.cpp:532).
  Other open documents that import it rerun fully in the background. The seam lives in the frontend library
  (`src/analysis_session.*`, not in LSP code), so P2's "Function-level incremental" row grows it instead of
  rebuilding it. P2 steps 17-18 (throughput, parallel frontend) speed up the full tier and are not done here.
- **Threading** (D212): one analysis worker on the frontend stack (`run_on_frontend_threads`, stack.hpp). The main
  thread serves immutable snapshots. A semantic request waits for the analysis of its own document version, never
  answers from shifted positions, and can be cancelled while it waits. A superseded analysis stops cooperatively at
  a declaration boundary.
- **E3 on a workspace program**: one background `Program` per package holds every `.cx` under its source roots (a
  new loader mode), and its resolution index serves references, rename, workspace symbols, call hierarchy and
  auto-import. Results are keyed by declaration identity (target file + declaration span), checked against the
  document versions it was built from.
- **Measure first**: `scripts/lsp_bench.py` drives `crux lsp` over stdio on gen_project 10k / 100k and the std-like
  examples. Budgets in D209. Deterministic counters (`crux/stats`) gate every commit; wall budgets gate phase ends.

## File map
- `src/checker.cpp`: `check` :2907-3368 split into per-unit phase fns; declaration loops :2924-2980, consts
  :2984-2997, signatures :2999-3165, layout :3243-3260, traits fixpoint :3262-3300, bodies :3302-3367 (`run` :2878-2904).
  Index hooks :2581-2833 (scopes, probe, alias kind). The probe hook goes on the lookup failure paths
  `field` :1168-1188, `qualified` :1190-1262, and the binding / function lookups at :1363, :2185, :2237.
- `src/borrowing.cpp`: `check_borrows` :2063-2136 (per-fn try at :2068-2071). `src/modules.cpp`: `run` :453-468,
  import failures (`fail` :59-412), plus the new all-modules loader. `src/parser.cpp`: `recover` :210-235, catches at
  :775 / :1136 (poison marks). `src/source.cpp`: collector + cap :97-104. `src/main.cpp`: :505-507 continue after
  syntax errors, capabilities :166.
- `src/crux.hpp`: additive fields only: `poisoned` on decl structs (:603-724), `SymbolReference::Kind::Alias` +
  `mutable_binding` (:939-956), `ResolutionIndex` scopes / probe (:957-959), session API next to `SourceProvider`
  (:928-938).
- New: `src/analysis_session.{hpp,cpp}` (frontend lib; CMakeLists `crux_frontend`).
- `src/lsp_server.cpp` (1605 lines) -> `src/lsp/` {`server` (dispatch, request table), `transport` (`Inbox` :66,
  framing :124-220), `positions` (`LineIndex` :242-326, URIs :363-415), `documents` (:417-525, :719-811), `features_*`
  (symbols :1145, hover / def :1234-1319, format :1321-1418, completion, signature, navigation, tokens, hints, actions)}.
  Bounds stay in one table (:39-48 + new).
- `src/formatter.cpp` (:89, :106-132 line ends), `src/formatter_config.cpp` (:60-90 new key), `src/formatter.hpp`.
- `src/resolution.cpp`: `display_type` :72-108, `describe*` :241-283, `index_declarations` :284+.
- Editors: `editors/tree-sitter-crux/{grammar.js,queries,test/corpus}`, `editors/zed/{extension.toml rev,languages}`,
  `editors/vscode/{syntaxes,src/extension.ts,package.json}`.
- Tests / tools: `tests/test_lsp.py` (25 tests), new `tests/test_lsp_incremental.py`, `scripts/lsp_bench.py` +
  `tests/test_lsp_bench.py`, `scripts/first_diag_parity.py`, `tests/fuzz/fuzz_lsp.cpp` (+ `fuzz-replay-lsp`),
  ctest `editor-grammars`, CMakeLists.txt:397-398 / :473 labels. `tests/formatter/` fixtures.
- Docs: docs/LSP.md (Bounds :83-107, Limitations :109-117), FORMATTING.md, editors/README.md, IMPLEMENTATION.md,
  ROADMAP R3 / R4 / P2 rows, STATE.md, fast-builds.md P2 note (D211).

## Calls (planner defaults; user may overrule)
201. D201: recovery is per declaration + poisoned silence. Statement-level recovery with an error type goes to R4
     general generics (lane A rewrites expression typing anyway). Alt: R3 adds the error type now (2nd checker-core
     edit that collides with R4).
202. D202: the first diagnostic (code, span) of every rejecting fixture in `tests/test_compiler.py` and
     `docs/*_cases.json` equals the pre-change binary's. Phase order is kept, and imported units' diagnostics are
     merged once at the end.
203. D203: the CLI also continues past syntax errors (same diagnostics as the editor, one frontend). Any error ->
     no lowering, non-zero exit.
204. D204: caps: CLI keeps 32 per file (`--error-limit`), LSP 1000 per document; the cap note stays E0002.
205. D205: diagnostics JSON `schema_version` stays 1.0 (same shape, more entries). New `cruxc` capability key
     `semantic_recovery: "declarations"`.
206. D206: `newline` default `auto` = first line end in the input, LF if there is none (rustfmt style). CRLF inside
     comments stays byte-for-byte. The LSP uses the same configuration discovery.
207. D207: probe identifier `__crux_probe` (a document that contains it -> plain scope completion only). Until
     R3c-2, R3b completion pays a full analysis; budgets gate from R3c.
208. D208: `///` docs are raw Markdown. `crux doc` JSON (ROADMAP M) supersedes them when it lands.
209. D209 budgets: p95, Release, 100k gen project, active doc mid-DAG, Win + Linux.
     | metric | budget |
     | --- | --- |
     | hover / definition / signature / highlight | 15 ms |
     | completion | 40 ms |
     | edit -> active-doc diagnostics (any non-import edit) | 60 ms |
     | import-set change / full analysis | 500 ms (re-gated at P2) |
     | importing open docs refreshed | 1 s |
     | semantic tokens, full 2k-line file / range | 20 / 5 ms |
     | references / prepareRename (warm index) | 100 ms |
     | cold start -> first diagnostics | 1.5 s |
     | workspace index warm (background) | 5 s |
     | RSS, 8 open docs + index | 2 GiB |
     Never loosened without user OK. A miss -> fix or record a call.
210. D210: wall budgets run paired under the host lease (memory `shared-bench-host`) at phase ends. Per commit:
     counters (`units_rechecked`, `bodies_checked`, `full_analyses`) with exact expected values. Debug not budgeted.
211. D211: incremental tier = root-unit recheck inside per-document Programs (seam `analysis_session`). Sharing
     checked import units across Programs and fn-level reuse -> P2 "Function-level incremental", built on this API.
212. D212: one analysis worker. Requests never answer from another version's positions; they wait, cancellable.
     Debounce 0 ms for the active doc, 200 ms for background dependents.
213. D213: workspace index covers every package source root under the open folders' manifests. No file-count cap
     (memory `no-arbitrary-limits`); frontend limits apply and are reported; symlinks are not followed outside the
     roots; the scan can be cancelled.
214. D214: rename refuses keywords, non-identifiers, names that collide in any affected scope (scope index), and
     declarations outside workspace roots (dependencies, toolchain std). Edits = versioned `documentChanges`. Through
     an `as` alias it renames only the alias binding (docs/archive/spec/Crux_Std_Imports_Amendment.md).
215. D215: code actions: E0310 fill match arms, E0100 import the pub symbol (one action per candidate), E0104
     `let` -> `var`, E0204 `from NAME` per candidate param, E0111 make `pub`. All are computed in the server from
     its own diagnostics + index; the checker gets no fix-it API.
216. D216: test-only requests `crux/stats` and `crux/dumpAnalysis` exist only when `initializationOptions`
     `crux.testing: true`; otherwise -32601.
217. D217: R3b runs in lane B right after the R3a merge, before H1. Step 1 must land before R4 general-generics code
     (R4 step 0 is doc only), so lane A rebases once. Lane A's S2 touches `borrowing.cpp` internals; step 1 touches
     only the `check_borrows` driver loop. R3c follows R3b; then H1.
218. D218: generic-type hover / completion / signature help / inlay hints and type hierarchy (interfaces) belong to
     R4 steps (general generics, operator interfaces), with `test_lsp.py` cases. R3 code reads checked `Type`s
     only, so it extends without rework.
219. D219: ctest `editor-grammars` (label fast) wraps the grammar script. Missing npm deps -> CTest skip, reported
     as unvalidated, never as a pass. Steps 3-4 are tooling-only -> may run in lane C.
220. D220: semantic token legend uses standard types plus custom modifiers `mutable`, `public`; `defaultLibrary`
     marks std. Tree-sitter / TextMate stay the base colouring.
221. D221: inlay hints: inferred binding types, parameter names (skipped when the argument is a same-named
     identifier), inferred `from p` on borrow-returning signatures. Each has its own setting, all on by default.
222. D222 (R3b.1): recovery catches only an error reported in the declaration's own source. E0002 (limits, cap
     note), a bare `Stop` (nothing reported) and an error reported in another source stay fatal.
223. D223 (R3b.1): a duplicate declaration poisons the later one only; the first stays usable, so uses of the
     name type-check against it.
224. D224 (R3b.1): poison granularity = whole function body / constant / alias / nominal type. A use of a
     poisoned declaration throws `Poisoned` (silent) and ends that body's checking, so later errors in the same
     body are not reported. Statement-level continuation needs the error type (R4, D201).
225. D225 (R3b.1): type errors anywhere -> borrow checking does not run (check() throws after merging). Borrow
     errors recover per function once types pass.
226. D226 (R3b.1): loader recovers per import: a failed import (missing file, bad module, conflict) truncates
     the units / names it introduced and the next import continues. Parse errors stay per-file (parser recovery);
     loader errors stop before check, so no partial-program checking.
227. D227 (R3b.2): recovered syntax errors in the entry file -> load + type check continue; borrow check never
     runs, nothing is lowered, no object. `checks.types` stays `not_run` unless a type error reports (`failed`).
     A body that needed a resync (statement level, or the body failed after a complete signature) is
     `partial_body`: its signature checks and stays callable, the body is skipped. A declaration that fails after
     its name (fn / const / type / struct / enum) stays as a poisoned `placeholder`, registered by name, so uses
     abort silently (no E0100 cascade). Before the name, destructors, imports, globals: dropped, no placeholder.
     Syntax errors in an imported file stay fatal (D226). `type` joins the declaration resync points.
228. D228 (R3b.2): "keep the last analysis while there is no Program" applies to documentSymbol only: a text
     with no syntax tree answers with the outline of the last text that parsed (ranges may trail the edit).
     Hover / definition never answer from an older version's positions (D212), so they stay `null` then.
229. D229 (R3b.4): `SymbolReference::Alias`: a name that spells a `type` alias (type position, initializer, `Alias.`
     qualifier, import of a `pub type`) navigates to the alias declaration, not through it to the target. Hover =
     `module m` / `[pub ]type Name = <as written>` / `// resolves to <resolved>` (second line only when the two
     spellings differ). Only an alias checking already resolved is described; one left unresolved by an earlier
     fatal error stays blank (navigation never resolves, D224). A private alias of another module is not visible.
230. D230 (R3b.4): `scripts/check-editor-grammars.py` no longer extracts the constant operands of a
     `"..." + runtime + "..."` concatenation as sources (they are fragments: 17 of the 24 failures were cuts such as
     `fn main() { var a: u8[4096] = [`). Gated extracted fixtures 512 -> 455; report-only 963 -> 761. The other 7 were
     real: `[value; count]`. R3b.5: a constant operand whose brackets balance (outside strings / comments) is a whole
     source joined to a runtime prefix / suffix and stays a fixture; only cut operands drop. Gated 455 -> 495
     (= 512 - the 17 fragments), report-only 889, 0 gated failures, `--vscode` clean.
231. D231 (R3b.5): request params that miss the table's shape (no `textDocument.uri` string, position / range
     members not integers in 0..2^31-1) answer -32602 InvalidParams naming the member; before they answered `null`
     or an empty result. An unknown method's -32601 message echoes at most 128 bytes of the name. Caps:
     documentSymbol 1000 symbols counting children (first 1000 in pre-order + showMessage warning), hover 64 KiB (cut at a UTF-8
     boundary + `// ... hover truncated` line). A refused document (too large / outside roots) still answers `null`.
232. D232 (R3b.6): completion caps + probe order. <= 1000 items: prefix matches (case-folded) kept first, rest in
     sort order, `isIncomplete: true` + `truncated_responses`. `///` docs per item cut at 4096 B on a UTF-8 boundary
     + `...`. At most 3 probe analyses per request, first that records a probe wins: (1) word -> `__crux_probe` in
     place; (2) `__crux_probe: 0` when the cursor is a field slot of an initializer (innermost open bracket `{`, previous
     token `{` / `,`); (3) closers of the open `(` / `[` above the innermost `{` + `;` (unterminated call / index).
     No hit -> outside any `{` = item keywords; else scope list from the current analysis (no locals). Sort groups:
     locals, items, modules, keywords. Snippets only with client `snippetSupport` and no `(` after the word.
233. D233 (R3b.6): "scope index" = the checker's scope stack snapshotted at the probe (innermost first, shadowing
     by first hit; detail `let` / `var` + type). No per-block span table: the probe sees exactly what checking sees,
     and the block-span index is built with R3c.4 rename, which needs it for conflict checks. Alt: span table now
     (unused by anything else in R3b).
234. D234 (R3b.7): hover shows `///` docs after the code fence (not for locals); signatureHelp answers on a callee
     from the document's own analysis first (zero probe analyses for a complete call), else exactly ONE probe analysis
     of the closed call (unterminated call: closers of the open `(` / `[` above the innermost `{` + `;`, rest of the
     line dropped). `null` in comments / strings / unknown or non-function callees / unterminated outside a body.
     Label = `display_function`, <= 64 KiB (UTF-8 cut + `...`, parameters past the cut dropped), method receiver
     not a parameter, `activeSignature` 0, `activeParameter` = commas of that call before the cursor. Alt: up to 3
     probe attempts like completion (rejected: one closed text covers every case, and costs one analysis).
235. D235 (R3b.7): in a probe analysis the checker checks the arguments of a wrong-arity call before throwing E0102
     (`probe_arguments`; root unit, `probing` only), so nested calls (`add(add(1, |`) reach the inner callee.
     Normal analyses are unchanged.
236. D236 (R3b.7): foldingRange + selectionRange are syntax only, from a tolerant text scan (no analysis, no wait).
     Caps: 5000 folding ranges (first in line order + showMessage + `truncated_responses`), 256 selection positions
     per request (more -> -32602), 64 levels per chain, scan stops at 2M items. Folds are line-based, one per start line
     (longest). Alt: AST-based ranges (rejected: fail on exactly the broken text editors have most of the time).
237. D237 (R3b.7b): users never read `p_<hash>` package identities. Spellings (id -> label, entry flag) belong to
     one plan, never the process: the entry package differs per plan (the editor makes the open file's package the
     entry), so a global last-writer map respelled a document by another document's plan. The LSP binds each
     analysis's own spellings (`Analysis::spellings`, `PackageSpellingScope`) around analysis, requests and publish;
     the CLI, one plan per process, registers a default (`register_package_names`, main.cpp). `user_text` rewrites messages at the output boundaries (CLI text + JSON, LSP diagnostics,
     related info, notes): entry package -> nothing (`main.Mine`), dependency -> `label::` (`dep::lib.Point`); hover /
     symbols / signature use `display_name` (id mapped, then `.` -> `::`). Label = package name (`name@version` when
     two versions load); a label that is empty or the id itself -> `name@version#n` / `package#n`. The label is the package name
     (`vortex-common`), not the import alias (`vortex_common`); hover uses `::` (`vortex-common::lib::Point`) while diagnostics
     keep `.` after the module (`vortex-common::lib.Point`), a mix noted for user review. Internal names (object / metadata files, cache keys) unchanged. Alt: carry
     display names through checker types (rejected: every printer site; boundary rewrite covers all of them).
238. D238 (R3b.7b): type completion in every type slot (binding, parameter, field, variant field, return, `fails`,
     `as`, alias right side, generic / Slice args, `&`, `own`, `?`, parentheses), recognized lexically from the text
     before the cursor; the probe goes in a synthetic `type __crux_probe_slot = <qualifier>__crux_probe;` after the
     imports (types are module-level only, so the slot's own half-typed declaration never has to parse). Alt: parser
     error recovery per slot (rejected: one rule per slot, still fails on half-typed parameter / field lists).
239. D239 (R3c.1): project context cache keyed by canonical manifest root: the resolved `cp::Graph` plus a stamp
     (exists, size, mtime) of the root `crux.toml`, `crux.lock` (and legacy names) and every package root manifest
     in the graph. Revalidated on every use (a few `stat`s), so a disk change is seen even without a watcher; errors
     are never cached (the fallback reason is recomputed); `didChangeWatchedFiles` and `didSave` drop the whole
     cache. Per package, existence-only stamps cover what resolution checks besides the manifest: legacy
     manifest / lock names, the entry, `src/main.cx` and `src/lib.cx` (default entry, PKG0002 / PKG0003, the lock's
     entry fingerprint); editing those files keeps the cache. The root stamps are compared before / after
     `cp::resolve` (a change in between -> graph used once, not cached), but the per-package stamps
     (`resolved_graph`, documents.cpp) are taken after `cp::resolve` returns: a dependency manifest or entry
     changed while it ran is stamped in its new state over a graph built from the old one. `didSave` and the
     watchers (a non-`.cx` change drops the cache) cover that window; without either it lasts until the next
     change of a stamped file. Counter
     `project_resolutions`. Alt: invalidate only on watcher events (rejected: clients without watchers would keep a
     stale graph forever).
240. D240 (R3c.1): worker scheduling. Job = immutable snapshot (shared text pointers of every open document, version,
     target); one job at a time. A request on document X preempts a job for any other document or an outdated
     version of X (that document stays stale and reruns), but waits for X's own current analysis; completion /
     signature probes run on the worker after it. A cancelled request stops waiting (-32800); a document analysis it
     was waiting for keeps running, a probe stops. Watched `.cx` change -> its importers restale; any other watched
     file, a malformed list or more than 10000 changes -> every open document restales. Watchers (`**/*.cx`,
     `**/crux.toml`, `**/crux.lock`) are registered on `initialized` when the client offers
     `workspace.didChangeWatchedFiles.dynamicRegistration`. Cancel polls: loader module step, each declaration in
     `recover`, analysis start. Alt: one worker per document (rejected: frontend thread-local state per thread and
     more memory for no latency gain on one active document).
241. D241 (R3c.2): root recheck. An own edit hands the job the document's latest finished analysis of an older
     version (`Document::base`; no request reads it again); the worker re-checks only units[0] of its program:
     `forget_root_checking` (drop root nominal types, root-only result shapes, root layout / depth entries, memos,
     the root's result-position share) -> second target selection + package prefix -> install new source + module
     -> `recheck_root` (every phase, units[0] only; import state untouched: nothing imports the root) -> root-only
     borrow pass when the base's borrow pass ran over all units (BorrowChecker never reads callee bits), else full.
     Base usable only when: it finished every phase once (root errors allowed), same target object + name, same
     project identity (module root + every plan field), every loader probe answers the same now (overlays count as
     files, as the loader asks), every import's text is what the loader would read now (open document text equal,
     else disk size + write time stamped right after the read; a size other than the text's = unstamped), no import
     diagnostic; the new root keeps module name and the (path, alias) import list in order and declares no import
     alias name. Rerun full (same call) when the recheck: needs a shape another unit would create (D242), hits any
     E0002, leaves an import diagnostic, or throws. Cancel keeps the base reusable (forget is idempotent); anything
     else retires it. A text that does not parse keeps the earlier base. Alt: per-unit dependency graph recheck
     (rejected for now: R3c.3 workspace program owns multi-unit; root-only is the hot path for typing).
242. D242 (R3c.2): result shapes. A shape's creator (spellings, `module_name`) = the unit resolving it first:
     constants run root last, signatures root first, bodies root last. Each shape records the earliest phase a
     non-root unit resolved it; forget keeps a root-created shape that another unit resolved (`reclaim`) and drops
     the rest. On the recheck's first root resolution: root first (phase order) -> spellings must equal the shape's;
     else a reclaimed shape fails (a full check would spell it from the other unit). Fail or a reclaimed shape the
     new root never resolves -> rerun full. Nested spellings do not reach LSP output today (display drops them), so
     the rule is conservative; test_lsp_incremental asserts the fallback is taken (64 / 1343 edits on the fixture).
243. D243 (R3c.2): budgets. Type-name bytes: the recheck resets the interning table (as a full check does: the
     composites on the old root's nominal types are keyed by names the new root replaces, so a kept table grew
     ~600 KB per edit on a 60-struct file) and starts from what the last full check spent (imports + the old
     root; not the running total, which added up over rechecks) against a budget recomputed from the new program
     size; base refused when that spend > budget / 2. Result positions: the root's share is given back on forget, the import
     share must fit the new budget. A recheck spends at least what the full check would, so it never passes where
     full fails; any E0002 reruns full, so it never fails where full passes.
244. D244 (R3c.2): counters + dump. `crux/stats`: `finished_analyses` (was `full_analyses`: every finished non-probe
     job), `full_analyses` / `incremental_analyses` (of those with a result), `units_rechecked` (units the rechecks
     checked), `fallbacks` {reason: count}, `interned_type_name_bytes` (composite name bytes the worker's interning
     table held after the latest finished analysis; per-thread, so the worker records it). Testing-only `crux/dumpAnalysis {textDocument, full?}` -> `{state,
     incremental, units_checked, fallback}`: state = version, complete, LSP + raw diagnostics (report order),
     references, imports, units (load order), nominal + shape keys (shapes by spelling, not creator), layouts, root
     function signatures + parameter-replacement bits, root inactive spans, result positions (sorted lists); `full`
     runs a detached full analysis of the current text (never installed, never a base).
245. D245 (R3c.3): workspace program = per indexed root one `load_program_partial` entered by a synthetic module
     `__crux_workspace__` (path `<root>/__crux_workspace__.cx`, answered by the job's provider, never disk) built as
     a `Module` (no parse: a keyword-named directory cannot break it) with one `import <logical> as __crux_w<N>` per
     `.cx` file. Packages: every package of each `crux.toml` found whose source root is inside a folder, plan entry
     package = that package with the synthetic entry (deduped by source root). Partial mode: an import that stops in
     the unit it loads (syntax error, E0112 name mismatch, any Stop) is forgotten like a D201 failed import, never
     fatal; then `check` (Stop caught), no borrow pass, `index_declarations` for every unit but the synthetic one.
     Programs are dropped after indexing; the index keeps sites, symbols and each file's text as read.
246. D246 (R3c.3): freshness. `workspace_generation` bumps on every change a build reads (any `invalidate`,
     `mark_all_stale`, disk events, didSave, folder changes); a build stores its generation + open (key, version)
     map and serves only when both equal the server's now; else the request waits for a build (preempting other
     jobs as `make_room` does; cancellable). A change cancels a running build. Background refresh: with folders,
     after the open documents are analyzed and 200 ms after the last change; a failed generation is not retried.
     Whole rebuild per change (per-file reuse -> R3c.7 latency pass if D209 `references` / warm budgets miss).
247. D247 (R3c.3): references identity = (path_key(target), declaration span) of the `resolve_at` hit. Sites = own
     analysis references with that identity ∪ index sites, deduped by (file key, span), sorted by file then span;
     `includeDeclaration` keeps the sites equal to the declaration. Alias bindings / uses / import segments resolve
     to the aliased declaration (rename through aliases stays D214). documentHighlight = the own analysis's sites
     in this file only (kind Text). Cap 100000 (+ showMessage, `truncated_responses`).
248. D248 (R3c.3): workspace/symbol: query string <= 256 B (else -32602); ASCII case fold; rank exact > prefix >
     substring > subsequence, then name, container, file, offset; empty query = all; cap 1000 (+ showMessage).
     Symbols only from files under the folders, each from its own package's program (D237 spelling: container =
     module name as that package spells itself, `module::Type` for members); kinds as documentSymbol (alias = 26).
249. D249 (R3c.3): folders from `workspaceFolders`, else `rootUri`, else `rootPath`; at most 64 (+ showMessage);
     `workspace/didChangeWorkspaceFolders` adds / removes. Scan skips hidden directories and every symlink (so it
     never leaves the folders); `.cx` outside every manifest directory -> standalone root from its `module` path
     (the directories must spell it; else noted and skipped); a file under a manifest dir but outside its source
     roots is not indexed (as project_context treats it standalone only when opened).
250. D250 (R3c.4): rename. Sites = the D247 reference set; edited = sites spelled like the cursor's name (an
     `as` alias spelling keeps its alias; at an alias: its binding + uses in that file only). Collision = any
     other declaration's site spelled `newName` in an affected file (each file with an edit), for a local only
     inside its item (item start .. next item start): conservative, so a qualified `other::newName` in the file
     also refuses. Modules refuse (renamed by moving files). Refusals = error -32803 with the reason, for both
     prepareRename and rename. `newName` > 256 B -> -32602; > 100000 edits -> refused whole (never cut).
     Builtin type names (`i32`, ...) are not refused (not parser keywords).
251. D251 (R3c.5): semantic tokens = resolved identifiers only (checker references of the document + type paths
     the checker resolves); one token per identifier start, first recorded wins. Locals and constants are
     `variable` (`readonly` on constants, `mutable` on `var`); parameters are not split out. `public` from the
     declaration's `pub`; `declaration` where the use is the defining identifier. One resultId per document (the
     latest full / delta answer); a delta against another id answers the full stream; `range` carries no id.
     Delta = one edit (common prefix / suffix of the uint stream). > 200000 tokens -> cut + showMessage.
252. D252 (R3c.5 slice 2): inlay hints from the document's own analysis (no probe). Binding type = `: T` (hover's
     `display_type`, so module-qualified, e.g. `main::Inventory`) after a local declaration not followed by `:`.
     Parameter names on resolved function / method calls with a closed `(...)` (receiver skipped; argument text ==
     the name -> none). `from p` only for a parameter source: a receiver source is the obvious default and shows
     nothing. Settings `crux.inlayHints.{bindingTypes,parameterNames,borrowSources}` (flat, nested under `crux`, or
     bare `inlayHints`), from initializationOptions + didChangeConfiguration; a change sends
     `workspace/inlayHint/refresh` when the client supports it. > 5000 hints -> cut + showMessage.
253. D253 (R3c.6 slice 1): code actions = `quickfix` kind only, one WorkspaceEdit (versioned `documentChanges`) each.
     E0310 arms: statement match -> `.v => {}`; value match -> copies the first binding-free arm's expression
     (none -> no action); payload fields not listed; result (`ok`/`err`) matches and matches with `_` get none.
     E0100 import: workspace-index pub top-level symbols named as the unknown name, other modules only, path =
     `display_name(module)` under the document's spellings, another package's entry module -> package name alone
     (`shared::answer`); labels with `#`/`@` skipped; <= 20 candidates; `isPreferred` only when one. Inserted after
     the last import line, else after the `module` line. E0104 -> `var` only for a `let` statement binding (not
     `if let`/`while let`, params). E0111 -> `pub ` at the declaration line's first non-blank, only inside the
     roots / open docs (rename's `editable`). E0204 `from NAME`, auto-import completion items, callHierarchy =
     slice 2.
254. D254 (R3c.6 slice 2): E0204 `from NAME` only for "ambiguous returned borrow": one action per borrowed
     param (not preferred), ` from NAME` before the body `{`. Auto-import completion: unqualified Scope probes
     + unqualified type slots, prefix non-empty; workspace pub top-level fn / struct / enum / const / alias of
     other modules whose name the scope does not already offer (prefix match, case-folded); detail
     `import PATH`, `additionalTextEdits` = the E0100 import line (shared `import_insertion` /
     `import_module_path`); sortText group `4` (last); <= 50 items. Call hierarchy: workspace index only (no
     index / file outside the folders -> null / []); a call = any non-declaration reference site to a fn /
     method inside another callable's declaration extent (function values count; import segments do not);
     items re-resolved from `uri` + `selectionRange.start`, `data` never read; <= 1000 entries per answer.
255. D255 (R3c.7): budget check = `lsp_bench.py --check benchmarks/budgets.json` (or `--from REPORT`): p95 of each
     `lsp.p95_ms` row on the 100k case only + peak RSS; a budgeted row missing from the report is a miss.
     Signature / highlight / references / prepareRename at the hover positions (prepareRename refusals count
     as answers); semantic tokens on the active doc (~500-line mid-DAG unit, not a 2k-line file) full + a
     50-line range; workspace warm = initialize -> `crux/stats` `workspace_fresh` (one sample per run).
     Import-set change (500 ms), importing-docs refresh (1 s) + 2k-line tokens rows: D338 (C bench 3).
     Auto-import of a symbol whose module the document already imports whole -> `insertText` `m::x` (alias
     when `import m as a;`), no import edit.
256. D256 (R3c.7 slice 2): probes recheck against their own `Document::probe_base` (latest reusable probe
     analysis), never the edits' `base`: up to two programs per open document (RSS at 100k unchanged, 505 MiB).
     A base a request still holds is not offered; the first probe after open / a disk event is full.
257. D257 (R3c.7 slice 2): completion (p95 ~100 / 40 ms) and signatureHelp (~26 / 15 ms) stay over D209 at
     100k; floor = one root recheck (~27 ms). Accepted for R3c; function-body recheck / probe without borrow
     check -> R3d latency step. Other D209 rows met (slice 1). R3d.1 slice 1: both done, no gain; real floor
     = base disk revalidation (editor-r3d.md D271).
258. D258 (R3c.8, security review 2): the workspace scan keeps no file count or on-disk size cap (D213, memory
     "no arbitrary limits"): files under the workspace folders are the user's own, as trusted as for `crux build`;
     the trust boundary is the client's messages (all capped). Links / junctions and hidden directories are
     skipped, so nothing outside a folder is read by the scan; the frontend's 16 MiB-per-program limit applies.
338. D338 (C bench 3): the last three D209 rows in `lsp_bench.py` (budgets.json judges them): import-set change =
     add / remove an unused `import` of a lower same-package module (no cycle, no error; full analysis of the
     active doc); importing docs refreshed = edit (trailing newline) an open module the active doc imports ->
     the active doc's next publishDiagnostics; semantic tokens 2k = a generated 2000-line module opened beside
     the active doc (`semantic_tokens_full_2k` / `_range_2k`; the ~500-line rows stay). Notes `### C bench 3`.
339. D339 (C bench 5): completion with the cursor in the module declaration's name (`module a::b|;`, lexical
     check, `module_name_slot`) runs no probe when the document's analysis is current: it answers top-level
     keywords (probe kind None) from that analysis, as the probe did. The probe renamed the root module, so it
     ran full and left a probe base every later probe refused ("module name"). Not analyzed yet -> probes as
     before. Notes `### C bench 5`.
340. D340 (C bench 6 carry): D339's slot = the file's first token `module` (only blanks / comments before
     it), not any line starting `module` (a body line, a later top-level line probe as before); doc
     `plain_text` pairs mixed emphasis runs per CommonMark (closer keeps pairing, strong first, rule of 3),
     unpaired marks stay literal (`**a*` -> `*a`). Notes `### C bench 6`.
341. D341 (C bench 6): idle prewarm. With no stale document and no job, the active document (last opened
     / edited) whose analysis is current and has no probe base gets one background probe of its text;
     a reusable result becomes its probe base (disk view + overlay keys as of submission, D272). Any
     invalidation cancels it; a request needing the worker cancels it (make_room); other requests never
     wait. One prewarmed base at a time. Default on; `crux.testing` -> off unless `crux.prewarm: true`
     (probe counters in tests stay deterministic). Cost: RSS +1 program (~+45 MiB at 100k). Notes
     `### C bench 6`.
342. D342 (C bench 7 carry, amends D341): closing the active document hands the prewarm to the open
     document active most recently (`Document::active_tick`), none open -> none. A request for the
     prewarming document awaits the prewarm (it becomes the request's probe base: remaining prewarm +
     recheck <= a full probe); a request for another document cancels it and backs the next prewarm
     off 250 ms, doubling per request cancel to 8 s, reset when a prewarm is kept.
343. D343 (C bench 7): `crux.semanticTokenCap` (initializationOptions, read only with `crux.testing`,
     clamped to [1, max_semantic_tokens]) lowers the semantic token cap for the cap test.
344. D344 (C bench 7): `codeDescription` only for a client declaring
     `textDocument.publishDiagnostics.codeDescriptionSupport` (else omitted; the hover explain stays).
     Diagnostic hover looks spans up in a per-analysis index of own-file explained diagnostics; first in
     diagnostic order wins, as before.
345. D345 (C bench 8): background order under a request stream = analyses, then the active document's
     prewarm, then the workspace index. A backed-off prewarm (D342) holds a due background workspace
     build too, and a request cancelling a background build backs the next one off (250 ms doubling to
     8 s, reset when a build finishes). A request that needs the index still builds it at once.
346. D346 (C bench 8b): rename refuses a builtin type name (the checker's TypeName list) as newName;
     a client without workspace.workspaceEdit.documentChanges gets `changes` (uri -> edits). E0311
     quick fix deletes the arm (span to its comma; whole line when alone on it), E0006 appends `*/` at
     EOF. A workspace change never shortens a build backoff (ready_at = max(backoff, now + debounce)).
355. D355 (C batch 12): code actions answer `changes` (uri -> edits) to a client without
     workspaceEdit.documentChanges, as rename does (D346). The D353 hover rank has no LSP-level test:
     doc warnings run only when the file has no errors, so an error and a doc warning never overlap.
356. D356 (C batch 12): E0311 remove-arm on an own-line arm also removes the `//` comment lines right
     above it (a blank line stops it); the last arm on a shared line takes the spacing before it.
357. D357 (C batch 12): the manual link cache (manual_uri) drops on any non-source watched-file event;
     `**/docs/manual/13-diagnostics.md` is watched and its event republishes every document. Clients
     without watched files keep the session cache.
358. D358 (C batch 12): VS Code run lens marks comments / text literals like src/parser.cpp lexes them
     (no `/*` back-search); Crux text cannot span lines (E0007), so no multi-line string case exists.
359. D359 (C batch 13): the D356 walk-up takes only `//` lines at the arm's own indent holding no `=>`:
     a commented-out arm or a less-indented note stays.
360. D360 (C batch 13): only `docs/manual/13-diagnostics.md` is the manual chapter event; a same-named
     file elsewhere is any other non-source change (full restale).
361. D361 (C batch 13): a standalone file under a workspace folder whose `module` name disagrees with
     its path (the index skips it) gets a `workspace-index` warning on the mismatched part. Degraded
     projects (context note) and files outside every folder get none; a type alias spelling is not
     matched.
362. D362 (C batch 13): parameter hints skip the receiver only for `value.method(...)`;
     `Type.method(value, ...)` (identifier before the dot = the method's type) labels `self` too.
363. D363 (C batch 13): a client without watched files gets no manual link cache: the lookup runs
     per use (a few stats per publish) instead of an mtime check. Superseded by D366.
364. D364 (C batch 14): the manual chapter event rule compares `docs` / `manual` /
     `13-diagnostics.md` ignoring ASCII case on every host (a Windows client may send `Docs\Manual`).
365. D365 (C batch 14): a file under a manifest directory but outside its packages' source roots (or
     under a manifest whose graph fails) also gets the `workspace-index` warning (own message,
     range 0:0) beside its `project-context` note; ProjectContext / Analysis `outside_roots`.
366. D366 (C batch 14): without watchers a manual lookup entry lives 2 s (hover moves reuse it; a
     manual created later links on a publish after that); `crux/stats` `manual_lookups`.
367. D367 (C batch 14): inlay hints use a per-analysis HintIndex (text scan, own-file references
     by end, call spans [callee end, arguments end]); a range visits references ending inside it +
     calls whose arguments reach into it; `crux/stats` `hint_references`.
368. D368 (C batch 14): a semantic token cut counts per request but announces once per document
     version (`Document::tokens_cut_noted`).
369. D369 (C batch 14): semantic tokens add import module prefixes (namespace), the receiver type
     of `fn T.m` (resolved like a type path) and builtin type names in type paths (`type` +
     `defaultLibrary`). Field-use `public` still open. Alt: builtins left to the grammar.
370. D370 (C batch 14): benchmark_project.py pins `--debug=none` for a crux whose help lists
     `--debug[=` (as D506); other scripts' `build` callers are cruxc (default none) or pinned.
371. D371 (C batch 15): `ProjectContext::outside_roots` is set only when a resolved graph has no
     package owning the file; a manifest that fails to resolve gives only the project-context
     note, never the D365 index warning. Alt: a third "unknown" index note.
372. D372 (C batch 15): the import prefix scan (D369) starts at the last whole word `import` in
     the import span (which starts at a `@target(...)` annotation when present). Alt: carry the
     keyword offset in `Import`. Builtin check named `is_builtin_type_name` (documents.hpp).
373. D373 (C batch 15): pub field uses + declarations carry the `public` token modifier (read
     from the field detail `Owner.pub name: T`). Alt: look the Field up in the program.
374. D374 (C batch 17): rename collision (D250) skips a site spelled like the new name when it is
     `::`-qualified and its target lives in another file than the renamed symbol (its qualifier
     keeps it); a symbol import `import m::name;` without `as` still collides (it binds the name).
     Text test, not a scope index. Alt: real scope index (debt hardening-debt.md rename line).
375. D375 (C batch 18): inlay hints keep last-good hints per root-unit function (name + kind, same
     text) while the file has a syntax error; remap = text identity + start shift, not an edit-delta
     log (editor-r3d.md "Last-good inlay hints"). Labels of kept functions may lag a signature edit
     elsewhere until the file parses. Alt: delta log per didChange; statement-level recovery.
     C batch 19: only borrow-derived hints (`moved`, `from p`) come from the memo; binding / parameter
     labels stay current.
376. D376 (C batch 19): whole-workspace rebuild per change measured (`scripts/lsp_rebuild_bench.py`, notes
     `### C batch 19`): references after a didChange waits the full rebuild -> 0.38 / 1.5 / 25 s at 50 /
     200 / 1000 modules (superlinear), D209 references 100 ms met only on a warm index. Per-file reuse not
     built in batch 19 (time box): design note in the notes section, debt line kept open (R3c.7 latency).
     Alt: serve the last index for unchanged files + the changed doc's own analysis (no wait).
377. D377 (C batch 20): doc-warning quick fixes. W0701 -> "Make it a plain comment" (each `///` of the
     stray block -> `//`); W0703 / W0707 / E0702 -> "Remove the @tag tag" = the tag line plus its
     continuation `///` lines up to the next tag or the block end (fence-aware, as the doc parser
     groups them). No fix for W0709 / W0711 / W0706 (needs a version / fence / text the user picks).
     Alt: W0707 "did you mean @known" respell; remove only the first line.
## Steps: R3b (diagnostics, R1c, CRLF, E2)
1. [x] [O] Phase-fn split (commit a: no behavior change, ir_snapshot + full Debug identical) -> per-declaration
   recovery, poison, collector, cap, capability key (commit b). Check: multi-error fixtures for each phase (declare,
   const, signature, layout, body, borrow, loader) fail on the old binary and pass on the new one;
   `first_diag_parity.py` 0 diffs; full Debug ctest.
2. [x] [O] Syntax tolerance: parser poison marks + placeholders; main.cpp:505 / lsp:552 continue; LSP keeps the last
   complete analysis for symbols while the current one has no Program. Check: test_lsp cases (syntax error in fn A
   + type error in fn B both shown; hover in B works; a broken signature gives no E0100 cascade); an incomplete
   file never produces an object (CLI test).
3. [S] Formatter `\r\n` + `newline` key (formatter.cpp :89 / :106-132, formatter_config.cpp :60-90, FORMATTING.md).
   Check: fixtures LF / CRLF / mixed x auto / lf / crlf, idempotence, `--check`, stdin parity, LSP formatting on a
   CRLF doc returns CRLF edits.
4. [S] R1c grammars (Tree-sitter + TextMate: `type` item, `SliceMut`, `[e; n]`, expressions in type `[...]`),
   corpus cases, Zed `rev` re-pin; `Alias` symbol kind (hover shows both spellings, definition). Check: grammar
   script 0 gated failures (was 24/547) + `--vscode`; ctest `editor-grammars`; test_lsp alias case.
5. [x] Split `lsp_server.cpp` -> `src/lsp/*` (moves only) + per-method request table (params validated, response
   caps) + interval index for `resolve_at` + `crux/stats` + `lsp_bench.py` baseline (10k / 100k / std examples, JSON
   in `benchmarks/lsp/<date>/`). **Security review 1** (table + new bounds). Check: test_lsp unchanged and green;
   `test_lsp_bench.py`; baseline committed.
6. [x] [O] Completion: scope index, probe hook, locals / params / module items / imports / keywords / `module::` (pub +
   privacy) / members / methods / variants / initializer fields, `///` docs, call snippets when the client
   supports them; <= 1000 items, else `isIncomplete`. Check: test_lsp completion matrix incl. alias, shadowing,
   private-hidden and incomplete-text cases; counters.
7. [x] [O] `signatureHelp` (`(` `,` triggers, active param), `///` docs in hover, `foldingRange`, `selectionRange`
   (syntax only). Check: test_lsp cases incl. nested calls, non-BMP positions, unterminated calls.
8. [x] [S] Phase end: gates, full Debug + Linux, docs (LSP.md bounds / limitations, editors/README, IMPLEMENTATION),
   extension versions, compiler bump, manual check in Zed + VS Code (checklist in ROADMAP).

## Steps: R3c (E3, incremental, budgets)
1. [x] [O] Analysis worker + snapshots + cooperative cancel (atomic flag polled at declaration boundaries) + project
   context cache (invalidated on manifest / lock change and `didChangeWatchedFiles`). Check: test_lsp (hover answers
   during a long dependent analysis; superseded work stops); Linux TSan build of `crux` + test_lsp.
2. [x] [O] `analysis_session` root-unit recheck + fallback rules + counters. Check: `test_lsp_incremental.py`: 300
   seeded edit sequences (gen_project edit ops + random in-body edits), and after each edit the incremental
   `crux/dumpAnalysis` == a fresh full analysis; counters show units_rechecked == 1 for non-import edits. If R4
   generics landed first, the recheck also drops root-owned instantiations.
3. [x] [O] Workspace program (all-modules loader mode) + background refresh + `workspace/symbol` (query <= 256 B,
   <= 1000 results) + `references` + `documentHighlight`. Check: test_lsp cross-package cases, privacy, alias
   identities, stale-version refusal.
4. [x] [O] `prepareRename` / `rename` per D214. Check: test_lsp alias, shadowing, collision refusal, cross-module,
   open-but-unsaved files carry versions, refusal outside roots.
5. [x] [O] Semantic tokens (full / range / delta, one resultId per doc) + inlay hints (D221). Check: golden token
   streams on examples; delta == full after random edits; hint cases; extension settings round-trip.
6. [x] [O] Code actions (D215) + auto-import completion items + `callHierarchy` (incoming / outgoing; client `data`
   re-resolved, never trusted). Check: test_lsp per action (applied edit re-checks clean), hierarchy cases.
7. [O] Latency pass: profile `lsp_bench.py` against D209, fix the hot spots, then the budget check mode
   (`--check benchmarks/budgets.json` `lsp` section). Check: all D209 rows met paired on Win + Linux Release, or a
   call recorded.
8. [x] [S] Phase end: `fuzz_lsp` (framed byte streams + edit / request sequences; 1 h per host, 0 crashes, corpus
   committed, `fuzz-replay-lsp` ctest), **security review 2** (all new request types, workspace scan, rename
   scope), gates, docs, bumps, user sign-off.

## Verification
- Per commit: targeted tests -> fast tier (`lsp`, `formatter`, `editor-grammars`, `lsp-bench` units) -> full Debug
  at step end (memory `test-tiers`). Each new guard is shown failing on the old code.
- Recovery: first-diagnostic parity over the corpus; multi-error fixtures; no lowering after any error.
- Incremental: differential dumps (R3c-2) are rerun at R3c-8; counters exact; TSan on Linux.
- Budgets: D209 paired, host lease, phase ends only; JSON committed.
- Editors: Zed + VS Code manual checklist on `examples/imports/std/*.cx` (no `stdlib/` yet) + gen 100k project.
  Highlighting, diagnostics, hover, definition, format, completion, signature help (R3b); + references, rename,
  tokens, hints, actions, hierarchy (R3c). Untested editors / platforms are reported unvalidated.

## Security (LSP input untrusted)
Every new method declares its param schema + caps in the request table. Positions go through `LineIndex::offset`;
URIs through `uri_path`. Client-sent `diagnostics` / `data` / `previousResultId` are never trusted (the server
re-derives them). Response caps: completion 1000, symbols 1000, references / rename edits / hints 100000 (then
truncate + showMessage). `didChangeWatchedFiles` > 10000 changes -> mark_all_stale. Edits only target files under
the workspace roots or open documents. Reviews at R3b-5 and R3c-8; each mitigation has a test.

## Version / format bumps
Compiler: next free 0.3.x at each phase end (lead assigns at merge; H1 / R1d may take numbers). `cruxc`
capabilities: `semantic_recovery` (R3b-1). `crux capabilities`: `lsp_features` list (project_main.cpp:332-338).
`crux-fmt.toml`: additive `newline` key (an older crux rejects it, as documented). Diagnostics schema 1.0 unchanged
(D205). VS Code `package.json` and Zed `extension.toml` versions bump at each phase end; Zed grammar `rev` is
re-pinned after any grammar commit is rewritten.

## Notes (filled per step)
### R3b.1 per-declaration recovery (D222-D226)
- Commit a: `check()` -> `class Phases` (prepare, declare, constants, signatures, layouts, traits, bodies) in
  checker.cpp, code moved verbatim. G5 2362 IR identical, G3 39/39.
- Commit b: `recover(source, body)` (crux.hpp) = the only catch site. `Source::fail` stamps a global
  `Diagnostic::sequence` + a thread-local `FailureMark`; `merge_diagnostics` appends imported units' entries and
  stable-sorts by sequence -> the first diagnostic is the one the stop-at-first checker reported (D202).
- Poison: `poisoned` flag on Function / Constant / Structure / Enumeration / TypeAlias + scoped `Binding`. Lookups
  (`resolve_type_shape`, `enum_named`, `field`, `find_function` / `find_method`, `lookup`) throw `Poisoned`.
  `Phases::propagate()` = fixpoint: nominal types mentioning poisoned ones, then aliases / signatures.
- Cap: `recover` appends the E0002 note at `error_limit()` (CLI 32 default, `--error-limit`; LSP
  `max_document_errors` 1000). Parser + checker share `error_limit_note`.
- Borrow: only the `check_borrows` driver loop changed (per function + E0210 destructor loop). Loader:
  `follow()` per import, `forget()` truncates units / names on failure.
- Checks: `test_semantic_recovery_per_declaration` (7 phases + cross-module order + cap + no exe + capability)
  -> 7 FAIL on old binary (failfast off), PASS new. `scripts/first_diag_parity.py` old vs new over docs cases +
  IR corpus, final tip: 8548 fixtures, 3405 rejecting, 0 diffs, 32 with more diagnostics. G3 39/39.
- Review round 3: a layout failure poisons every nominal still in `active` (`poison_active`), so a user declared
  before a recursive type (`C{a:A;} A{a:A;}`, `A?`, `A[2]`, A<->B) reports the cycle once. Poison gates checking
  only: `Program::navigating` (set inside `resolve_type_reference`) lets type resolution return poisoned nominals
  (and resolved poisoned aliases) and skips storage checks, so hover / definition reach a type with a field
  error. `forget()` keeps an alias an earlier import set (conflict E0101); not observable outside the loader
  today (loader errors stop before check, D226), so no black-box test.
### R3b.2 syntax tolerance (D227, D228)
- Parser (`Parser::pending` / `partial` / `resyncs`, `keep_failed`): a function whose body resynced (statement
  catch in `block()`, or a body failing after a complete signature) gets `partial_body`; a declaration failing
  after its name becomes a `placeholder` (poisoned, empty body / no fields). Fields additive in crux.hpp.
- Checker: `Phases::enter` registers placeholders in the declare pass (still poisoned; a duplicate one turns into
  an ordinary poisoned duplicate); `Checker::constants` registers placeholder fns and binds placeholder consts
  poisoned; `run` skips `partial_body`. No other phase changed.
- Drivers: main.cpp and `analyze` continue after recovered parse errors, then stop after `check` (no borrow,
  no lowering). `fuzz_frontend` checks recovered trees too. LSP `Document::symbols` = last outline (D228).
- Checks: `test_syntax_recovery_checks_what_parsed` (CLI) + `test_syntax_error_keeps_semantic_analysis` (LSP)
  FAIL on the old binary (`['E0003'] != ['E0003', 'E0102']`), PASS new. `first_diag_parity.py` old vs new over
  docs cases + test-work / test-sink-work corpora (5 batches): 4635 fixtures, 1994 rejecting, 0 diffs, 4 with
  more diagnostics. G3 41/41.
### R3b.3 formatter CRLF + `newline` key (D206)
- `FormatOptions::newline` (Auto / Lf / Crlf), key `newline` in formatter_config.cpp (`auto` / `lf` / `crlf`, else
  FMT0001). `Writer` emits the chosen terminator itself (`line_ends` counter replaces the old trailing-`\n` scan);
  no post-hoc replace, so block comment bytes (embedded CRLF / LF) stay verbatim.
- `comment_text`: a `//` comment drops its trailing `\r`s (lexer keeps them: the span runs to `\n`); used for the
  items and the token signature, so `lf` rewrites and the lossless check agree.
- Auto = `detect_newline`: first line end in whitespace / after a `//` comment (never one inside a block comment).
  `format_source` resolves it per text, so the idempotence reformat re-detects on the output.
- LSP: no code change; `format_source` gets the document text, so CRLF docs get CRLF edits (range formatting
  still compares whole lines, CRLF kept).
- Checks: `test_newline_key_matrix` (LF / CRLF / both mixed orders / no line end x unset / auto / lf / crlf,
  idempotence), `test_newline_check_and_stdin_file_parity`, `test_newline_ignores_line_ends_inside_comments_for_auto`
  (formatter), `test_formatting_keeps_crlf_documents` (lsp); old binary fails both suites.
### R3b.4 R1c grammars + Alias kind (D229, D230)
- Tree-sitter: `array_repeat_expression` (`[value; count]`, fields `value` / `count`; parser.c regenerated with
  tree-sitter-cli 0.27.2). `type` items, `SliceMut<T>` (a `generic_type`) and expression lengths in `T[...]` already
  parsed; corpus `views.txt` pins them (repeat, nested repeat, `u8[WIDTH * 2 + 1]`, alias with a length, SliceMut).
  Highlights: `Slice` / `SliceMut` `@type.builtin` (Tree-sitter + Zed), TextMate `storage.type.view.crux` (the old
  `Slice` scope assertion moved from `entity.name.type` on purpose).
- Grammar script: 24/547 -> 0 gated failures (7 real `[e; n]`, 17 string fragments, D230); `--vscode` 0 problems;
  with `--compiler` 690 gated / 0 failures, 0 demoted. ctest `editor-grammars` (D219) did not exist: added (fast,
  ~4 s, `--skip-if-unavailable` -> exit 77 = CTest skip). Run `npm ci` in both editor dirs to validate.
- Alias: `describe(Unit, TypeAlias)` in resolution.cpp; `visible_alias` (checker.cpp, no resolving, privacy-aware)
  feeds `resolve_type_reference`, `index_nominal`, `index_initializer`; imports of `pub type` link in
  `index_declarations`. `test_type_alias_hover_and_definition` 10 sub-cases, 9 fail on the old binary.
- Not done: aliases are not in `documentSymbol` (outline); extension versions bump at phase end (step 8).
- Zed `rev` pinned to the grammar commit (beca845 at the time of writing; re-pin after any rebase).
### R3b.5 split + request table + bench (D231)
- Split by script (own commit, moves only; line-multiset diff = signatures / decls / reflow): `src/lsp/` `common.hpp`,
  `bounds.hpp`, `transport.*`, `positions.*`, `documents.*`, `diagnostics.cpp`, `features_{symbols,navigation,
  format}.cpp`, `protocol.*`, `server.*`, `interval_index.*`. `Server` methods out-of-line.
- Request table (`server.cpp` `request_table()`): method, param shape (None / Document / Position / Range),
  symbol cap, refused-document policy, testing-only flag, handler. Dispatch validates params first (D231), counts
  `stats.requests[method]`, applies caps in `capped()`.
- `IntervalIndex` (sorted starts + max-end segment tree, `containing(offset)`) built once per analysis for reference
  and type-path spans (`index_positions`); `resolve_at` picks the innermost, ties = first recorded (old linear-scan
  order). Unit test `lsp-interval-index` = brute force on random intervals.
- `crux/stats` (D216): `full_analyses`, `position_indexes`, `truncated_responses`, `requests`; -32601 unless
  `initializationOptions` `crux.testing` (flat or nested) is true.
- Security review 1 (table + new bounds), each with a test that fails on the R3b.4 binary (30 subtests):
  params schema -> -32602 (`test_request_params_are_validated`); unknown-method echo <= 128 B
  (`test_unknown_method_echo_is_bounded`); symbols 1000 (`test_document_symbols_are_capped`, 1502 -> 1000 + warning);
  hover 64 KiB (`test_hover_is_capped`); stats gated (`test_stats_request_only_in_testing_mode`). URIs not separately
  bounded: parsing is linear and the 16 MiB message cap bounds them. Alias test +2 sub-cases (`Sort.small`,
  `geo::Crate`; R3b.4 nit, pass on old too = coverage).
- `scripts/lsp_bench.py` (ctest `lsp-bench` smoke: std + 10k). Baseline `benchmarks/lsp/2026-11-20/windows-release.json`
  (Release, lease held), p50 / p95 ms:

  | case | cold diag | hover | definition | symbols | format | edit -> diag | RSS MiB |
  | --- | --- | --- | --- | --- | --- | --- | --- |
  | 10k | 36.2 / 38.2 | 0.09 / 0.18 | 0.15 / 0.24 | 1.47 / 1.64 | 3.45 / 3.93 | 30.4 / 31.9 | 43.7 |
  | 100k | 94.5 / 116.4 | 0.10 / 0.17 | 0.14 / 0.20 | 1.14 / 1.22 | 2.67 / 2.83 | 90.2 / 96.6 | 106.3 |
  | std | 10.2 / 10.3 | 0.11 / 0.16 | 0.11 / 0.18 | 0.18 / 0.22 | 0.30 / 0.35 | 4.08 / 4.52 | 6.7 |
- R3b.4 nit 1: grammar script keeps balanced constant concat operands (D230 updated); nit 3: editors/README wrap.
### R3b.6 completion (D232, D233)
- Probe hook (D207): `ResolutionIndex::probing` + `CompletionProbe` (`crux.hpp`). The checker records the first failed
  lookup of `__crux_probe` in the root unit just before it would report it (unknown binding / constant / type /
  field / no-fields / enum variant / qualified name / function / method; initializer field slot). Recording never
  changes checking: the diagnostic still throws. Kinds: Scope (+ locals snapshot), Member (type key, array flag),
  TypeMember, Module, Variant, InitializerField (fields given), Type. Probe analyses skip `index_declarations`.
- `src/lsp/features_completion.cpp`: lexical scan (comment / string -> empty list), probe texts (D232), `Collector`
  (locals shadow items; `(label, kind)` dedupe; privacy = `pub` or same module; module items + `imported_symbols`
  + import aliases; members incl. `len` / `slice` on arrays and methods by receiver; static-only for `Type.`;
  variants; missing initializer fields; module members), `Docs` (per-request line-start cache + memo: O(size)
  however many items share a line), call snippets `name(${1:a}, ${2:b})$0` (receiver dropped for methods).
  Imported functions looked up through a per-module name map (imports can name many).
- Server: `completionProvider {triggerCharacters [".", ":"]}`; table row Position shape, refused -> `null`;
  `snippetSupport` read at `initialize`; `crux/stats` + `probe_analyses`, `probe_hits`.
- R3b.5 nits: interval_index comment O(k log n) worst case; `stats.requests` counts only dispatched requests
  (-32601 / -32602 / closed-document refusals not counted; test in `test_stats_*`); early -32601 / -32602 replies go
  through `reply_error` (takes the cancellation entry first; not testable deterministically: dispatch checks
  cancellation before validation); `lsp_bench.py` renews the 30-min lease before every later case, yields
  (release + queue) when a waiter refuses renewal (`test_lsp_bench.py` lease test).
- Tests: `test_completion_matrix` (scope / shadowing / members / methods / variants / contextual `.` / `module::` +
  private hidden / alias / initializer / types / keywords / comment / incomplete text), `..._details_docs_snippets_and_counters`,
  `test_completion_is_capped` (1500 consts -> 1000 + prefix first; doc cut 4096 B). Old R3b.5 binary fails them.
- Bench `benchmarks/lsp/2026-11-20/windows-release-r3b6.json` (Release, lease held, but 33 cl.exe of another
  project running -> contended; compare ratios only), completion p50 / p95 ms: 10k 32.5 / 36.9, 100k 120.1 / 379.2,
  std 6.6 / 12.4 (= one full analysis per attempt; p95 tail = 3 attempts on positions with no probe). Edit -> diag
  same run: 10k 40.2 / 42.7, 100k 110.3 / 119.9 (baseline 30.4 / 90.2 p50: load). Budgets gate from R3c (D207, D210).
- Probe nit: a `Member` probe on a non-structure receiver (`count.|`, an `i32`) records a `display_type` key and no
  structure, so `members()` is empty: completion answers only `len` / `slice` where the type has them. Pinned by the
  `count.|` case in `test_completion_matrix`; no guard (nothing to offer, a dedicated message would be noise).

### R3b.7 signatureHelp, hover docs, folding, selection (D234-D236)
- `src/lsp/text_scan.{hpp,cpp}`: tolerant bracket / comment / string scanner shared by the three new methods. Frames
  `{open, start, end | unclosed, parent}`, tokens (strings, `//`, `/* */`), `import ... ;` runs, innermost frame per
  sorted probe offset, per-frame cuts (`;` `,` `}`) in CSR form. A closer that matches no open frame searches at most 16
  frames down, else is ignored. Stops at `max_scan_items` (2M frames + tokens + cuts).
- `src/lsp/docs.{hpp,cpp}`: `Docs` moved out of `features_completion.cpp` (shared by completion, hover, signatureHelp).
  Completion includes now list what it uses (`<array> <map> <set> <algorithm>`; R3b.6 nit).
- `src/lsp/features_signature.cpp`: innermost open `(` after an identifier that is not a keyword / `fn name(`; active
  parameter = commas of that call before the cursor. Callee resolved from the document's own analysis first (a complete
  call resolves there: zero probe analyses), else ONE probe analysis of the closed call (D235). Label = `display_function`
  (method receiver dropped from parameters), UTF-16 label offsets, `///` docs. `null` inside comments / strings, on
  unknown or non-function callees, outside a `{` body when unterminated.
- `src/lsp/features_structure.cpp`: foldingRange (multi-line brackets, a closer that opens its line stays visible; block
  comments + runs of whole-line `//`; consecutive imports) and selectionRange (word / literal -> segment -> bracket
  interior -> brackets -> ... -> document), both from the scan alone (no analysis wait).
- `checker.cpp`: `probe_arguments` checks the argument expressions of a wrong-arity call in a probe analysis before the
  E0102 throw, so `add(add(1, |` (outer call closed by the probe text) still reaches the inner callee.
- Hover appends the `///` block after the code fence (not for locals); the 64 KiB cap covers both (code block cut first).
- Server: `ParamShape::Positions` (<= 256 positions, each valid, else -32602); caps in bounds.hpp (`max_folding_ranges`, `max_selection_positions`,
  `max_selection_levels`, `max_scan_items`); capabilities
  `signatureHelpProvider {["(", ","], retrigger [","]}`, `foldingRangeProvider`, `selectionRangeProvider`.
- Tests (old R3b.6 binary fails all new ones): `test_signature_help` (functions, methods, static, nested calls, active
  parameter, null cases, non-BMP block comment before the call in both encodings, counters),
  `..._uses_the_documents_own_analysis_for_a_complete_call`, `..._label_is_capped`, `test_hover_shows_doc_comments`,
  `test_folding_ranges`(`_are_capped`), `test_selection_ranges`(`_are_bounded`); capability names added to the lifecycle
  test, new methods added to the params-validation test.
- Known: the non-BMP test puts the astral character in a block comment: a string literal in a `let` before the call
  made the probe analysis fail (language has no string expression yet), so signatureHelp was `null` there.

### R3b.7b user-reported fixes (D237, D238)
- Package names (D237): `source.cpp` per-plan `PackageSpellings` + thread-local `PackageSpellingScope` (process default
  for the CLI) + `user_text` / `display_name`; `assign_package_labels` split out of
  `read_source_plan` (LSP plans label too); `Source::report`
  and `lsp/diagnostics.cpp` rewrite messages, related info, notes. LSP binds `Analysis::spellings` in `analyze`,
  `request`, `current`, `publish`. Tests: `type-parser` (two plans disagreeing on the entry, nested scopes, default),
  `test_package_spelling_follows_each_documents_plan` (dependency module analyzed after the app), `test_package_identities_never_reach_the_user`
  (vortex example: hover, symbols, completion, signature, diagnostics), `test_diagnostics_spell_packages_by_name`
  (CLI text + JSON). Not user messages, so unchanged: default output name of a non-entry `entry_module`, metadata.json.
- Type slots (D238): `features_completion.cpp` `type_slot` / `slot_probe_text`; probe-alias label filtered from items.
  Test: `test_type_completion_in_every_type_slot` (~37 slots + value-position negatives + `geo::`; old binary 22 fails).
- Review nits: `Checker::Unwind` RAII (scopes, loop_breaks, constant_initializer, allow_unsized) per probe argument and
  per body; `TextScan::unseen` for probes past a truncated scan; a string ends at the newline after `\`; selection
  offsets clamp to the text end, `trimmed` clamps start. Zed guard: ctest `editor-manifests` (fast, stdlib).
- Known: `test_selection_past_the_text_end_clamps_to_the_end` also passes on the old binary (positions were already
  clamped in `LineIndex::offset`; the `value_or` fallback is unreachable after validation): guard, not a RED proof.

### Phase-end carry (R3b.2 review nits; R3b.8: 1 fixed, 2 -> ROADMAP Hardening debt)
1. Fixed in R3b.8. `checker.cpp:3040` `Phases::enter` + `parser.cpp:437` `keep_failed`: a placeholder is registered before a later
   real declaration of the same name, so `fn a(: ) {} fn a() {}` adds E0101 on the real `a`.
2. Debt (ROADMAP R3b). `main.cpp:286-290` sets `checks.types = not_run` after syntax errors although the parsed parts were type-checked
   (D227); JSON consumers can misread it.

### R3b.8 phase end (0.3.16)
- Gates on the code tip (45940a6, before a one-line clang-format fixup): G1, G3 Win Debug 47/47, G4 Linux Debug 46/46, G10 TSan 46/46, G6 ok, G5 2764 IR
  identical / 0 differ vs main 1244f90 (corpus frozen from this G3 run, 2296 fixtures); exit gate on the rebased tip.
  `phase_end.ps1` not used: its extra parts (Release, fuzz, timed T1 / T2) are the P1c perf set; R3b changes no
  codegen and lane C held the host lease. Timed LSP budgets stay R3c.7 (D209).
- Carry nit 1 fixed: declare pass maps name -> placeholder-only; a clashing placeholder yields (`Poisoned`), a real
  declaration takes the name over; `constants()` skips the duplicate check against a placeholder. Test fails on
  the old binary. Nit 2 -> ROADMAP Hardening debt (needs a `partial` check value = schema change vs D205).
- Security review 2 (LSP trust boundary, untrusted input): framing (length, header, duplicates: fatal, tested),
  JSON (depth, string, array, members, values, number, UTF-8, ids: tested), documents (size, count, total, edits),
  params schema + positions, cancellation ids, response caps (symbols, hover, completion + docs, signature label,
  folding, selection positions / levels), text scan work bound: each with a test. Gap found: `max_document_errors`
  (1000 per document) had none -> `test_document_diagnostics_are_capped` (fails with the cap at 5000) + LSP.md row.
- Versions: compiler 0.3.16 (R4a.8 merged later, took 0.3.17, D119), Zed + VS Code extensions 0.2.0. Zed grammar
  `rev` beca845 kept: on main, grammar unchanged since.
### R3c.1 analysis worker + snapshots + cancel (D239, D240)
- `src/lsp/worker.*`: one thread (`run_on_frontend_threads(1)`, plain-thread fallback), one job at a time; job =
  shared text snapshots of every open document + version + target + cancel flag; result handed back under a mutex,
  then `Inbox::wake()` so the main loop collects it. Main thread owns documents, generations and output.
- Cancel: thread-local `const std::atomic<bool>*` bound by `CancellationScope` (source.cpp); `poll_cancellation()`
  at analysis start, each loader module step (modules.cpp `visit`), each declaration in `recover` -> throws
  `AnalysisCancelled`, rethrown past `analyze`'s catch-alls. Type interning, spellings, failure counters were already
  thread-local; `Type::operator==` compares structurally across interning tables.
- Scheduling (`documents.cpp`): `invalidate` bumps generation, own edit = urgent, dependent = 200 ms debounce,
  cancels that document's running job; `current()` -> `make_room` (preempt foreign / outdated, await own) ->
  `submit` -> `await` (pumps frames; cancelled request -> `Interrupted` -> -32800). Results install only when the
  generation still matches.
- Context cache D239 (`resolved_graph`), `didChangeWatchedFiles` + watcher registration D240.
- New stats: `analyses_started`, `cancelled_analyses`, `project_resolutions`, `analyzing`. test_lsp tearDown fails
  on sanitizer reports in server stderr (TSan child exits via `_Exit`, so its rc never showed them).
- Test hold: env `CRUX_INTERNAL_ANALYSIS_STALL=<file name>:<ms>` keeps that document's analysis running for at
  least ms (stops early on cancel), so the cancel / supersede / preempt tests do not depend on build speed.
- Tests (8 new; all 8 RED on the pre-R3c.1 binary 1a49336, 6 error + 2 fail, rechecked in R3c.2):
  `test_hover_answers_during_a_long_dependent_analysis`,
  `test_request_on_another_document_preempts_a_background_job_and_reruns_it`,
  `test_superseded_analysis_stops_early`, `test_cancelled_request_stops_waiting_for_its_analysis`,
  `test_project_context_is_cached_until_a_manifest_changes`,
  `test_context_cache_sees_entry_changes_without_watchers`, `test_watched_source_change_restales_its_importers`,
  `test_watchers_are_registered_when_the_client_supports_it`.
- Gates: G1, G2 38/38, G3 Win Debug 47/47, G10 Linux TSan 46/46 (lsp 78 s; first run caught a missing `<utility>`
  on libstdc++), check-cpp rc 0.

### R3c.2 root-unit recheck + fallbacks + counters (D241-D244)
- `src/checker.cpp` / `crux.hpp`: `forget_root_checking` + `recheck_root(program, syntax_stop, needs_full)` run
  every phase over units[0] only; `Program::checking_phase`, `root_rechecking`, `reclaim_failed`; shapes carry
  `import_phase` / `reclaim` / `root_seen` (D242 creator rule). `src/borrowing.cpp`: `check_borrows(root_only)`
  checks units[0] functions + root callers only when the base's borrow pass covered every unit.
- `src/analysis_session.*`: `UnitOrigin` per non-root unit (path, text or disk size + write time),
  `base_blocker` (probes, import texts, import diagnostics, budgets D243), `root_blocker` (module name, import list,
  alias names), `prepare_root` / `install_root`.
- `src/lsp/documents.*`: `Document::base` (latest reusable finished analysis, older version), `recheck` ->
  Refused / Rerun / Complete / Stopped; `Hold` guard restores the base's root on any exit; cancel keeps it reusable;
  Rerun -> same call runs full and records `fallback`. Counters + `crux/dumpAnalysis` per D244; test_lsp /
  test_lsp_bench read `finished_analyses`.
- Test `tests/test_lsp_incremental.py` (ctest `lsp-incremental`, fast label, 50 sequences; `lsp-incremental-full`, G3 / phase ends, 300): seeded sequences
  over gen projects (seeds 3/4/5, 7 modules, 2 packages) + a shapes fixture; per edit dumpAnalysis equals
  the full analysis of a second `crux lsp` with the same documents open (a `full: true` dump on the server under
  test reset its table before every recheck) and `units_checked == 1` when imports unchanged. Plus a bounded
  fixture: 60 structs in Result / array / ref signatures, 300 back-to-back rechecks, no full between; every edit
  a recheck and `interned_type_name_bytes` flat (RED on 94defc2: 10690 -> 1978409; fixed: 4031 -> 4031). Tip run: 1343 edits, 1032 root rechecks,
  fallbacks {imports 117, import changed 113, shape 64}, 0 failures.
- Cancelled recheck (fix round 2): env `CRUX_INTERNAL_ANALYSIS_STALL=<file>:<ms>:<poll>` holds once per process at the
  `<poll>`th cancellation poll of the first root recheck after `install_root` (`PollObserver`, `source.cpp`; stat
  `analysis_holds`). `run_cancelled` (polls 1 / 6 / 25 / 45 / 54 of a ~55-poll recheck: first declaration, early
  signatures, mid phases, borrow check): v1 open, v2 held, v3 cancels it; v3 must be a root recheck equal to a full
  analysis (no fallback), exactly one cancelled analysis, then v4 / v5 too. RED: second `forget_root_checking` skipped
  -> FAIL at polls 25 / 45 / 54 (alias_result_positions, layouts, nominal; polls 1 / 6 stop before any phase state
  changes); `base.reusable = false` in the cancel catch -> FAIL at all 5 (`not reusable`).
- RED: forget skipped -> 10 FAIL (alias_result_positions, layouts, nominal) then a "string too long" throw; spelling
  rule off -> only the "shape fallback taken" meta-assert fails (nested spellings unobservable, D242).
- R3c.1 tests rechecked: all 8 pass on the tip (lsp 63 s).
- Gates: G1, G8 73 files, G2 41/41, G7 1/1, G10 Linux TSan 49/49 (1152 s); each commit builds alone.

### R3c.3 workspace index, references, documentHighlight, workspace/symbol (D245-D249)
- `src/modules.cpp` / `crux.hpp`: `load_program_partial` (D245) = `Loader::run(true)`: a Stop inside a visited
  import's recovery forgets that import (D201 path) instead of aborting; the program returns with entry diagnostics.
- `src/lsp/workspace.*` (new): `build_workspace(WorkspaceJob)` on the analysis worker. Scan (no symlinks, no dot
  dirs, polls cancellation per entry) -> manifests via `workspace_packages` (`documents.cpp`, shares `plan_for`
  with `project_context`) -> each `.cx` to its deepest package source root or a standalone `module`-path root ->
  per root one synthetic entry `__crux_workspace__.cx` importing every file, `load_program_partial` + `check`
  (Stop kept, cancel rethrown) -> `index_declarations` per unit; sites keyed by `declaration_identity` (D247),
  symbols only for own-package units under the folders (D248).
- `src/lsp/features_workspace.cpp` (new): `workspace_fresh` / `current_workspace` (D246: generation + open
  versions, preempt + await, cancellable), `references`, `document_highlight`, `workspace_symbols`;
  `server.cpp`: capabilities, `ParamShape::Query`, `workspace/didChangeWorkspaceFolders`, background refresh
  (`workspace_due`, 200 ms), stats `workspace_builds` / `cancelled_workspace_builds` / `workspace_programs` /
  `workspace_files` / `workspace_fresh`. Bounds in `bounds.hpp` (refs 100000, symbols 1000, query 256 B, folders 64).
- Tests (`tests/test_lsp.py`): cross-package refs through an `as` alias + private `helper` in two packages (never
  mixed); symbol rank / containers / hidden dir / broken file / 257 B query -32602 / watched new file; symbol cap
  (1100 fns); refs cap (100001 calls); highlight own file only; stale-version refusal (stall
  `__crux_workspace__.cx:1500`, edit mid-build -> answer from the new version, `cancelled_workspace_builds >= 1`);
  70 folders -> cap message, add / remove folders. Lifecycle test asserts the new providers (unsupported -> codeLens).
- RED (mutation, rebuild, restore): freshness check -> `workspace != nullptr`: 4 FAIL; partial rethrow: 1 FAIL
  (broken file empties its package); hidden-dir skip off: 1 FAIL; own-package filter off: 1 FAIL. On main every new
  test fails (methods -32601).
- Gaps: whole rebuild per change (no per-file reuse; R3c.7 if D209 budgets miss); entry modules whose `module` name
  does not match their path are skipped; disk changes seen only via watchers / didSave.
- Gates (fast mode, rebased tip): G1 98 steps, G2 41/41 (incl. `lsp`); G8 / G10 skipped -> hardening-debt.md; each commit builds alone.

### R3c.4 prepareRename / rename (D250)
- `src/parser.cpp` / `crux.hpp`: `reserved_word` + `valid_identifier` (the parser's own reserved set, now shared).
- `src/lsp/features_workspace.cpp`: `declaration_sites` (the D247 site set, own analysis + index) shared by
  `references` and rename. `src/lsp/features_rename.cpp` (new): `rename_target` (resolve, alias = cursor
  spelling != declaration spelling, module / non-identifier / outside-folders refusals), `prepare_rename`,
  `rename` (D250 filter, edit cap, `editable` = open document or under a folder, collision scan, versioned
  `documentChanges`). `server.cpp`: `renameProvider {prepareProvider}`, `ParamShape::Rename`, handler
  `failure` -> error reply (-32803 `RequestFailed`). Bounds: `max_rename_name_bytes` 256, `max_rename_edits` 100000.
- Tests (`tests/test_lsp.py`, fast mode): cross-module rename keeps the `reply` alias + open version 7 / others
  null; collisions in an affected file; alias-only rename; module / keyword / non-identifier / 257 B refusals;
  locals (other function's name ok, sibling local / captured call / shadowing local refused); unsaved v2 text
  renamed with version 2; declaration in a dependency outside the folders refused.
- Gaps: collision check is file-granular (conservative); no client `documentChanges` capability fallback to
  `changes`; edits from the index assume its texts match disk for closed files (D246 freshness).

### R3c.5 semantic tokens (D251; slice 1 of 2, inlay hints = slice 2)
- `src/lsp/features_tokens.cpp` (new): legend, `semantic_data` (references + type paths -> sorted, overlap-free,
  encoded in the negotiated position encoding, `max_semantic_tokens` cap), `semantic_tokens_full` / `_delta` /
  `_range`. `Document::tokens_id` / `tokens` hold the one result per document. `server.cpp`: provider capability
  (legend, range, full.delta) + 3 table rows (range = `ParamShape::Range`).
- Tests (`tests/test_lsp.py`, fast mode): golden stream over `FEATURE_MAIN` (every kind + modifiers) + a range +
  invalid range -32602; delta after an edit applied to the old stream == a fresh full; empty delta on unchanged
  text; stale id -> full.
- Gaps: import module prefixes and the `Point` of `fn Point.sum` are not tokenized (index records only the last
  segment); field uses carry no `public` (use detail lacks `pub`); `defaultLibrary` unset until std ships; no
  random-edit delta oracle; inlay hints (D221) + editor settings = slice 2.

### R3c.5 slice 2 inlay hints (D221, D252)
- `src/lsp/features_hints.cpp` (new): `apply_hint_settings`, `inlay_hints` (references of the document -> binding
  types + call parameter names via `function_at` + one `scan_text` for argument cuts; root-unit functions with an
  inferred `borrow_source` -> `from p` before the body). `function_at` / `CalleeTarget` moved from
  `features_signature.cpp` to `server.hpp` (shared). `protocol.cpp` `inlay_hint_setting`; `server.cpp` capability
  `inlayHintProvider` + table row (`ParamShape::Range`) + `refreshSupport` read; `documents.cpp`
  `did_change_configuration` applies switches first. `bounds.hpp` `max_inlay_hints` = 5000.
- Editors: VS Code `crux.inlayHints.*` (package.json) -> initializationOptions `{crux:{inlayHints}}` +
  `synchronize.configurationSection = "crux"`; Zed `lsp.crux.settings` -> initialization options + workspace
  configuration as `{crux: settings}`.
- Tests (fast mode): golden hint list (all three kinds, receiver skip, same-name skip, nested calls) + range +
  invalid range; settings round-trip (package.json declares the keys; init nested, didChangeConfiguration flat +
  nested, unnamed switches kept).
### R3c.6 slice 1 code actions (D215, D253)
- `src/lsp/features_actions.cpp` (new): `code_actions` walks the document's own `source.diagnostics` in the
  range (client `context.diagnostics` ignored); E0310 finds the `Match` expr by diagnostic span (body walk),
  enum from `program.enumerations`; E0100 reads `current_workspace()` symbols; E0104 `resolve_at` -> Local
  declaration -> preceding `let`; E0111 parses the raw message (internal module name) -> unit decl span.
- `WorkspaceIndex::Symbol` + `module` (internal), `public_symbol`, `package_entry`; `WorkspacePackage::entry` /
  `Root::entry` keep the package's real entry (the plan enters at the synthetic one). `server.cpp` capability
  `codeActionProvider {codeActionKinds:[quickfix]}` + table row (`ParamShape::Range`).
- Tests (fast mode): `test_code_action_fills_match_arms` (statement + value), `_let_to_var`,
  `_imports_pub_symbol_and_makes_pub` (cross-package import, E0111 in another open file); each applied edit
  re-checks clean.
### R3c.6 slice 2 E0204 action, auto-import completion, call hierarchy (D254)
- `features_actions.cpp`: E0204 branch (function by diagnostic span = `Function::span`, borrowed params);
  `import_insertion` + `import_module_path` free helpers (declared in `server.hpp`) now shared with completion.
- `features_completion.cpp`: `auto_imports` lambda after `collect.take()`; `Candidate::import_line` /
  `import_at` -> `additionalTextEdits` in the document's text; imports from the current analysis, else the
  probe's when all end before the cursor. Cap `max_auto_import_items` (bounds.hpp).
- `features_hierarchy.cpp` (new): `prepare_call_hierarchy`, `call_hierarchy(params, incoming)`.
  `WorkspaceIndex::Symbol::extent` = whole fn decl (workspace.cpp `add`). `ParamShape::Item` (uri +
  selectionRange). Outgoing = scan of all index references for callable identities (O(refs) per request).
- Tests (fast mode): `test_code_action_from_name`, `test_completion_auto_imports_pub_symbols`,
  `test_call_hierarchy_incoming_and_outgoing` (alias call, import segment skipped, forged item, outgoing).

### R3c.7 slice 1 latency measurement + budget check (D255)
- Bug carry: `auto_imports` maps each whole-module import to its bound name (alias / last segment) ->
  `Candidate::insert` (`insertText` + `filterText`), no `additionalTextEdits`. Test
  `test_completion_auto_import_module_already_imported_is_qualified` (failed on old code).
- `scripts/lsp_bench.py`: R3c rows + `check_budgets` / `--check` / `--from`; `benchmarks/budgets.json` `lsp`.
- Measured (Windows Release, 100k, 30 samples, 10 edits, unleased wall, one run, 2026-11-20 ->
  `benchmarks/lsp/2026-11-20/windows-release-r3c7.json`), p95 ms vs D209: hover 0.21 / 15, definition
  0.23 / 15, signature 72.9 / 15 MISS, highlight 0.46 / 15, completion 156 (p50 77) / 40 MISS, edit
  diagnostics 28.6 / 60, tokens full 1.47 / 20, range 0.36 / 5, references 0.50 / 100, prepareRename 0.24 /
  100, inlay hints (whole doc) 0.55, cold first diagnostics 106 / 1500, workspace warm 2890 / 5000, RSS 505 /
  2048 MiB. R3b.6 run had completion 379.
- Hot spot (read, not profiled): every completion / signature probe (`Server::probe` -> `job_for(.., true)`)
  is a full analysis: probe jobs get no base (D241), and probe results are never `reusable`, so a probe
  cannot take `Document::base` without leaving the next edit a full analysis. The debt candidates (D246
  whole workspace rebuild, hints walk, tokens, hierarchy outgoing) all measured far under budget here.
- Slice 2: probe root recheck (own probe base slot or reusable probe results; differential edit+probe
  sequences in `test_lsp_incremental.py`), then the two unmeasured rows (import-set change, importing docs),
  paired leased Win + Linux run, `--check` all met.

### R3c.7 slice 2 probe root recheck (D256, D257)
- `Document::probe_base` (`src/lsp/documents.hpp`): latest reusable probe analysis; `job_for(.., true)` offers
  it when `use_count() == 1` (no request holds it); `Server::probe` installs a reusable result (ticket past
  `disk_event_ticket`) or drops a consumed / broken slot. Reset with `base` (disk events, `forget_bases`,
  `refuse`). `analyze_once`: probes record origins, `reusable` no longer excludes probes, `index.probing` set
  before the recheck. Edit base + installed analysis never feed a probe -> next edit still rechecks.
- Completion (`features_completion.cpp` probe loop): an earlier miss is released (weak_ptr) before the next
  probe text so it can be rechecked; restored only if not consumed (and not a committed-then-rejected base).
- `crux/stats`: `probe_rechecks`, `probe_fallbacks` (bench: 34 of 37 probes rechecked; 1 `module name`).
- Tests: `test_completion_probe_rechecks_match_fresh_probes` (7 chained completions == fresh full probes,
  >= 6 rechecks); `test_signature_help` asserts rechecks grew. completion/signature suite 13/13.
- Measured (Win Release 100k, 30 samples, 10 edits, unleased (lease held by Linux bench, CPU ~60%), paired
  base/new/base/new x2, `C:\repos\tmp\r3c7b` scratch), p95 ms: completion base 157 / 158 / 158 / 161 -> new
  105 / 103 / 95 / 94 (p50 77 -> 28), signature 71 / 71 / 71 / 74 -> 26 / 27 / 26 / 27. Edit diagnostics
  and RSS unchanged (28 ms, 505 MiB). D209 40 / 15 still MISS -> D257.
- Cause of the rest: one root recheck of the ~500-line active unit costs ~27 ms (= edit diagnostics p95);
  completion p95 = first probe after open (full, ~95 ms) + two-text probes (in place miss -> closed: 2
  rechecks ~55 ms). Below needs a sub-root recheck (function-body-only) or a lighter probe (no borrow check).
- Bound map: symbol imports (`import m::f;`) no longer enter `bound` (only module imports qualify).
### C bench 3 D209 rows (D338)
- `lsp_bench.py`: rows `import_set_change`, `importing_docs_refresh`, `semantic_tokens_full_2k` / `_range_2k`;
  workspace warm one sample per start + the run. Smoke (`tests/test_lsp_bench.py`) checks counts, 0 < sample
  < 60 s, p50 <= p95 <= max, exact analysis count. Cap test `test_semantic_tokens_cut_at_the_cap` (200000).
- Measured (Win Release 100k, 30 samples, 10 edits, 3 starts, leased, one run, 2026-11-21 ->
  `benchmarks/lsp/2026-11-21/windows-release-c-bench-3.json`), p95 ms vs D209: import-set change 309 (p50
  153) / 500, importing docs refreshed 621 (p50 310) / 1000, tokens 2k full 5.6 / 20, range 0.98 / 5,
  workspace warm 3001 (3 + 1 samples) / 5000. `--check`: 1 miss = completion 74.9 / 40 (D257, known).
  Refresh = active-doc recheck + whole workspace rebuild (D246) behind it; std case 231 ms.
- Linux: no current Linux Release build in WSL (only an old Debug) -> paired Win + Linux run stays debt.
- C bench 4 pair (closes that debt): Win Release (build.ps1) + Linux Release (WSL ext4 clone, build-linux.sh,
  clang), same 100k + std, 30 samples, 10 edits, 3 starts, leased back to back, 2026-11-21 ->
  `benchmarks/lsp/2026-11-21/{windows,linux}-release-c-bench-4.json`. p95 ms Win / Linux vs D209: import-set
  change 153 / 130 (500), importing docs refreshed 315 / 293 (1000), tokens 2k full 5.2 / 3.4 (20), range
  0.82 / 0.50 (5), edit diagnostics 29.6 / 13.2 (60), workspace warm 2878 / 1660 (5000), cold first 104 / 71,
  rss 505 / 481 MiB. `--check` both: 1 miss = completion 76.5 / 58.9 vs 40 (D257, C bench 5). Win import-set
  p95 309 (C bench 3) -> 153 here: one run each, host noise; both well under 500.
- C bench 4 bench fixes: `republished()` waits <= 60 s (REPUBLISH_S) for the importer republish the refresh
  row depends on and names that dependency on failure (was a bare 600 s hang); odd `--edits` removes the
  spare import after import_set_change.
### C bench 5 completion tail (D257, D339)
- Measure: 100k samples (Win Release, C bench 4 build) = [73, 82, then 3-9 ms]: p95 at 30 samples = the 2nd
  largest, so the miss was the first two requests, not scoring / sorting / docs / JSON (p50 4.6 ms).
  `crux/stats`: 37 probes, 34 rechecks, 1 fallback `module name`. Bench position 1 = `module unit75|;`:
  the probe renames the root module -> no recheck possible, full analyses (in place miss + retries) for an
  answer of keywords only; its result became the probe base, so position 2's probe refused it ("module
  name") and ran full too. No profiler needed: counters + per-sample timings name it.
- Fix (D339, `module_name_slot` in `features_completion.cpp`): cursor in the module declaration's name +
  current analysis -> no probe, answer from that analysis (same 7 keywords). Results on the 30 bench
  positions of 100k + std byte-identical before / after (completion JSON diffed, `C:\repos\tmp\c5`).
  Test `test_completion_at_the_module_name_runs_no_probe` (fails on the old binary: 1 probe).
- A/B (100k + std, 30 samples, 10 edits, 3 starts, host lease, base/new/base/new per OS, Win then Linux,
  2026-11-21; base = main aaa0d2b; -> `benchmarks/lsp/2026-11-21/{windows,linux}-release-c-bench-5.json` =
  new run 1), 100k completion p95 ms base -> new: Win 78.4 / 94.4 -> 9.7 / 13.9, Linux 63.5 / 57.6 -> 6.9 /
  7.7 (budget 40: met both, `--check` all met on every new run, 1 miss on every base run). Probes 37 -> 36,
  fallbacks 1 -> 0. Signature / edit / RSS unchanged within noise (Win host busy: base 2 edit p95 97 ms).
- Left: the first completion after open still runs one full probe (no probe base yet) = the row's max (Win
  82-118, Linux 66-71 ms), outside p95 at 30 samples. Plan: idle prewarm of the active doc's probe base
  (cancellable background probe job) -> debt line `C bench 5: first completion after open`.
### C bench 6 prewarm + carry (D340, D341)
- Carry (D340): `module_name_slot` = file's first token `module` (blanks / comments before); a body or
  later `module` line probes (test `test_completion_module_line_that_is_not_the_declaration_probes`, fails on
  old: 0 probes). `emphasis_marks` pairs mixed runs (closer keeps pairing, strong first, rule of 3); cases in
  `tests/doc_comment.cpp` plain_text.
- Prewarm (D341): `Server::submit_prewarm` (documents.cpp) from `run()` idle after `next_stale`, before the
  workspace index; installed in `collect()` (`flight->prewarm`). Stats `prewarms` / `_kept` / `_cancelled`.
  Test `test_completion_prewarm_makes_the_first_probe_a_recheck`: answers identical to prewarm off, every
  probe a recheck, a hover during the prewarm answers at once. First cut lacked the D272 disk view on the
  installed base -> first recheck revalidated disk (Win sample 2: 24-71 ms); fixed before measuring.
- A/B (100k, 30 samples, 10 edits, 3 starts, host lease, same Release binary, base = `--no-prewarm`,
  base/new/base/new, Win then Linux, 2026-11-21 -> `benchmarks/lsp/2026-11-21/{windows,linux}-release-
  c-bench-6.json` = new run 1): completion max ms base -> new: Win 78.2 / 76.2 -> 8.8 / 8.5, Linux 68.5 /
  64.5 -> 10.7 / 11.9 (< 40 both); p95 Win 8.2 / 8.7 -> 6.0 / 6.2, Linux 9.7 / 5.2 -> 6.2 / 6.3. Probe
  rechecks 34 -> 35 of 36. `--check` all met every run. Other rows within noise (edit p95 Win 29 / 29 vs
  29 / 30). Peak RSS Win 505 -> 550, Linux 486 -> 532 MiB (the prewarmed program).
- Cap test (debt `C bench 3: cap test`): shown failing with the cap removed (temp patch `false &&` at
  features_tokens.cpp cap check: 1067500 != 1000000), not committed. Test time not cut (left in debt).
- `same_spellings` leaf fast path (checker.cpp): leaf pair (no element / error) compares fields, no set;
  micro-measure (clang -O2 Win, 5M calls x 3) 47.5 -> 6.3 ns / leaf call.
### C bench 7 prewarm carry + cap test + explain hover (D342-D344)
- Close (D342): `did_close` picks the max `active_tick` open doc. Test
  `test_completion_prewarm_moves_to_the_last_active_document_on_close` (old: never prewarmed after close).
- Backoff (D342): `make_room` own-doc prewarm -> await; other doc -> cancel + `prewarm_after`;
  `submit_prewarm(now, deadline)` waits it out via the run-loop deadline. Test
  `test_completion_prewarm_backs_off_under_requests_for_another_document`: 12 back-to-back library
  completions while main.cx prewarms -> old 15 prewarms (12 cancelled), new <= 4, main.cx kept after.
- Cap test: `crux.semanticTokenCap: 2000` (D343) + 14-fn doc -> < 0.3 s Debug (was ~10 s, 1 MiB doc).
- Hover (D344): `Analysis::explained_spans` (IntervalIndex), built on first hover. Measure
  (`hover_bench`: 900 one-error fns, 300 hovers, Debug Win, round trip median / p95 us): last
  diagnostic 1767 / 1865 -> 501 / 675; no diagnostic 1685 / 1805 -> 384 / 454. Manual dir lookup was
  already cached per directory (never invalidated -> debt).
### C bench 8 carry + probe tests (D345)
- Real cap: `semantic_cap_case` backs the fast 2000 test and `test_semantic_tokens_cut_at_the_real_cap`
  (700 fns, 200000 tokens), ctest `lsp-semantic-cap` (label slow, CRUX_SLOW_TESTS, ~25 s Debug).
- D345: `submit_prewarm(..., backed_off)`; the run loop skips a due workspace build while backed off
  (`crux/stats` `workspace_holds`); `make_room` cancelling a background workspace build sets
  `workspace_ready_at = now + workspace_backoff`. Test
  `test_completion_prewarm_backoff_holds_the_workspace_build` (workspace held 1.5 s by
  ANALYSIS_STALL, 12 completions on another doc with 40 ms gaps): old 5-7 cancelled builds, new <= 2.
- Tidy (documents, workspace, features_workspace, features_rename, server .cpp): 0 findings.
- Probe tests: `test_completion_probe_double_miss_keeps_the_first_result` (`foo(`: 2 probes, 0 hits,
  module scope, next probe rechecks), `test_completion_probe_before_a_disk_event_is_never_a_trusted_base`.
- Not done (time box): rename builtin-name refusal + `changes` fallback, rename cap / outside-folder
  tests, E0311 / E0006 quick fixes -> C bench 8 slice 2.
- Slice 2 (C bench 8b, D346): `workspace_changed` keeps the later of backoff / debounce (test
  `test_workspace_change_never_shortens_the_build_backoff`: cancelled builds old 8, new 4 per 16
  requests with 8 watched-file saves). Semantic cap test reads `max_semantic_tokens` from bounds.hpp
  (`bound()` helper). Rename: builtin newName refused, `changes` fallback, outside-folder use site
  refused (decl open in a dependency, use in its unopened entry), cap 100001 sites refused (ctest
  `lsp-rename-cap`, slow, ~8 s Debug). Code actions: E0311 remove arm, E0006 close comment (code
  actions now run without a program: syntax errors).
### C batch 19 workspace rebuild measure (D376)
- `scripts/lsp_rebuild_bench.py --crux <Release crux.exe> [--sizes 50,200,1000] [--edits N]`: gen_project
  (`--modules N --lines 50N --packages N/50`, seed 1), mid-DAG active doc, references at its first
  `pub fn` (needs the index; a local answers from the doc alone). Rows per edit: didChange -> references,
  didChange -> whole-doc inlayHint, -> `workspace_fresh`, then references on the fresh index.
- Release crux.exe (build-release, 2026-11-20), Windows, shared host (~50 % CPU busy, unleased: shape, not
  a gate). p50 / p95 ms:

  | modules | index warm | change -> references | change -> hints | change -> fresh | refs warm |
  | --- | --- | --- | --- | --- | --- |
  | 51 (10 edits) | 528 | 377 / 451 | 24 / 29 | 537 / 638 | 0.6 / 1.1 |
  | 204 (10 edits) | 3949 | 1478 / 4146 | 25 / 66 | 1659 / 4089 | 0.5 / 0.9 |
  | 1020 (2 edits) | 25973 | 24808 / 26015 | 17 / 18 | 25035 / 25588 | 0.4 / 0.4 |

- Read: hints never wait (own analysis). References after any edit wait one whole rebuild (D246): over
  D209's 100 ms at every size; 5x modules -> ~17x time (superlinear; cause not profiled, suspect: each of the 20
  programs rechecks its dependency packages). 1000 modules also miss the 5 s index-warm row (D209 case = 100k = ~200 modules: met).
- Per-file reuse (not built, time box) design: keep the last WorkspaceIndex + per-program file stamps;
  a change marks only the program owning the file and its reverse dependents; unchanged programs keep
  their entries; within a dirty program a body-only edit (signature hash unchanged) re-collects that
  file's sites only. Cheaper first step (D376 alt): references serve the last index for every file but
  the changed doc and take the changed doc's sites from its own fresh analysis (no wait) when the edit
  left its public signatures unchanged. Check: this bench, change -> references p95 <= 100 ms at 200.
### R3c.8 phase end (D258)
- `tests/fuzz/fuzz_lsp.cpp`: one input = one `Server` session over a scratch package (`<temp>/crux-fuzz-lsp`,
  `crux.toml` + `src/main.cx` + `src/util.cx`, `src/extra.cx` overlay-only). The harness frames `initialize`
  (testing, snippets, watcher + inlay refresh support) + `initialized`, then the input, then `shutdown` + `exit`.
  First byte even = raw framed stream (cut by `take_frames`, the framer `read_messages` now calls); odd = decoded
  ops (32 opcodes: open / change / close / save, every request type incl. forged callHierarchy items + code-action
  diagnostics, cancel, watched files, configuration, folder add / remove, `crux/stats`), <= 64 per input.
  `TransportHooks` (transport.hpp) = output / log / internal-error seam; an internal-error response or a worker
  exception aborts. Seeds `tests/fuzz/lsp/` (42, `tests/fuzz/lsp_seeds.py`); ctest `fuzz-replay-lsp` (fast).
  `crux_tool` static lib = the crux sources minus `project_main.cpp` (shared by `crux` and the harness).
- Run: Linux x64 WSL, clang 23, ASan + UBSan (`CRUX_FUZZ=ON`, Release), 15 min, 98959 sessions, 0 crashes / leaks / internal errors, cov 14788, corpus 42 -> 3373 (generated corpus not committed; seeds only).
  Windows libFuzzer (clang 23 `clang_rt.fuzzer`, static CRT) aborts on any C++ exception thrown on the main
  thread (also `crux-fuzz-parser` on `fn (`), so `CRUX_FUZZ` stays Linux-only; the Windows run is the replay.
- Security review 2: request schemas + caps for every R3c method (bounds table, LSP.md); client `diagnostics` /
  `data` / `previousResultId` re-derived; rename + E0111 edits via `editable` (open docs or under a folder,
  prefix-safe); scan skips links + junctions (new test `test_workspace_scan_never_follows_links_out_of_the_folder`)
  and hidden dirs; no count / size cap (D258). No hole found needing a code fix.
- Bumps: 0.3.18, VS Code + Zed extensions 0.3.0 (lockfiles). Docs: LSP.md (rows, caps, "Security review 2",
  limitations, status), editors/README, IMPLEMENTATION.
