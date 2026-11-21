# The Crux Programmer's Manual

A guide to Crux for C, C++ and Rust programmers. It covers what the prototype compiler (`cruxc`) accepts today;
the language spec (`docs/Crux_Language_Spec_v0.md` + amendments) stays the authority on edge rules.

Design + authoring rules: `docs/architecture/manual.md`. Chapters land in ROADMAP `## M` step "M1 chapters".

## Chapters

| # | Chapter | Status |
|---|---|---|
| 01 | Tour (`01-tour.md`) | planned |
| 02 | Toolchain: `cruxc`, `crux` projects, `crux fmt` (`02-toolchain.md`) | planned |
| 03 | Types and numeric checks (`03-types.md`) | planned |
| 04 | Structs and methods (`04-structs-methods.md`) | planned |
| 05 | Ownership and moves (`05-ownership.md`) | planned |
| 06 | Borrowing and `from` (`06-borrowing.md`) | planned |
| 07 | Cleanup: `defer` and destructors (`07-cleanup.md`) | planned |
| 08 | Optionals, enums and `match` (`08-optionals-enums.md`) | planned |
| 09 | Errors: `fails` and `try` (`09-errors.md`) | planned |
| 10 | Modules, `pub` and imports (`10-modules.md`) | planned |
| 11 | Arrays and views (`11-arrays-views.md`) | planned |
| 12 | Targets and `@target` (`12-targets.md`) | planned |
| 13 | Reading diagnostics (`13-diagnostics.md`) | planned |

## Authoring rules (short)

- Every ` ```crux ` block is compiled by the `manual-doctest` ctest. Mark the mode in the fence:
  `compile` (default), `run`, `run expect-exit=N`, `run expect-output` (followed by an ` ```output ` block),
  `expect-error=E0204`, `run expect-panic="integer overflow"`, or `ignore`.
- A block is a whole file. Show only syntax `cruxc` accepts today; planned features get one "Not yet" line
  that points at the ROADMAP phase.
- Change a chapter in the same commit as the feature it describes.
