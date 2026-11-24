# `crux doc` (M)

API docs from `///` comments: checked by the compiler, one JSON model, rendered to an offline HTML site and fed to
the LSP so editor + site show the same text. ROADMAP `## M` `crux doc` entry. Calls D307+ (lane C).

## Problem

- Spec §3 (Source and lexical conventions) defines `///` doc comments; nothing reads them except the LSP.
- Facts (src): lexer keeps comments only as `Trivia::LineComment` spans when the caller asks (`src/crux.hpp:267`,
  `lex(source, &trivia)`, `src/parser.cpp:58`); AST has no doc field. `src/lsp/docs.cpp` (`Docs`, D208) re-scans
  the raw text for `///` lines above a declaration's line, raw Markdown, cut at `max_completion_doc_bytes`; used
  by hover (`features_navigation.cpp:93`), completion (`features_completion.cpp:387`), signatureHelp
  (`features_signature.cpp:221`, R3c.7). No tags, no checks, no links, no site.
- Users (C/C++/Rust/Java/C#) expect Javadoc / C# XML-doc depth: per-param text, error cases, examples that
  cannot rot, cross-links that break the build when wrong.

## Approach

### Source

- Doc block = consecutive `///` lines directly above an item (fn, method, struct, field, enum, variant,
  interface, type alias, const, module decl). `/// ` prefix strip = one space (same as `Docs`). Module docs =
  `///` block above `module x;` (D307). A `///` block not followed by an item = warning `W0701`.
- Body = Markdown, the `scripts/build_manual.py` subset (paragraphs, headings, lists, tables, fences, `code`,
  `**`/`*`, links). Raw HTML / images = warning in user code, error in std (same rules as the manual).
- First sentence (to first `.` + space / blank line) = summary line for tables, completion, search.

### Tags (block tags start a line, after the body)

| Tag | Form | Check |
|---|---|---|
| `@param name text` | one per parameter (not `self`) | unknown / repeated name = `E0702`; order free |
| `@returns text` | non-unit return | on unit return = warning `W0703` (D315) |
| `@fails Variant text` | one per error case of `fails E` (spec §8) | enum `E`: unknown variant / repeat = `E0704`, undocumented variant = `W0706`; non-enum `E`: one unnamed `@fails text` (D313), a named one = `E0704`, none = `W0706`; `@fails` on fn without `fails` = `E0704` |
| `@panics text` | free text, optional category (`integer overflow`) | none (no effect system) |
| `@example [attrs]` + fence | ` ```crux ` block, manual fence attrs (D301) | doc-tested (below) |
| `@see path::Item` / URL | link target | resolved like `{@link}` |
| `@since 0.4` | version string | dotted version |
| `@deprecated text` | reason / replacement | item shows struck-through; uses warn `W0710` (D311) |

- Inline `{@link path::Item}` / `{@link path::Item label}`: resolved by the compiler in the item's module scope
  (imports + `::` paths, members as `Type.member`). Broken link = error `E0705` (all code, D308).
- Unknown tag = warning `W0707` (error in std). Tag text continues on following `///` lines until the next tag.
- Diagnostics: new `W07xx` / `E07xx` block in the error index; manual ch. 13 index + drift test updated.
  Full list (W = warning, promoted to error in std / `--deny-missing-docs` where noted):
  `W0700` missing docs on `pub` item (error in std); `W0701` `///` block not followed by an item; `E0702`
  `@param` unknown / repeated; `W0703` `@returns` on unit return; `E0704` `@fails` unknown / repeated variant,
  named on non-enum `fails`, or on fn without `fails`; `E0705` broken `{@link}` / `@see`; `W0706` `fails`
  case without `@fails`; `W0707` unknown tag (error in std); `W0708` raw HTML / image in body (error in std);
  `W0709` bad `@since` version; `W0710` use of `@deprecated` item.

### Checks

- Tag / param names vs signature (above). Missing docs on `pub` items = warning `W0700`; in `std` (and with
  `--deny-missing-docs`) = error. Private items: no missing-doc warning, tags still checked.
- Run in `cruxc check` only when asked (`--doc-check`) so plain builds stay fast (fast-builds goal); `crux doc`
  always checks; std ctest runs `--doc-check` (D309).

### Model + JSON (one source of truth)

- `src/doc/` builds a `DocModel` after resolution: per module: items, kind, full signature with type references
  (resolved ids), visibility, `@target` predicate (`TargetPredicate`, `src/crux.hpp:263`), source file + line,
  summary, body Markdown, tags, resolved links.
- `cruxc doc --format json [--out FILE]` writes `schema_version "1.1"` (same versioning rule as diagnostics
  JSON, `src/source.cpp`): `{schema_version, package:{name, version}, modules:[{path, doc, items:[...]}],
  index:[{path, kind, summary}]}`. Item ids = canonical path (`std::io::print`, `Vec.push`). Additive changes
  bump minor; removals bump major.
- Schema 1.1 (1.0 built in step 3, 1.1 additions last; golden `tests/doc/links/expected.json`):
  - top: `schema_version` `"1.1"`, `package` `{name, version}` (D319), `modules[]`, `index[]`.
  - module: `path` (`a::b`), block fields (below), `items[]` in source order.
  - item: `id` (D314: `geo::Point`, members `geo::Point.x`), `kind` (`fn` `method` `struct` `field`
    `enum` `variant` `interface` `const` `type` `global`; requirements are `method`, associated
    types `type`), `name` (members `Type.member`), `visibility` (`pub` /
    `private`), `signature` (declaration text, `@target` prefix dropped, whitespace folded), `targets`
    (`["os(\"windows\")"]`), `file` (relative to the module root), `line` (1-based), block fields.
  - block fields: `summary`, `doc` (body Markdown), `tags[]` `{name, argument, text}`, `links[]`
    `{path, label, target}` (`target` = resolved id; `@see` URLs are tags, not links).
  - `index[]`: `{path, kind, summary}` for every module + item, sorted by `path`.
  - 1.1 (step 7 slice 2, additive): block fields gain `examples[]` `{file, line, attrs, code, output}`
    (`line` = the ```` ```crux ```` fence line, `output` = a following ```` ```output ```` fence or null; D330).
- LSP: `Docs` keeps working on raw text (open buffers, unsaved edits) but formats through the same
  `src/doc/` parser (tags -> Markdown sections "Parameters / Returns / Fails / Panics / Example"), so hover,
  completion and signatureHelp (`activeParameter` -> that param's `@param` text) match the site. Dependency
  docs (std) load from the JSON of the built package when present (D310).

### HTML site

- `crux doc [--out DIR] [--open]` (project tool) = build project, `cruxc doc --format json`, render. Default out
  `build/doc/`. Offline, no JS framework, no CDN; one inline stylesheet (light/dark like the manual site).
- Pages: `index.html` overview (package doc + module list) -> `m/<module>.html` (module doc, summary tables per
  kind) -> `t/<module>.<Type>.html` (type doc, member summary tables: fields, methods, interface impls, then
  detail sections). Free fns live on their module page with anchors.
- Signatures rendered from the model with each type name linked. `@target` badge (`windows`, `linux`, ...) on
  items + table rows. `@deprecated` badge. Source link = relative path + `#L<n>` to a copied, escaped source page
  `src/<file>.html` (offline, no host assumption).
- `all.html` = index of all items A-Z. Search = `search-index.js` (`[path, kind, summary, url]` array) + ~80
  lines vanilla JS (prefix / substring match, no deps); site works with JS off (search box hidden).
- Renderer in C++ (`src/doc/html.cpp` + `src/doc/markdown.cpp`): shipped tool, no Python at user side (D307).
  Markdown subset = build_manual.py's; shared vectors `tests/doc/markdown_cases.json` run by both
  (`test_manual_site.py` + C++ unit test) so manual + API docs render the same.

### `@example` doc-tests

- Example fences use the manual fence attrs (D301: `run`, `expect-exit=N`, `expect-error=CODE`, `expect-panic`,
  `ignore`). JSON carries each example with item path + source line.
- v1 runner = `tests/test_manual.py` gains `--doc-json FILE` (examples as blocks, same per-block dir, cache,
  timeout, report `file.cx:LINE: mode: FAIL`). ctest `doc-examples-std` runs it on std's JSON. User-facing
  `crux doc --test` (C++ port of the runner) = later step (D312).

## File map

- New: `src/doc/doc_comment.{hpp,cpp}` (lex `///` blocks from trivia, tag parse), `src/doc/model.{hpp,cpp}`
  (DocModel + checks + link resolution), `src/doc/json.cpp`, `src/doc/markdown.{hpp,cpp}`, `src/doc/html.cpp`
  (+ embedded `search.js` / css via `runtime_embed`-style table).
- Touched: `src/parser.cpp` (attach doc span to items when trivia requested), `src/crux.hpp` (`Span doc` on
  item structs), `src/main.cpp` (`doc` command, `--doc-check`), `src/project_main.cpp` (`crux doc`),
  `src/lsp/docs.cpp` (format via `src/doc/`), `CMakeLists.txt` (sources + ctests), `tests/test_manual.py`
  (`--doc-json`), `scripts/build_manual.py` (shared Markdown vectors), `docs/manual/02-*.md` (toolchain:
  `crux doc`), `docs/manual/13-*.md` (W07xx/E07xx).
- Tests: `tests/doc/` fixtures (`.cx` + expected JSON / diagnostics), conformance cases for E07xx.

## Steps (each < 1 h, FAST MODE)

1. [x] Doc comments in the AST: parser attaches `///` block span to items (trivia pass), `doc_comment` splits body +
   tags; unit test on a fixture (fn with params/returns/fails, struct + field, module doc, orphan W0701).
2. [x] Checks: param / returns / fails names vs signature, unknown tag, missing docs on `pub` (W0700) behind
   `cruxc check --doc-check`; conformance cases for each code + manual ch. 13 index rows.
3. [x] `{@link}` / `@see` resolution in module scope (E0705) + `cruxc doc --format json` schema 1.0; golden JSON for
   a two-module fixture.
4. [x] LSP: `Docs` formats via `src/doc/` (sections), signatureHelp shows the active `@param`; LSP tests updated;
   hover text == JSON body for the fixture.
   Order (lead 2026-11-21): step 5 ran before step 4; step 4 touches `src/lsp/` (lane B) -> lane B after R3d.
5. [x] C++ Markdown subset + shared vectors (`tests/doc/markdown_cases.json`) run by C++ test + `test_manual_site.py`.
6. [x] HTML site (`cruxc doc --format html --out DIR`; `crux doc` wrapper + interface impls -> step 7): overview / module / type pages, summary tables, linked signatures, source pages,
   `@target` + deprecated badges; ctest `doc-site` (build fixture, every page exists, no dangling link).
7. [x] `crux doc [--out DIR] [--open]` project wrapper (manifest version, D319) + interface impls on type pages;
   search index + `all.html` + vanilla JS search; `@example` doc-tests via `test_manual.py --doc-json`;
   manual ch. 02 `crux doc` section.
   Slice 1 [x] (branch `m-10-doc-wrap`): wrapper, `all.html`, search, manual ch. 02; interface impls -> R4d
   (D329). Slice 2 [x] (branch `m-10b-doc-examples`): `@example` doc-tests (`test_manual.py --doc-json`,
   JSON `examples[]`, schema 1.1).
8. [x] std pass: `--doc-check` as error on std, ctest `doc-examples-std`; fill missing std docs (may split by module).
   Branch `m-11-doc-std`: std tree today = `examples/imports` fixture (2 modules); R2 `stdlib/` retargets the ctest.

## Verify

- Per step: build + targeted tests above; exit gate `gates.ps1 -Gates G1,G2`.
- Step 3: JSON golden diff; broken `{@link}` = E0705 with span on the link text.
- Step 4: same fixture -> hover Markdown == rendered JSON body (string compare in LSP test).
- Step 6/7: open `build/doc/index.html` offline (network off, JS off + on); links, search, source links work.
- Perf: `--doc-check` off by default -> 0 cost on `cruxc build` (counter: no doc model built; check in
  `crux/stats` / perf_gate unchanged).

## Calls (user-overridable)

- D307: Renderer + Markdown subset in C++ (shipped `crux doc`, no Python for users); build_manual.py stays the
  manual's builder, kept in sync by shared vectors. Module doc = `///` above `module x;` (no `//!` form).
- D308: Broken `{@link}` / `@see` = error in all code (ROADMAP), not only std.
- D309: Doc checks opt-in on `cruxc check` (`--doc-check`), always on in `crux doc` + std ctest; keeps the hot
  build path free of doc work.
- D310: LSP keeps live raw-text scan for open files (unsaved edits) and formats through `src/doc/`; JSON is used
  for dependency (std) docs. Supersedes D208 "raw Markdown" once step 4 lands.
- D311: `@deprecated` -> warning `W0710` at each use site (C#/Java `@Deprecated` behavior), not only a badge.
- D312: v1 `@example` runner = existing Python `tests/test_manual.py` (`--doc-json`), repo / std only; C++
  `crux doc --test` for user projects = follow-up after step 8.
- D313: `@fails` keyed by error-enum variant name (`@fails io text`), matching spec §8 `LoadError.io`; a
  `fails` type that is not an enum takes one unnamed `@fails text`.
- D314: Site URLs `m/<module>.html`, `t/<module>.<Type>.html`, `src/<file>.html`; JSON item id = canonical
  `::` path with `.member` (stable anchors for links from other packages later).
- D315: Tag-vs-signature mismatches that cannot mislead a reader (`@returns` on unit, missing `@fails` case)
  = warnings; ones that name something that does not exist (`@param` / `@fails` name) = errors, like E0705.
- D316: `fails E` with a non-enum `E`: every `@fails` is unnamed text (no reliable way to tell `@fails Name
  text` from prose); a second `@fails` = `E0704`. The "named one = E0704" rule above is not checked.
- D317: `W0700` covers `pub` fn / struct / enum / const / type / global and `pub` fields of `pub` structs;
  not enum variants, variant fields, destructors or the module itself (Rust `missing_docs` also flags
  variants: revisit at the std pass, step 8).
- D318: `cruxc doc` = `check` + doc checks, then JSON. `--format` names the doc output (only `json`;
  `human` = `E0005`); diagnostics always go to stderr as human text so stdout carries only the doc JSON
  (no envelope mixed in); warnings never block the JSON, errors (any `E`) exit 1 with no JSON.
- D319: `package.name` = the source-plan package id, else the entry module path; `package.version` =
  `null` from `cruxc` (no manifest); `crux doc` (step 6) fills it from `crux.toml`.
- D320: link resolution order for one segment: local item -> imported symbol -> import alias (module)
  -> module path; several segments: first one may be an import alias, then module path + item. A
  member `.m` = field, variant or method of that type. Links name private items too (no visibility rule).
- D321: `src/doc/markdown.cpp` ports build_manual.py's whole subset (also pipe tables, `>` notes, fence
  badges), not only the step list; same errors (raw HTML, images, unbalanced backtick, bad heading), no
  silent loss. Manual `.md` link rule kept behind `MarkdownOptions::known` (empty for doc comments).
- D322: emphasis boundaries use Python `\w` / `\s` on ASCII; any non-ASCII byte counts as a word
  character (Python: by Unicode class, so `—*x*` differs). Vectors stay ASCII-boundary there.
- D354 (C batch 11): `doc_links` linear-scaling guard = in-process timing ratio (6k vs 24k blocks,
  best of 5, bound 9; linear 4.0, old quadratic 20.9), no work counter (`find` has none to count).
- D353 (C batch 11): diagnostic hover on overlapping explained spans picks by LSP severity (error
  over doc warning), ties to the lower id (`lowest_rank`), not by id order.
- D352 (C batch 11): heading-id dedupe state is per page and reset when the page starts rendering
  (`dedupe_heading_ids` over caller-owned state), so a page's ids never depend on render count / order.
- D351 (C batch 10): page stems keep an ASCII-only case fold, no Unicode lowercase: a stem keeps
  only ASCII alnum / `.-_` bytes (non-ASCII -> `_`), so names differing in non-ASCII case fold to one
  stem and the clash suffix (`-2`) keeps the pages apart. Cost: non-ASCII names give `_` URLs.
- D350 (C batch 10): a doc heading id an earlier body on the same page holds takes `-2`, `-3`, ...
  (page render order); `](#id)` links are not rewritten (they reach the first heading).
- D349 (C batch 10): markdown error `repr` matches Python: non-printable code points >= 0x80
  escape `\xhh` / `\uhhhh` / `\Uhhhhhhhh` via a generated range table (`scripts/gen_nonprintable.py`
  -> `src/doc/nonprintable.inc`, Unicode of the generating Python, 15.1). The diff test checks every
  table boundary; a Python with another Unicode version skips those cases with a NOTE line.
- D323: the site renderer (`src/doc/html.cpp`) reads the doc JSON (one source of truth) and ships in
  cruxc as `cruxc doc --format html --out DIR`; `crux doc` (step 7) only wraps it. Page stems spell
  modules with `.` (`m/a.b.html`, `t/a.b.Type.html`): `::` is not a legal Windows file name.
- D324: the site lists private items too (`private` badge), since links may name them (D320); a
  pub-only filter (rustdoc default) = later flag.
- D325: a body outside the Markdown subset (raw HTML, images, ...) renders as escaped
  `<pre class="raw">` text so the site still builds; a doc-check code for it = step 8 (std pass).
- D326: member anchors = bare member name on the type page (`t/geo.Point.html#x`); members of a
  non-struct / enum owner (alias methods) sit on the module page under the member name.

- D327: site page stems are claimed case-folded (ASCII) in JSON order; a clash (`Foo` / `foo`,
  `a b.cx` / `a_b.cx`) gets `-2`, `-3`, ... (`t/app.foo-2.html`), so no page overwrites another on
  case-insensitive file systems. `-` never occurs in an identifier, so a suffixed stem never names a type.
- D328: `cruxc doc` takes the package name + version from the source plan's entry package (crux writes
  them from `crux.toml`), so `crux doc` needs no extra cruxc flag; module paths + link ids use the user
  spelling (`display_name`: entry package -> bare `main`, dependency -> `label::m`), never `p_<hash>`.
- D330: an `@example` = the first ```` ```crux ```` fence after the tag (before the next tag); its attrs =
  tag argument + fence info after `crux`, joined (`@example run` + ```` ```crux expect-exit=3 ````); an
  ```` ```output ```` fence after it feeds `expect-output`; no fence = no example (silent, debt). Examples
  are standalone programs like manual blocks (step 8: the runner's `--module-root DIR` lets them import
  the documented tree; the JSON carries no root); `file=`
  groups are refused. Each example carries `file` + `line`, so the runner reads nothing else.
- D329: interface impls on type pages wait for interfaces (parser reserves `interface` / `impl`,
  E0901; ROADMAP R4d `&Interface`). The type page gains an "Implements" table then.
- D333 (C nits 2): `W0711` = an `@example` whose text has no ```` ```crux ```` fence (it would silently run
  nothing); next free code after the reserved `W0708` / `W0710`. Not promoted in std. No caps on examples per
  block / bytes per block / tags per block: every pass is linear in the source text already held in memory
  (memory `no-arbitrary-limits`).
