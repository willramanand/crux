# Docs consolidation (ROADMAP `## D Docs consolidation`)

## Problem
~70 Markdown files + 9 JSON contracts grew per phase: one base spec + 11 addenda / amendments / agent updates
(reader must merge by hand, precedence implicit), finished plans next to live designs, two handoff notes
(`HANDOFF.md` 2026-11-16 vs `STATE.md`), stale index (`docs/README.md` still described the Cairn handoff).
Goal: one authority spec, lean live docs, superseded text in `docs/archive/` (git mv, never deleted).

## Approach
- D1 inventory (below) + `docs/README.md` index + `scripts/check_doc_links.py` (ctest `doc-links`, fast label).
- D2 archive superseded files; readers (tests / scripts / manifests) repointed in the same commit.
- D3 fold spec + addenda into one spec (slices below). D4 condense done-phase design docs. D5 active docs at
  their phase ends.
- Link checker: relative `[..](..)` links + backticked `docs/...` paths, every .md outside `docs/archive/`.
  ROADMAP backticked paths skipped (names future design docs, D380). ~0.1 s.

## Inventory (2026-11-21, lines = file lines)
Class: **live** = current reference / process; **active** = design doc of a running phase (D5);
**done** = phase finished, D4 condense; **spec** = spec layer, D3 folds; **arch** = archived in D2.

| File | Lines | Class | Read / linked by |
| --- | --- | --- | --- |
| `README.md` (root) | 115 | live | entry point |
| `ROADMAP.md`, `STATE.md` | -, 40 | live | workflows (`crux-step.js` STATE), all agents |
| `docs/archive/HANDOFF.md` (was root) | 123 | arch | STATE supersedes it |
| `docs/README.md` | ~45 | live | index (new in D1) |
| `docs/archive/spec/Crux_Language_Spec_v0.md` | 840 | arch (D3.7) | manifests (pinned), ROADMAP, many docs |
| `docs/archive/spec/Cairn_C_Interop_Addendum.md` | 277 | arch (D3.7) | ext manifest (pinned), grammar.js comment |
| `docs/archive/spec/Cairn_Syntax_Addendum.md` | 197 | arch (D3.7) | ext manifest (pinned) |
| `docs/Crux_Language_Spec.md` (D3) | ~1950 | spec (authority) | docs index, manifests (pinned), ROADMAP |
| `docs/archive/spec/Crux_Module_Syntax_Agent_Update.md` | 109 | arch (D3.1) | ext manifest `normative_order` (pinned) |
| `docs/archive/spec/Crux_Ownership_Refinements.md` | 39 | arch (D3.1) | ext manifest `user_amendments.record` |
| `docs/archive/spec/Crux_Editor_Tooling_Requirements.md` | 51 | arch (D3.1) | same |
| `docs/archive/spec/Crux_Std_Imports_Amendment.md` | 54 | arch (D3.1) | same |
| `docs/archive/spec/Crux_Target_Platform_Requirements.md` | 75 | arch (D3.1) | same |
| `docs/archive/spec/Crux_Arrays_Text_Amendment.md` | 70 | arch (D3.1) | same, R1c / R4 docs |
| `docs/archive/spec/Crux_Systems_Hardware_Amendment.md` | 730 | arch (D3.7) | ROADMAP H phases, r4-foundations, variadics |
| `docs/archive/spec/Crux_Rename_Update.md` | 66 | arch (D3.7) | ext manifest (pinned), `rename_to_crux.py`, test_project |
| `docs/archive/spec/Crux_Rename_and_Toolchain_Update.md` | 98 | arch (D3.7) | ext manifest (pinned) |
| `docs/IMPLEMENTATION.md`, `PERFORMANCE.md` | 218, 402 | live | perf_gate.py, benchmark_builds.py, many docs |
| `docs/LSP.md`, `TOOLCHAIN.md`, `TARGETS.md` | 147, 78, 44 | live | src/lsp, src/project.hpp, CMake comments |
| `docs/FORMATTING.md`, `STANDARD_LIBRARY.md` | 46, 47 | live | README |
| `docs/hardening-debt.md`, `friction-log.md`, `editor-feedback.md` | 297, 29, 10 | live (logs) | brief, crux-step.js |
| `docs/agents/brief.md` | 78 | live | every brief, crux-step.js |
| `docs/manual/*.md` (14) | 69-159 | live | ctest `manual-doctest`, build_manual.py |
| `docs/audits/*.md` (5) | 25-54 | live (records) | ROADMAP, tests/test_compiler.py comments |
| `docs/*.json` (cases, schema, example, 2 manifests) | - | live data | tests/test_compiler.py, first_diag_parity.py |
| `docs/validation/*.json` (22), `docs/benchmarks/*.json` (4) | - | live records | IMPLEMENTATION / PERFORMANCE |
| arch: `borrow-sparse` `r4-foundations` `generics-borrowing` | 1021, 480, 295 | active | src/borrow*, tests, CMake |
| arch: `debug-sanitizers` `editor-r3d` `editor-tooling-r3` | 537, 280, 1030 | active | src/lsp, runtime/debug, tests |
| arch: `gate-speed-t1` `core-ergonomics` `crux-doc` `manual` | 476, 94, 382, 126 | active | gates.ps1, src/doc, CMake |
| arch: `string-format` `variadics` `std-standards` | 110, 66, 92 | live (lang / std design) | ROADMAP, core-ergonomics |
| arch: `fast-builds` | 868 | done (P1) + live (P2 plan) | CMake, perf_gate.py, budgets.json |
| arch: `fast-builds-p1b-capi-audit` | 46 | done, kept (D381) | src/codegen/llvm_sink.hpp, sink_check.hpp |
| arch: `aggregate-memory` `arrays-slices` `r1c-array-view` | 271, 74, 311 | done | tests/test_compiler.py, R docs |
| arch: `borrow-stopgap` `int128` `typed-ir-builder` | 139, 131, 310 | done | src/borrowing.cpp, src/crux.hpp, builder.hpp |
| `docs/archive/original/` (spec, schema, README, agent prompt) | - | arch | manifests `original_path` / names |
| `docs/archive/` stub spec, 3 `*_Agent_Update.md`, p1b / p1c plans | - | arch | manifests, scripts comments |

