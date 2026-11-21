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
| `docs/Crux_Language_Spec_v0.md` | 840 | spec (base) | manifests (pinned), ROADMAP, many docs |
| `docs/Cairn_C_Interop_Addendum.md` | 277 | spec | ext manifest (pinned), grammar.js comment |
| `docs/Cairn_Syntax_Addendum.md` | 197 | spec | ext manifest (pinned) |
| `docs/Crux_Module_Syntax_Agent_Update.md` | 109 | spec | ext manifest `normative_order` (pinned) |
| `docs/Crux_Ownership_Refinements.md` | 39 | spec record | ext manifest `user_amendments.record` |
| `docs/Crux_Editor_Tooling_Requirements.md` | 51 | spec record | same |
| `docs/Crux_Std_Imports_Amendment.md` | 54 | spec record | same |
| `docs/Crux_Target_Platform_Requirements.md` | 75 | spec record | same |
| `docs/Crux_Arrays_Text_Amendment.md` | 70 | spec record | same, STATE header, R1c / R4 docs |
| `docs/Crux_Systems_Hardware_Amendment.md` | 730 | spec | ROADMAP H phases, r4-foundations, variadics |
| `docs/Crux_Rename_Update.md` | 66 | spec (history) | ext manifest (pinned), `rename_to_crux.py`, test_project |
| `docs/Crux_Rename_and_Toolchain_Update.md` | 98 | spec (history) | ext manifest (pinned) |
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
| `Cairn_C_Interop_Addendum.md` | §14 (+ §19 diag, §20 extern grammar) | separate, fold |
| `Cairn_Syntax_Addendum.md` | §11 interfaces (replaces impl syntax), §5-6 transfers, §13 inline | separate, fold |
| `Crux_Module_Syntax_Agent_Update.md` | §4 qualification, §6 visibility, §20 `pub` grammar | folded, verify |
| `Crux_Ownership_Refinements.md` | §6 returned borrows, last use, §7 borrowed patterns | folded, verify |
| `Crux_Editor_Tooling_Requirements.md` | §2 editor milestone, §18 formatter, §19 editor services | folded, verify |
| `Crux_Std_Imports_Amendment.md` | §4 imports, §10, §16 std root, §19 | folded, verify |
| `Crux_Target_Platform_Requirements.md` | §13 target annotations, §16 platform API, §19, §20 | folded, verify |
| `Crux_Arrays_Text_Amendment.md` | §5 aliases, §10 arrays / views / text, stack exhaustion | record, verify |
| `Crux_Systems_Hardware_Amendment.md` | §1-2, 4, 5, 6, 8, 11, 12, 13, 14, 15, 16 + CI §1-3, 6, 10 + TARGETS | separate, fold |
| `Crux_Rename_Update.md`, `..._and_Toolchain_Update.md` | names only (already applied) | archive |

Slices (< 1 h each, each = one commit, spec builds as one file from slice 1):
1. Copy base spec -> `Crux_Language_Spec.md`; write `scripts/spec_rules.py` (rule map: every heading, numbered
   rule, E-code, `must` / `never` sentence -> id `§n.k`); record map of base + every addendum to
   `archive/spec/rule-map-before.json`. Verify folded six (rule map hits); archive their records.
2. Fold Syntax Addendum (§11, §5-6, §13). 3. Fold C Interop Addendum (§14, new §14.x subsections, §20).
4-6. Fold Systems Hardware §0-4, §5-8, §9-10 + Calls (SH1-SH36 stay as an appendix table).
7. Repoint: manifests (new pin, originals list -> `archive/spec/`), ROADMAP, STATE header, IMPLEMENTATION,
   docs links; `git mv` all sources -> `archive/spec/`; old `Crux_Language_Spec_v0.md` -> archive.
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

## Implementation notes
- D1/D2 branch `d-1-docs`. `test_package_integrity`: all 23 pinned paths resolve; the one mismatch
  (`Crux_Language_Spec_v0.md` edited after its pin, 9377456 and earlier) is pre-existing on main -> D3 slice 7
  re-pins (hardening-debt).