- D334 (C nits 3): markdown differential fuzz (`tests/doc_markdown_diff.py`) = seeded generator, Python
  Converter = oracle, C++ run through the vectors driver in batches. Fast tier: 500 fixed cases (seed 1);
  slow tier: 20 s (seed 7). The alphabet leaves out the D322 differences (Unicode spaces / punctuation /
  symbols / control bytes) instead of whitelisting them. A doc heading renamed `doc-<id>` keeps `(#id)`
  links on the item (item anchors win; `#doc-<id>` names the heading).
- D335 (C bench 1): `](#get)` on a page that has both an item `get` and a doc heading `## get` stays a
  doc-only rule (manual ch. 2 "Pages"), no doc-check warning: cheaper, and the link still lands on a real
  anchor. A warning (next free `W07xx`) is debt for HX if writers trip on it.
- D347 (C batch 9): `crux lsp` publishes the open file's doc checks (`check_docs` limited to that unit)
  as warnings (severity 2) with their codes, E07xx included, after a full (non-probe) analysis with no
  errors; a file with errors shows none (cruxc runs docs after ownership too). W0700 missing docs is
  left out: a CI lint (`cruxc check --doc-check`), noise while typing. No std root in the editor.
- D348 (C batch 10): doc warnings take the errors' editor help: `codeDescription` to the manual section
  (codeDescriptionSupport clients) and hover on the range explains the code. Cost measured at 100k lines
  (Debug, one file, 12.5k documented fns): the re-lex = 400 ms, all doc checks +0.56 s over a 3.1 s
  check, after fixing a quadratic `doc_links` scan (was +4.2 s); kept per full analysis, no cache.