## D2 archive (done)
Moved: old `original/` dir + old `docs/README.md` + `Cairn_Code_Agent_Prompt.md` -> `docs/archive/original/` (the
2026-11-16 handoff package); `Cairn_Language_Spec_v0.md` stub, `Cairn_C_Interop_Agent_Update.md`,
`Cairn_Performance_Agent_Update.md`, `Crux_Package_Management_Agent_Update.md`, `fast-builds-p1b-plan.md`,
`fast-builds-p1c-plan.md`, `HANDOFF.md` -> `docs/archive/`. `test_package_integrity` resolves manifest names
under `docs/`, so names / `original_path` now point into `archive/` (hashes unchanged). Kept: D379, D381.

## D3 spec fold plan
Target: `Crux_Language_Spec.md` in docs/ (one file, sections 1-22 kept, numbering stable so `§n` refs survive).
Precedence: later approved text wins (order = ext manifest `normative_order`, then Systems Hardware 2026-11-19);
conflict that is not a pure later-wins -> D-call (User review), spec text keeps the later rule meanwhile.
Already folded (manifest `approved_amendments.sections`): Module Syntax, Ownership Refinements, Editor Tooling,
Std Imports, Target Platform, Arrays Text (records only) -> D3 verifies each rule present, then archives record.

| Source | Changes spec sections | Status |
| --- | --- | --- |
| `Cairn_C_Interop_Addendum.md` | §14 (+ §19 diag, §20 extern grammar) | done D3.3 (D392), archived D3.7 |
| `Cairn_Syntax_Addendum.md` | §11 interfaces (replaces impl syntax), §5-6 transfers, §13 inline | done D3.2 (D390-D391), archived D3.7 |
| `Crux_Module_Syntax_Agent_Update.md` | §4 qualification, §6 visibility, §20 `pub` grammar | done D3.1, archived |
| `Crux_Ownership_Refinements.md` | §6 returned borrows, last use, §7 borrowed patterns | done D3.1, archived |
| `Crux_Editor_Tooling_Requirements.md` | §2 editor milestone, §18 formatter, §19 editor services | done D3.1, archived |
| `Crux_Std_Imports_Amendment.md` | §4 imports, §10, §16 std root, §19 | done D3.1, archived |
| `Crux_Target_Platform_Requirements.md` | §13 target annotations, §16 platform API, §19, §20 | done D3.1, archived |
| `Crux_Arrays_Text_Amendment.md` | §5 aliases, §10 arrays / views / text, stack exhaustion | done D3.1 (folded), archived |
| `Crux_Systems_Hardware_Amendment.md` | §1-2, 4, 5, 6, 8, 11, 12, 13, 14, 15, 16 + CI §1-3, 6, 10 + TARGETS | §0-4 done D3.4 (D393); §5-8 done D3.5 (D394); §9-10 + Calls done D3.6 (D395), archived D3.7 |
| `Crux_Rename_Update.md`, `..._and_Toolchain_Update.md` | names only (already applied) | linked D3.7 (§17 / §18), archived |

