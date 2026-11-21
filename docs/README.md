# Crux docs index

One line per live doc. Superseded text lives in [archive/](archive/) (history kept). Plan + inventory:
[architecture/docs-consolidation.md](architecture/docs-consolidation.md). Link check: `scripts/check_doc_links.py`
(ctest `doc-links`).

## Start here
- [../README.md](../README.md): what Crux is, build, run.
- [../STATE.md](../STATE.md): current status + next steps per lane.
- [../ROADMAP.md](../ROADMAP.md): milestones, phases, sign-offs.
- [agents/brief.md](agents/brief.md): rules for builder / reviewer / verifier agents.

## Language spec (one file since ROADMAP D3)
- [Crux_Language_Spec.md](Crux_Language_Spec.md): the authority spec, §1-22 + Appendix A (Systems Hardware calls
  SH1-SH36); rule map `scripts/spec_rules.py`.
- Folded sources: [archive/spec/](archive/spec/) (base spec v0, C interop + syntax addenda, Systems Hardware,
  module syntax, ownership, editor tooling, std imports, target platform, arrays / text, rename docs;
  `rule-map-before.json`, `rule-links.json`). History only, pinned in `design_extensions_manifest.json`.
- Data: `conformance_cases.json`, `c_interop_cases.json`, `syntax_adjustment_cases.json`, `diagnostics.schema.json`,
  `diagnostic_example.json`, `design_manifest.json` + `design_extensions_manifest.json` (pins, read by tests).

## Programmer's manual
- [manual/README.md](manual/README.md): chapter index (doc-tested by ctest `manual-doctest`).

## Implementation reference
- [IMPLEMENTATION.md](IMPLEMENTATION.md): what the compiler implements, per feature.
- [PERFORMANCE.md](PERFORMANCE.md): budgets, measurements, phase-end perf records.
- [TOOLCHAIN.md](TOOLCHAIN.md): `cruxc` / `crux` commands, project files, caches.
- [TARGETS.md](TARGETS.md): supported targets.
- [LSP.md](LSP.md): language server features + limits.
- [FORMATTING.md](FORMATTING.md): formatter rules.
- [STANDARD_LIBRARY.md](STANDARD_LIBRARY.md): std layout + status.
- `validation/*.json`, `benchmarks/*.json`: recorded validation + benchmark runs.

## Design docs (architecture/)
Active phase (condensed at phase end):
- [borrow-sparse.md](architecture/borrow-sparse.md): sparse borrow engine (R4a+).
- [r4-foundations.md](architecture/r4-foundations.md): R4 compiler foundations plan.
- [generics-borrowing.md](architecture/generics-borrowing.md): generics x borrowing model (R4c).
- [debug-sanitizers.md](architecture/debug-sanitizers.md): debug info, sanitizers, traces (H1).
- [editor-tooling-r3.md](architecture/editor-tooling-r3.md), [editor-r3d.md](architecture/editor-r3d.md): LSP + editors (R3).
- [gate-speed-t1.md](architecture/gate-speed-t1.md): gate speed + test tiers (T1).
- [core-ergonomics.md](architecture/core-ergonomics.md): core language ergonomics.
- [crux-doc.md](architecture/crux-doc.md): `crux doc` generator. [manual.md](architecture/manual.md): manual design.
Language / std design:
- [string-format.md](architecture/string-format.md): interpolation + raw literals.
- [variadics.md](architecture/variadics.md): variadic functions.
- [std-standards.md](architecture/std-standards.md): std quality bar.
Done phase (condense in D4):
- [fast-builds.md](architecture/fast-builds.md): P1 fast builds (P2 plan still live).
- [fast-builds-p1b-capi-audit.md](architecture/fast-builds-p1b-capi-audit.md): LLVM C API audit.
- [aggregate-memory.md](architecture/aggregate-memory.md), [arrays-slices.md](architecture/arrays-slices.md),
  [r1c-array-view.md](architecture/r1c-array-view.md): aggregates, arrays, views.
- [borrow-stopgap.md](architecture/borrow-stopgap.md): pre-sparse borrow limits.
- [int128.md](architecture/int128.md): 128-bit integers. [typed-ir-builder.md](architecture/typed-ir-builder.md): typed IR builder.
- [docs-consolidation.md](architecture/docs-consolidation.md): this cleanup (ROADMAP D).

## Logs + records
- [hardening-debt.md](hardening-debt.md): deferred checks + review nits (HX phases).
- [friction-log.md](friction-log.md), [editor-feedback.md](editor-feedback.md): user friction notes.
- [audits/](audits/): security / project audits.