- D332 (M phase end, supersedes D331's "std" test): std = units whose source file lies inside the std tree
  given as `cruxc check|doc --std-root DIR`; a module merely named `std::x` elsewhere keeps warnings. No
  root = no std unit (no shipped std until R2; R2 bakes the installed `stdlib/` root in as the default).
- D331: "std" = module `std` or `std::*` in the checked (entry) package; there a promoted check keeps its
  number and takes the `E` letter (`W0700` -> `E0700`, `W0707` -> `E0707`, message ends "(an error in
  std)"), so channel / exit code / `checks.docs` follow the code-letter rule. Not a lint-level flag
  (rustdoc `deny(missing_docs)` style) until `--deny-missing-docs` lands.

- D286 (step 4): editor Markdown (hover, completion, signatureHelp) = body with `{@link path}` -> `` `path` ``,
  `{@link path label}` -> `label` (outside fences / code spans), then sections in fixed order: **Parameters**
  (list), **Returns**, **Fails** (list), **Panics**, **Deprecated**, **Since**, **See** (comma list, URLs
  `<...>`), **Example** (tag text verbatim); unknown tags left out. signatureHelp puts each `@param` on its
  `ParameterInformation.documentation` (client shows the active one); the signature keeps the full text.
  `////` lines are not docs in the LSP either (as in `doc_comment.cpp`).

## Implementation notes

### Step 1 (branch `m-5-doc-ast`)

- `Span doc` on `Module`, `Function`, `Constant`, `TypeAlias`, `GlobalDeclaration`, `Structure`, `Field`,
  `Enumeration`, `Variant` (`src/crux.hpp`); empty span = no doc.
- Attachment is a separate pass, `doc::attach_doc_comments(source, tokens, trivia, module)`
  (`src/doc/doc_comment.cpp`), not inside `parse()` (file map said `src/parser.cpp`): `parse()` never sees
  trivia, and plain builds keep zero doc work (D309). Items are keyed by first-token offset (`span.start`,
  which already covers `@target` + `pub`; fields: the `pub` token before the name).
- Block = `///` (not `////`) lines one newline apart. Directly above = at most one newline, then the item's
  first token; a blank line, a plain / block comment or EOF in between -> orphan `W0701`, returned as
  `Diagnostic`s (no warning channel in `Source` yet; step 2 reports them under `--doc-check`).
- `parse_doc_comment`: strips `///` + one space; tag = line starting `@letters` outside a ``` fence.
  `argument` = first word for `@param` / `@fails` / `@see`, fence attrs for `@example`. Non-enum `fails`
  unnamed `@fails text` (D313): step 2 re-joins `argument + text` when `E` is not an enum.
- Test: `crux-doc-tests` (ctest `doc-comment`, fast) on `tests/doc/basic.cx` + inline edge cases.
- Step 2 carry (bug): a `///` after code on its line (`const A: i32 = 1; /// the answer`) is a trailing
  comment: its own block, attached to nothing -> `W0701` (it once documented the next item). Warn, not
  ignore: the writer meant it as a doc, so say it documents nothing. `///` above `import` -> `W0701`
  (imports are not documented items; module docs go above `module x;`, D307).

### Step 2 (branch `m-6-doc-checks`)

- `src/doc/check.{hpp,cpp}` `doc::check_docs(program)`: entry-package units only (dependencies / std not
  checked yet), re-lexes each with trivia, `attach_doc_comments`, then tags vs signature. Runs after ownership
  passes, only on `cruxc check --doc-check` (`--doc-check` on build / run = `E0005`); JSON `checks.docs`
  (schema: optional key). Codes now reported: W0700 W0701 E0702 W0703 E0704 W0706 W0707 W0709 (D316, D317).
- Warning channel: `Source::warnings` (W codes), printed after errors as `warning W07xx`, JSON severity
  `"warning"`; status / exit code from errors only. Code letter picks the channel.
- `@fails` enum lookup: `program.enumerations` by the error type name, then `module.Name`. `W0706` only on
  documented functions (undocumented ones get W0700 when `pub`); span = first `///` of the block.
- Orphan blocks above / inside items `@target` dropped (`unit.inactive_spans`) are not W0701.
- Not yet: E0705 (step 3), W0708 (Markdown, step 5), W0710 use sites, std / `--deny-missing-docs` promotion
  (step 8). Tests: `CompilerTests.test_doc_checks` (one case per code, in `conformance-smoke`), drift test
  now also covers `W` codes.

### Step 3 (branch `m-7-doc-json`)

- Review carries first: `inactive()` skips blanks (indented `@target` items), `error_enum` tries
  `module.Name` first.
- `src/doc/model.{hpp,cpp}`: `doc_links` scans the raw block (fences skipped; `{@link path label}`,
  `@see path`, URLs skipped), `resolve_link` (D320) -> canonical id. No `DocModel` struct: `json.cpp`
  walks the AST (doc spans attached by `check_docs`) and writes JSON directly; step 4 (LSP) can add one
  if hover needs it.
- E0705 in `check_docs` (entry package, all code, D308), span = the link path.
- `cruxc doc FILE [--format json] [--out PATH]` in `src/main.cpp`: runs as `check` + `--doc-check`
  (D318); `--out` refuses input sources. Test `CompilerTests.test_doc_json` (golden, `--out`, error path;
  in `conformance-smoke`).

### Step 4 (branch `r3d-crux-doc-4`)

- Carry first (R3d review): Zed tasks cwd / VS Code `findMain` / lens refresh / node note (D285,
  `editor-r3d.md`).
- `src/doc/editor.{hpp,cpp}`: `link_text`, `tag_line`, `editor_markdown(DocComment)` (D286). `src/lsp/docs.*`
  keeps the live line scan (unsaved text, D310), then `parse_doc_comment` over the found lines' span; cache
  entry = parsed comment + Markdown, cut at 4096 bytes as before. No `DocModel` needed. JSON-for-dependency
  docs (D310 second half) not needed yet: dependencies are source, scanned the same way.
- Tests: `test_lsp.py` `test_doc_hover_matches_doc_json` (hover on `geo::shift` of `tests/doc/links`: docs
  == link-rendered JSON `doc` + sections; signatureHelp per-param docs); `crux-doc-tests` `editor_markdown`.

### Step 5 (branch `m-8-doc-md`)

- Carry first: `resolve_link` also tries `<package id>.<path>` (package mode names units that way),
  empty `{@link}` -> "empty doc link", `{@link` inside inline code skipped; package-mode case in
  `test_doc_json`.
- `src/doc/markdown.{hpp,cpp}`: `render_markdown(text, MarkdownOptions{known, require_title})` ->
  `{html, title, error "<line>: <msg>"}`; one function per Converter method, regexes as scans (D321,
  D322). `Converter(require_title=False)` added in build_manual.py for doc text.
- Vectors `tests/doc/markdown_cases.json` (45 cases, 12 errors; expected = Python output). ctest
  `doc-markdown` (fast, `tests/doc_markdown.cpp`) + `SiteTests.test_shared_markdown_vectors`. One-off
  check: all 14 manual chapters render byte-identical in both.
- Step 6 uses it for doc bodies: the site renderer must map `{@link}` to `<a>` before (or around)
  Markdown, since `{@link x}` is plain text to the subset.

### Step 6 (branch `m-9-doc-html`)

- Carry first: `doc_links` carries backtick parity across a paragraph's `///` lines (reset at blank,
  tag line, fence); `repr` escapes control bytes; build_manual.py fails (not ValueError) when a
  link target takes a backtick; 2 new vectors (47).