Slices (< 1 h each, each = one commit, spec builds as one file from slice 1):
1. Copy base spec -> `Crux_Language_Spec.md`; write `scripts/spec_rules.py` (rule map: every heading, numbered
   rule, E-code, `must` / `never` sentence -> id `§n.k`); record map of base + every addendum to
   `archive/spec/rule-map-before.json`. Verify folded six (rule map hits); archive their records.
2. Fold Syntax Addendum (§11, §5-6, §13). 3. Fold C Interop Addendum (§14, new §14.x subsections, §20).
4-6. Fold Systems Hardware §0-4, §5-8, §9-10 + Calls (SH1-SH36 stay as an appendix table).
7. Repoint: manifests (new pin, originals list -> `archive/spec/`), ROADMAP, STATE header, IMPLEMENTATION,
   docs links; `git mv` all sources -> `archive/spec/`; old `Crux_Language_Spec_v0.md` -> archive.
   Line refs: many docs cite the spec by line (`spec l.<N>`, `<v0 spec>.md:<N>`,
   `<Systems Hardware>.md:<N>`) -> slice 7 converts every line ref to a `§n.k` ref (or `§n`
   + heading) before archiving the sources. Count at D3.1 (2026-11-21, grep `spec l.N` + `<spec source>.md:N`
   outside archive/build): 55 refs in 11 files (r4-foundations 22, Systems Hardware 21, generics-borrowing 4,
   1 each: tests/test_compiler.py, src/borrowing.cpp, variadics, manual, debug-sanitizers, crux-doc,
   IMPLEMENTATION, STATE). src/ + tests/ refs need the owning lane (lane C = docs + scripts only).
Check per slice: `spec_rules.py --diff rule-map-before.json` -> every source rule id mapped to a spec location
or listed as superseded (with the winning rule); 0 unmapped. Plus `doc-links`, `manual-doctest`, conformance
`test_package_integrity` (pins re-recorded with reason in commit).

## D4 condense (done-phase design docs)
Each -> Problem, Decisions (Calls kept verbatim with D-ids), short notes, pointer to archive copy of full text:
`fast-builds.md` (P1 parts; P2 plan stays), `aggregate-memory.md`, `arrays-slices.md`, `r1c-array-view.md`,
`borrow-stopgap.md` (after sp8 retires it), `int128.md`, `typed-ir-builder.md`, `fast-builds-p1b-capi-audit.md`.
Full text first `git mv`'d to `archive/design/`, condensed copy written fresh at the old path (code
comments keep resolving). `IMPLEMENTATION.md` / `PERFORMANCE.md`: drop per-step history older than P1c.

## D5 leave until phase end
`borrow-sparse.md` (R4a+ sp8), `r4-foundations.md` (R4), `generics-borrowing.md` (R4c), `debug-sanitizers.md`
(H1), `editor-r3d.md` + `editor-tooling-r3.md` (R3), `gate-speed-t1.md` (T1), `core-ergonomics.md`,
`crux-doc.md` + `manual.md` (M sign-off). Condense like D4 at each phase end.

## Calls
- D378: archive layout = flat `docs/archive/` + `docs/archive/original/` for the 2026-11-16 handoff package;
  manifests repointed (names / `original_path`) instead of leaving pinned files in place.
- D379: `Crux_Module_Syntax_Agent_Update.md` stays live despite `*_Agent_Update` name (in `normative_order` =
  spec layer -> D3); both rename updates stay to D3 (pinned, `rename_to_crux.py` excludes `Crux_Rename_Update.md`).
- D380: link checker skips ROADMAP backticked paths (future design docs named before they exist) and
  `docs/archive/`; real `[..](..)` links in ROADMAP still checked.
- D381: `fast-builds-p1b-capi-audit.md` stays (src/codegen comments name it; lane C does not touch src/codegen).
- D382: `Crux_Rename_Update.md` pin re-recorded for its one path fix (`original/` -> `archive/original/`).
- D383: `string-format.md`, `variadics.md`, `core-ergonomics.md` stay design docs; D3 spec gets their rules only
  once implemented (spec states shipped language), pointer line until then.
