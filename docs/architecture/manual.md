# Programmer's manual (M)

Living manual for Crux, grown beside the compiler. ROADMAP `## M`. Calls D300+ (lane C).

## Problem

Crux has a spec (`docs/Crux_Language_Spec.md`), tool docs (`docs/TOOLCHAIN.md`, `docs/LSP.md`,
`docs/FORMATTING.md`) and test suites, but no text that teaches the language. Spec = rules for implementers, not
a path for a programmer. Examples in prose rot unless something runs them.

## Audience + tone

- Readers: working C, C++ or Rust programmers. They know pointers, stack vs heap, RAII / ownership, compilers,
  exit codes. No "what is a variable" text.
- Tone: direct, second person, short paragraphs, every concept shown with a runnable block first, then the rule.
  Comparisons only where they save words ("like Rust `?`, but ..."; "unlike C, `+` traps on overflow").
- Honest about the prototype: a chapter covers only what `cruxc` accepts today; planned parts get one
  "Not yet" line pointing at the ROADMAP phase, never invented syntax.
- Spec stays the authority. Manual links to spec sections (`spec §N`) instead of restating edge rules.

## Chapter map (M1 = what exists today)

| # | File (`docs/manual/`) | Covers |
|---|---|---|
| 01 | `01-tour.md` | one program end to end: module, fn, `let`/`var`, `for`, exit code |
| 02 | `02-toolchain.md` | `cruxc check/build/run`, `crux new/build/run/test`, `crux fmt`, `crux lsp`, `.crux/` cache |
| 03 | `03-types.md` | ints (incl. `i128`), floats, `bool`, `as` casts, checked arithmetic + traps (wrapping `+%` = spec §5, not in `src/` yet -> "Not yet") |
| 04 | `04-structs-methods.md` | structs, field init, methods, receivers (`self: &T` / `&mut T`) |
| 05 | `05-ownership.md` | moves, copy vs move types, use-after-move errors |
| 06 | `06-borrowing.md` | `&` / `&mut`, loans, borrowed returns + `from` |
| 07 | `07-cleanup.md` | `defer`, `drop fn` destructors, scope-exit order |
| 08 | `08-optionals-enums.md` | `T?` + `null`, enums with payloads, `match` |
| 09 | `09-errors.md` | `T fails E`, `try`, error propagation |
| 10 | `10-modules.md` | `module`, `pub`, imports, `--module-root`, packages |
| 11 | `11-arrays-views.md` | fixed arrays, views, bounds traps |
| 12 | `12-targets.md` | `@target`, `cruxc capabilities`, `--target` |
| 13 | `13-diagnostics.md` | reading `file:line:col: error EXXXX: msg` + `note:` lines, `--format json`, code index |
| 14 | `14-unsafe-raw-memory.md` | `unsafe`, raw pointers, raw views, layout queries, `Plain`, `Uninit<T>`, `--unsafe-checks` / `P0008` |
| 15 | `15-interior-mutability.md` | `InteriorMut<T>`, `Cell<T>`, the interior-mutability decision table (D-C215, GE.1b) |

Later phases each ship their chapter (ROADMAP M "Manual rule"): R2 text, R4 generics / closures / `=>`, R5+.

## Source format

- `docs/manual/NN-slug.md`, CommonMark subset (below), one `#` title per file, `##` sections.
- `docs/manual/README.md` = chapter index (order = numeric prefix) + authoring rules summary.
- Supported Markdown (site builder subset): ATX headings, paragraphs, `-` / `1.` lists, fenced code, inline
  code, `*em*`, `**strong**`, `[text](link)`, pipe tables, `>` notes. Anything else = build error, not silent loss.
- Links between chapters as relative `.md` paths; the site builder rewrites them to `.html`.

## Doc-test harness