- `src/doc/html.{hpp,cpp}` `render_site(json, sources)` -> `{path, html}` pages (D323). Parses the
  JSON with `src/lsp_json.cpp` (moved from crux_tool into crux_frontend, limits raised). `{@link}`
  outside fences / code spans -> placeholder `CRUXDOCLINK<n>Z`, `render_markdown`, then `<a>` to the
  link's resolved target (label or `<code>path</code>`). Tags -> sections (Parameters, Returns,
  Fails, Panics, See also, Since). Signatures: identifiers that name a struct / enum / alias
  (same module, then id, then unique name) linked. Badges: `private`, `@target` value, deprecated.
- `cruxc doc FILE --format html --out DIR` writes the pages (source pages = units of the entry
  package, `src/<safe file>.html`, lines `id="L<n>"`); no `--out` = E0005.
- ctest `doc-site` (`tests/test_doc_site.py`, fast): page set, HTML well-nested, unique ids, every
  relative href -> existing page + anchor, link / signature / source targets, badges, raw fallback.

### Step 7 slice 1 (branch `m-10-doc-wrap`)

- Carry first: page stems via `Renderer::claim` (D327; test Foo + foo, `a b.cx` + `a_b.cx`, failing on old);
  `{@link}` as a Markdown link target (`[t]({@link X})`) -> `#` + marker passes the subset, swapped to the
  bare URL inside a tag, anchor in text; marker grows (`CRUXDOCLINKX...`) until the body cannot contain it;
  `cruxc doc --format html` checks protects_input on every page before writing any.