- D384: STATE.md "Current" lines name `fast-builds-p1b/p1c-plan.md` by bare name (now `docs/archive/`); left
  (brief: edit NEXT C only), next STATE rewrite drops them.
- D385: rule hit = text match (>= 75 % of a source rule's content words + all its code spans inside one spec
  rule or subsection; E/P codes verbatim) or an entry in `docs/archive/spec/rule-links.json` (`§n.k <spec text
  prefix>: why`, prefix validated, k informational because ids shift as slices fold). Titles, paraphrased rules
  and the records' validation / work checklists (-> §21) are linked, not re-folded.
- D386: rule kinds = headings, numbered list items, E/P/W codes, `must` / `never` sentences (plan list); plain
  bullets without `must` / `never` are not rules, so slice 1 folded the Arrays Text record whole (its views /
  bytes bullets had no other way to be checked).
- D387: Arrays Text placement: §5 float-to-int `as` bullet + `### Transparent type aliases`; §4 `pub` interface
  bullet (visibility lives in §4, not §6); §7 divergent loops; §8 stack exhaustion `P0007`; §10 new
  `### Array repeat literal and lengths`, `### Views`, `### Bytes to text and text-type imports`. No conflict
  with base text (base §10 "or explicitly requests lossy replacement" = later staged by the record, kept both).
- D388: five records' gaps folded verbatim (later wins, no conflict): §4 temporary compatibility, §14 module
  punctuation vs C names, §16 global/native storage not weakened, §19 LSP positions (non-ASCII / non-BMP /
  CRLF, extensions never guess offsets). `docs/validation/*.json` `source_provenance` keys left as bare names
  (historical evidence hashes, not paths).
- D389: STATE.md header line repointed (spec gaps -> `Crux_Language_Spec.md`) besides NEXT C: the old path
  would fail `doc-links`.
- D390: interface conformance source form = `impl I for T { ... }` (spec keeps it), not the addendum 0.3
  (2026-11-16) `struct Sprite: Drawable` + module-scope `fn Sprite.draw(...)`. Not a pure later-wins: the
  2026-11-17 rename update restates the addendum form, but the later 2026-11-18 spec text (3e09c20: associated
  types "An `impl` defines each", coherence "`impl I for T` in the module defining I or T", operators
  `impl Mul<f32> for Vec3`) and the R4 plan c2 (`r4-foundations.md`, D118) build on `impl`. Interfaces are not
  implemented yet (parser keywords only), so flipping costs spec text + R4 plan edits. Every syntax-independent
  addendum rule folded into §11 `### Interface conformance` (verification, exact signatures, visibility,
  same-name rejection, no inheritance, borrow-preserving interface refs, no hidden fields / layout change);
  the addendum's struct grammar + E0701 legacy-impl rejection are linked as superseded. User review.
  Superseded (user 2026-11-22, IS1): conformance = `struct T impl I` list / `T impl I;` statement + module-scope `fn T.m`; `impl I for T` block = E0701 (docs/architecture/interface-syntax-revert.md D700-D709).
- D391: addendum interface codes E0701-E0708 collide with the shipped doc-check block (`E0700`-`E0707`,
  `W07xx`, crux-doc.md D307+). Spec lists the eight meanings with the old numbers marked reassigned; real codes
  are picked when interfaces land (R4 c2, next to its planned E0404). User review.
  Superseded (user 2026-11-22, IS1): codes = E0701 legacy impl block + E0412-E0418 (E0411 retired), D706 in docs/architecture/interface-syntax-revert.md.
- D392: C Interop addendum folded whole into §14 as `###` subsections after the base text (Supported C surface,
  function declarations, foreign storage, header-only constants, scalars / aliases / qualifiers, enums, structs /
  unions / incomplete types, pointer + callback contracts, header binding, macros, headers + ABI manifests, C
  interop diagnostics incl. the E0601-E0612 table + references); §19 gets a one-line code-block pointer, §20 gets
  representative C item productions (`type_alias`, `c_storage`, `c_enum`, `c_union`, `c_opaque`, `raw_pointee`,
  named fn-pointer params). Rules the later Systems Hardware amendment changes (packed / bitfields §6, C atomics
  §7 rule 3, variadics §8.2 E0870 / E0871, named ABIs + `@link::name` §2, `std::dylib` §8.3, `_Float16` §5,
  volatile §3) keep the addendum text plus a **Pending (Systems Hardware §n)** marker; slices 4-6 replace them
  (pure later-wins, no conflict). Crux names: `public` -> `pub`, `.crn` -> `.cx`, `cairn bind-c` -> `crux
  bind-c`, `cairn_*` / `CAIRN_*` example symbols -> `crux_*`. User review.