Every ` ```crux ` block is a test. The fence info string carries the mode:

| Info string | Meaning | Pass when |
|---|---|---|
| ` ```crux ` / ` ```crux compile ` | `cruxc check` | exit 0, no diagnostics |
| ` ```crux run ` | `cruxc run`, exit code 0 | build ok, process exit 0 |
| ` ```crux run expect-exit=N ` | `cruxc run` | process exit == N (`main(): i32` result) |
| ` ```crux run expect-output ` | `cruxc run`; next fence ` ```output ` = expected stdout | stdout == block (LF-normalized, trailing newline trimmed) + exit 0; reserved: no stdout channel exists today (no print builtin, runtime writes only stderr), so the runner supports it (stub-compiler self-test) but chapters use `expect-exit` / `expect-error` / `expect-panic` until a print / stdout builtin lands |
| ` ```crux expect-error=E0204 ` | `cruxc check --format json` | non-zero exit and code `E0204` among diagnostics |
| ` ```crux run expect-panic="integer overflow" ` | `cruxc run` | non-zero exit, stderr has `: integer overflow` (runtime panic line `file:l:c: P0001: category`, exit 3) |
| ` ```crux ignore ` | not run | listed in the runner summary (count of ignored blocks) |
| ` ```crux run vendor=zstd,aws-lc ` | run modifier: the program links vendored C (`lib/crux/vendor/<lib>/DEPS`, D-C32; same root lookup as `link.cpp` `vendor_root`) | all listed libs installed → the run mode as usual; any missing → `cruxc check` only (clean), a `vendor skip` line names the missing libs, summary counts `vendor-skipped`. A run block without `vendor=` still fails on E9002 |

Facts checked in `src/`: commands `check|build|run|capabilities` (`src/main.cpp` `help()`); `run` rejects
`--format json` (main.cpp ~387) so error mode uses `check`; human diagnostics
`file:line:col: error CODE: msg` + `note:` lines and JSON `schema_version 1.0` (`src/source.cpp`
`Source::report`); runtime panic `file:line:col: P0001: category` then a non-zero exit (`runtime/panic.c`; observed exit 3); panic categories
include `integer overflow`, `division by zero`. Matching on code, never prose (same rule as
`docs/conformance_cases.json`).

Runner (`tests/test_manual.py`, stdlib Python 3.11, run with `-I`):
1. Glob `docs/manual/*.md`, parse fences line by line (no Markdown lib). Unknown `crux` attr = runner error.
2. Each block -> own dir `<work>/<chapter>/<line>/main.cx`; block must be a whole file (has `module` + `main`
   for run modes). Multi-file: consecutive blocks with `file=path/x.cx` attr form one `--module-root` tree,
   last block carries the mode (D302).
3. Run the private `cruxc` passed as argv[1] (`$<TARGET_FILE:cruxc>`, the build tree's own, never
   `C:\repos\cairn\build\cruxc.exe`); per-block timeout 60 s. Cache: `cruxc` defaults to `.crux/compiler` under the cwd; the runner passes
   `--cache-root <work>/cache` (flag in `src/main.cpp`, shared by all blocks, content-keyed) and runs each block
   with cwd = its own dir, so nothing touches the source tree. `<work>` = ctest `<bin>/test-manual-work`, wiped
   at the start of every run.
4. Report `chapter.md:LINE: mode: FAIL reason` per failure + summary `N blocks, P pass, F fail, I ignored`; exit 1 on
   any failure. Drift = a block whose behavior changed -> ctest fails -> fix the chapter in the same commit.
- ctest: `manual-doctest` (`python -I tests/test_manual.py $<TARGET_FILE:cruxc> <bin>/test-manual-work`) and
  `manual-doctest-selftest` next to `conformance` in `CMakeLists.txt`; both label `fast` (D306).
- A `file=` group = maximal run of consecutive `crux` blocks carrying `file=`; non-last blocks carry no mode;
  the last is the entry file; the group counts as its blocks in the summary.
- Fail-on-old (step 1, `tests/test_manual_selftest.py`, fixtures `tests/manual_fixtures/`): a `drift` chapter
  (wrong `expect-exit`, `expect-error`, `expect-panic`, an unexpected error, an unknown attr) -> every block
  reported, runner exits 1; the `pass` chapter with one `expect-exit` edited -> exactly that block fails;
  `expect-output` runs against a stub compiler. `docs/manual/README.md` holds live example blocks until the
  M1 chapters land.

## Site build

- `scripts/build_manual.py` (stdlib only, Python 3.11): `docs/manual/*.md` -> `<out>/index.html` +
  `<out>/NN-slug.html`; default out `build/manual-site/` (or `--out DIR`).
- Own small Markdown converter for the subset above (escapes HTML, rejects raw HTML). Fully offline: one inline
  `<style>` (light + dark via `prefers-color-scheme`), no JS, no fonts / CDNs. Sidebar = chapter list, prev / next
  links, per-page section TOC from `##`. Code blocks get a mode badge (run / error E0204) from the info string.
- Header shows manual version (below). Doc-test owns correctness; ctest `manual-site` (fast,
  `tests/test_manual_site.py`) only checks the build: temp dir, every chapter page exists, no dangling chapter
  link, raw HTML / images / unknown link targets = build error (prose `Result<i32>` is escaped text, only known
  HTML tag names are rejected).
- Run: `python scripts/build_manual.py [--out DIR]`.

## Versioning vs spec

- Manual describes language version `CRUX_LANGUAGE_VERSION` (`src/config.hpp.in`, now `0.2-draft`) as
  implemented by compiler `PROJECT_VERSION` (`CMakeLists.txt`, now 0.3.17). Site header: "Crux 0.2-draft,
  cruxc 0.3.17". Builder reads both from those files, no hand-typed numbers.
- Spec = `docs/Crux_Language_Spec.md` (amendments folded in D3; the
  `docs/design*.md` of the plan = these + `docs/design_manifest.json`). On conflict, spec wins; manual gets fixed.
- Manual lives in-tree, versioned by git with the compiler: a chapter changes in the same commit as the feature
  (doc-test enforces). Tagged releases snapshot the site; no separate manual version number (D303).

## File map

- `docs/architecture/manual.md` (this), `docs/manual/README.md` (index, step 0).
- Step 1: `tests/test_manual.py`, `tests/test_manual_selftest.py`, `tests/manual_fixtures/`, `CMakeLists.txt`
  (two `add_test`).
- Step 2 (M1): `docs/manual/01-..13-*.md`. Later: `scripts/build_manual.py`.

## Steps

0. This doc + `docs/manual/README.md` skeleton. (done)
1. `manual-doctest` ctest: runner + self-test + fail-on-old shown (ROADMAP M step 2 line).
2. M1 chapters, tour + ownership first (sign-off reads those two), each chapter's blocks green.
3. `scripts/build_manual.py` static site.
4. Manual rule active in ROADMAP header; `crux doc` = own design doc `docs/architecture/crux-doc.md`.

## Verify

- Step 0: `git diff --check`; doc facts grep-checked in `src/` (listed under Doc-test harness).
- Step 1: `ctest -R manual-doctest` green on tip; self-test exits 1 on bad fixture; edited block fails.
- Step 2: every chapter has >= 1 run block and the error chapters >= 1 `expect-error` block.
- Step 3: site builds offline into temp dir; open `index.html` with network off, links + prev/next work.
- Sign-off (ROADMAP M): user reads tour + ownership, writes a small program from the manual alone.

## Calls (user-overridable)

- D300: Doc-test runner = Python stdlib script under ctest (like `conformance`), not a C++ tool or `crux test`
  mode. Fast to build, same pattern as existing suites.
- D301: Fence attrs as above (`compile` default, `run`, `expect-exit=N`, `expect-output` + ` ```output `,
  `expect-error=CODE`, `expect-panic="category"`, `ignore`). Added `expect-exit` + `expect-panic` beyond the
  ROADMAP list: exit code is today's main output channel (`main(): i32`), traps are a core teaching point.
- D302: Each block = whole file, no Rust-style hidden `# ` lines in step 1; multi-file via `file=` attr groups.
  Revisit if boilerplate (`module x;` + `fn main`) bloats chapters.
- D303: No separate manual version; manual = git tree, header shows language + compiler version read from source.
- D304: Site = own stdlib Markdown-subset converter, no JS, no search in v1 (search later with `crux doc`'s
  index). Unsupported Markdown = build error.
- D305: Error blocks match diagnostic code only (as conformance), never message text, so wording edits do not
  churn the manual.
- D306: `manual-doctest` + self-test carry label `fast` (G2): blocks are few and each `cruxc run` is a cached
  build; move to `slow` if the chapters push it past ~60 s.