- `crux doc [--out DIR] [--open]` (`src/project_main.cpp`, graph command, no prepare): runs
  `cruxc doc ENTRY --source-plan P --cache-root .crux/compiler --target T --format html --out DIR`
  (default `build/doc`), phase `compiler_doc`; `--open` -> explorer / open / xdg-open, errors ignored.
  `doc_json(program, plan)`: name + version from the plan (D328); `spell_module` = `display_name`.
- `all.html` (every module + item by path), `search-index.js` (`window.CRUX_SEARCH = [[path, kind,
  summary, url], ...]`), `search.js` (~40 lines; prefix then substring, 50 hits, Enter opens first). Header
  search box `#crux-search` starts `hidden` (JS off = no box). Index title shows the version.
- Tests: `test_doc_site.py` (stems, link target, all.html order, local scripts, index rows sorted),
  `test_project.py test_doc_writes_the_site_with_the_manifest_version`; `test_doc_json` now expects
  user-spelled ids (D328).

### Step 7 slice 2 (branch `m-10b-doc-examples`)

- Carry first: `crux doc --open` spawns the opener detached (`open_detached`, POSIX double fork +
  `execlp`, Windows `_spawnlp(_P_DETACH)`), never waits; `render_site` refuses a type item whose id is
  not `module::Name` ("malformed doc JSON: type id ..."; was `std::out_of_range` abort), `source_link`
  uses `find`, `search_index` drops rows without a page (test in `crux-doc-markdown-tests`, hangs /
  aborts on old code).