- D393: Systems Hardware §0-4 placement (D3.4): tenet tags -> §1 `### Systems tenet tags` (tags `[Tn]` kept
  on folded rules); `never` -> §7 after divergent loops; built-in annotations + static assertions -> §13
  (before Future design); §2 codegen control + §3 raw memory -> §15 subsections; §1 freestanding -> §16; §4
  debug info + sanitizers -> §17. Text moved by script, line refs (`spec l.N`, `CI:N`, Arrays amendment) ->
  section refs; "Problem:" paragraphs dropped (linked). Later-wins edits, no conflict: §6 global allocator =
  `@runtime::allocate`/`deallocate` hooks in the root package (manifest declaration dropped), E0814; §8 panic
  hook -> `@runtime::panic`, E0811; §13 other annotations E0901; §14 configuration-only conventions rule
  amended (source directives allowed, conflict E0803), §2 + §3 volatile Pending markers replaced; §19 E08xx
  area; §20 `declaration` + `directive` + `static_assert` + `abi` productions. User review.
- D394: Systems Hardware §5-8 placement (D3.5): §5 numeric / SIMD -> §5 `### SIMD and numeric hardware` (+ `f16`
  / `bf16` / `Simd` type-table rows, bitwise operator rows in the §11 Operators table); §7 atomics -> §12
  `### Atomics, memory model and statics` after the Memory model gate (gate text kept, answered there; §12
  Staging: atomics / statics / `Share` land before threads; §4 `static` "concurrency milestone" -> lands with
  atomics); §6 layout -> §15 `### Layout control` after Raw memory; §8.1 -> §16 `### Build conditions` before
  Freestanding; §8.2 -> §14 `### C variadic imports` after C function declarations; §8.3-8.5 -> §14
  `### Dynamic libraries`, `### COM`, `### Objective-C` after C interop diagnostics. Every §14 **Pending** marker
  replaced in place (packed / bitfields, varargs E0870 / E0871, dylib, C atomics, `_Float16`; support table rows
  split); E0610 now TLS only. §20: `unsafe impl`, variadic `...` parameters, `target_pred` with `any` / `all` /
  `not` + new predicates. Pure later-wins, no conflict (base "lock-freedom queried, not promised" narrowed to
  lock-free only; base "packed access deferred" -> safe by-value packed field access). Fixture
  `c_interop_cases.json` bitfield / varargs / atomics cases now contradict the spec -> hardening-debt, not edited.
  User review.
- D395: Systems Hardware §9-10 + Calls placement (D3.6): §9 table verbatim -> §19 `### Systems and hardware
  diagnostics (E08xx)` after the area-code line (codes already cited at their rules); §10 bumps, security
  review points and H1-H9 mapping -> §18 `### Format bumps, security review points, roadmap mapping` before
  Migration (mapping rewritten from amendment § numbers to spec sections); SH1-SH36 -> `## Appendix A. Systems
  Hardware calls (approved)` after §22 (unnumbered, so §1-22 stay stable; table = id, call, rule location),
  line refs in SH6 / SH8 / SH12 reworded to section refs. §14 intro "sections 9-10 not yet" dropped. D3.5
  review carry in §20: `variant` gains `wraps type`, `static` gains `thread_local` (prose: deferred R8), plus
  `modifiers`, `generic_params` / bounds / defaults / const params, `fn(...)` and `Fn*` types, const generic
  args, and summary rules for `if let`, `match`, `discard`, `unsafe` blocks, `&raw`, `as`, closures (every
  form the spec names now has a production; `pattern` stays summarized). Pure later-wins, no conflict.
  User review.
- D396: the live spec is pinned (ext manifest `approved_amendments[0]` = `Crux_Language_Spec.md`, bytes +
  sha256), so every spec edit re-pins in the same commit (`python -I scripts/rename_to_crux.py
  --refresh-manifest`), else `test_package_integrity` fails. Alt: pin only the archived sources, leave the live spec
  unpinned.