- `doc_examples(text, span)` (`src/doc/doc_comment.cpp`) scans the block like `parse_doc_comment`
  (same fence toggle + tag rule); `json.cpp` writes `examples[]` per block, schema `1.1` (D330).
- `tests/test_manual.py --doc-json FILE`: `run_doc_json` -> one `Block` per example (`chapter` = file,
  `raw_attrs` parsed per block, work dir = `doc-<sha1 of file, 12 hex>` / line since step 8), same
  `run_group` / `check_block`.
- Tests: `test_manual_selftest.py DocJsonTests` (fixture `tests/manual_fixtures/doc/examples.cx`: 4
  examples, 3 pass + 1 ignored; edited expectation fails at `edited.cx:4`; output fence + runner errors via
  the stub). Golden `tests/doc/links/expected.json` re-recorded (1.1 + empty `examples[]`).

### Step 8 (branch `m-11-doc-std`)

- Carry first: schema 1.1 named in manual ch. 13, this doc, `src/doc/` headers; `--doc-json` work dir =
  12-hex hash of the source path (deep paths broke mkdir / MAX_PATH, `a/b.cx` + `a_b.cx` collided; test
  fails on old); `open_detached` comment says a POSIX `execlp` failure is not seen.
- `check_docs`: units whose module is `std` / `std.*` (internal `.` spelling) get W0700 / W0707 rewritten to
  E0700 / E0707 + " (an error in std)" (D331); manual ch. 13 rows + regenerated `src/diagnostic_index.inc`.
- No `stdlib/` exists yet (ROADMAP R2): the only std tree is the `examples/imports` fixture
  (`std::string`, `std::collection`); every pub item documented, one `@example` each (imports std).
- ctest `doc-examples-std` (`tests/test_doc_examples_std.py`, label fast): `cruxc doc examples/imports/main.cx`
  (any doc error fails), keeps the `std::*` modules of the JSON, runs their examples via
  `run_doc_json(..., module_root=examples/imports)`; 0 examples run = fail. `test_manual.py` gains
  `--module-root DIR` (doc-json only). Shown failing on a dropped field doc (E0700) and an edited expect-exit.

### Phase end (branch `m-phase-end`)

- Carry first: std promotion keyed on the source location (`--std-root DIR`, D332), was any module
  named `std::x` (test_doc_checks: std-named module without the root keeps W, fails on old);
  `test_manual.py` option without a value = usage error exit 2 (was IndexError) + selftest.
- Offline site (Verify step 6/7): `cruxc doc examples/imports/main.cx --format html` -> 15 files; scratch
  checker (every `href` / `src` -> existing file + `id`, search-index urls -> pages, no `http(s)` / `//`
  / CSS `url()` / `@import`, `<script>` stripped -> every item name + summary still on a page, search box
  `hidden`): 149 local links, 0 bad, 0 remote, 12 search rows, 0 missing with JS off. JS-on search = user
  sign-off (no browser launched by agents).