- D397: manifest shape after the fold: `normative_order` = [`Crux_Language_Spec.md`]; new `folded_sources` lists
  the 12 archived sources in their old precedence order; archived v0 + Systems Hardware pinned as is in `files`;
  `docs/validation/*.json` keep their recorded v0 pin names (measurements). `design_manifest.json` unchanged (names
  the original package under `archive/original/`).
- D398: the 22 Rename-doc rules are linked (not superseded) to §17 tool split / §18 Tools, source names and
  commands / §18 Migration and staged acceptance: names already applied, process rules stated there.
- D399 (lead call, user review; supersedes D396's pin): the live spec `Crux_Language_Spec.md` is not hash-pinned
  (living document; content guarded by ctest `doc-spec-rules` + `doc-links`). Ext manifest entry carries
  `"live": true`, no bytes / sha256; `test_package_integrity` checks it exists and is in `normative_order`;
  `rename_to_crux.py --refresh-manifest` skips it. Archived records keep their pins.

## Implementation notes
- D3.2 (`d-3b-spec`): pure later-wins inside the fold (no D-call): addendum "one named interface per generic
  type parameter" -> §11 `+` bounds; "ban on user-returned borrowed references" -> §6 returned borrows
  (Ownership Refinements); "conformance in the type's defining module" + "scalar conformance not introduced"
  -> §11 coherence (I's or T's module, `impl Mul<Vec3> for f32`). `Cairn` -> `Crux` in folded text. §20
  grammar has no `impl` production yet (left for the R4 c2 step that implements it). Matcher: vacuous rules
  (no content words / code spans) report `needs-link`; codes match on identifier boundaries; links accept
  `superseded by §n.k PREFIX: why` (`--selftest`, ctest `doc-spec-rules-selftest`).
- D1/D2 branch `d-1-docs`. `test_package_integrity`: all 23 pinned paths resolve; the one mismatch
  (`Crux_Language_Spec_v0.md` edited after its pin, 9377456 and earlier) is pre-existing on main -> D3 slice 7
  re-pins (hardening-debt).
- D3.7 (`d-3g-spec`): fold sources `git mv` -> `archive/spec/` (v0, C interop, syntax, Systems Hardware, both
  rename docs); line refs converted by a scratch script (git blame the ref line -> cited source line at that
  commit -> best word-overlap line in the new spec -> `§n` + subsection); 33 `spec l.N`-form refs in 8 live docs,
  SH's own refs kept (archived). Correction (D4 carry): ~33 bare `(l.N)` / `l.N-M` / `§n l.N` refs (no `spec`
  prefix) were missed in generics-borrowing, r4-foundations, core-ergonomics, ROADMAP H4.0; D4 converted them
  (enclosing v0 `##` / `###` heading kept in the new spec -> `§n Heading`). ctest `doc-spec-rules` checks all sources (609 rules, 67 linked, 0 unmapped). `.gitattributes`
  `-text` list repointed to the real pinned paths (stale since D2). src/tests comment refs -> hardening-debt D3.7.
- D4 (`d-4-condense`): `git mv` full text -> `archive/design/` (fast-builds, aggregate-memory, arrays-slices,
  r1c-array-view, typed-ir-builder, fast-builds-p1b-capi-audit), condensed copy rebuilt from archive line ranges
  by a scratch script (header + verbatim Problem / Calls / cited rules). fast-builds keeps Budgets (read by
  `test_bench_units`), Measure + gate, Runtime + link, P2 approach + steps 17-22, security points, Calls, Step 1b / 1c /
  borrow-scaling notes (cited by `src/stack.*`, audits, borrow-stopgap). IMPLEMENTATION / PERFORMANCE: Backprop / V
  entries, checkpoint runs, early measurements, 0.3.0-P1b sections -> `archive/history/<NAME>-pre-p1c.md`. Lines:
  2969 -> 987 live (fast-builds 943 -> 285, aggregate-memory 315 -> 100, arrays-slices 89 -> 40, r1c-array-view
  358 -> 51, typed-ir-builder 350 -> 112, capi-audit 53 -> 27, IMPLEMENTATION 352 -> 176, PERFORMANCE 509 -> 196).
  Code / test comments citing per-step notes (`aggregate-memory.md step 3`, `fast-builds.md step 6 notes`, CMake
  `step 1`) resolve via the condensed header's archive pointer. int128 + borrow-stopgap untouched (R1d / sp8).