- Perf: `cruxc build --timings` has no doc phase / counter, `checks` has no `docs`; `--doc-check` is
  rejected outside `check` and doc code runs only under it -> 0 cost on build; G7 perf-gate unchanged.
- Step 4 (LSP hover == JSON body) not in this phase end: `src/lsp/` = lane B after R3d.
- Security review (untrusted input = doc text, names, paths in the entry package; JSON fed to
  `render_site`):
  - HTML escaping: html.cpp `escape` on every name / path / summary / badge / signature token / url;
    Markdown escapes text + code, rejects raw HTML tags + images, link targets only `http(s)`, `#`, known
    `.md` (no `javascript:`); `search-index.js` strings via `json_string` (quotes, `\`, control bytes);
    attributes all double-quoted. No change needed.
  - JSON reader: `lsp::parse_json` depth 64, nodes / arrays 2^26, strings 2^28; malformed -> E0005
    (type id check from step 7). Doc JSON is self-produced by `cruxc doc`; limits cover crafted input.
  - Fixed: emphasis quadratic on unclosed `*` / `**` (first failed scan proves none closes; 300k-opener
    test in crux-doc-markdown-tests). Fixed: page stems from JSON names could leave the site
    (`..\..\x`, `C:/evil`): `claim` keeps `[A-Za-z0-9._-]`, no leading dot (test), and `cruxc doc` refuses
    any page path outside `--out` before writing (defense in depth).
  - Source pages: `source_stem` drops `.` / `..` segments, maps other bytes to `_` (step 6). `--out` =
    user path, protects_input keeps `.cx` inputs.
  - `@example` extraction: bounded by the block (linear scan); `test_manual.py --doc-json`: work dir =
    12-hex hash / int line (no traversal), runs example code by design (repo JSON only).
  - Debt: `[[[` link scan quadratic, Windows device-name stems, no example caps (hardening-debt.md).
