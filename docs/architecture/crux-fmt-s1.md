# S1 `crux fmt` in Crux

Lane C (tooling). ROADMAP `## S Self-hosting` S1: byte-identical output vs the C++ formatter on the
whole corpus + fuzz differential; perf >= C++. Order block "Split 2" (3): skeleton on today's features,
grown as each feature lands (dogfood), friction -> `docs/friction-log.md`.

## Problem

`crux fmt` lives in C++ (`src/formatter.cpp` 537 lines, `formatter_config.cpp`, `format_main.cpp`).
S1 = first real Crux program of size: proves the language on a tool with exact, testable output, and
feeds friction into R4-R6 before the compiler port (S2). The formatter cannot wait for generics /
collections / owned text / file I/O; it must start now on what exists and grow with each feature.

## C++ formatter architecture (what is ported)

1. `syntax()`: `lex()` -> tokens + trivia (whitespace, line / block comments, BOM); `parse()` with a
   `SyntaxLayout` sink: the parser records the *logical* token list (splits `>>` / `>=` closers of
   nested generics) and a role per token byte (`Prefix Suffix AngleOpen AngleClose Block Members Enum
   Match List Control Tight`) + type-path spans; AST walk -> `statement_ends` (match / annotation /
   initializer ends that force a line break). Parse error -> no edit.
2. `Formatter`: merges tokens + comments into `Item`s (text, span, role, kind, comment flags),
   bracket matching (`closing[]`), then `render(begin, end, context, multi)` recursive over bracket
   groups: `hard` roles always break; `List` groups break when `flat_width` does not fit `line_width`
   (or per `wrapping` Preserve / Always); `space_between(prev, cur)` = role + text table; trailing
   commas per `commas`; blank lines kept (max 1) from source gaps; comments kept byte-exact.
3. `Writer`: output buffer, column, pending lines / space, indent (tabs / width), newline style
   (D206 auto = first line end outside comments), size budget FMT0001.
4. Safety net: reparse output; `signature()` (token kind:text + comment texts, trailing commas
   ignored) must match the input's, and formatting the output must be a fixpoint; else E0902, source
   unchanged.
5. Config: `crux-fmt.toml` / `.crux-fmt.toml` lookup (`formatter_config.cpp`), CLI (`--check`,
   `--stdin`, `--stdin-filepath`, `--config`, `--format json`) in `format_main.cpp`.

Key fact: roles come from the full parser, so byte-identical output needs the *same role decisions*.
A Crux heuristic role pass (bracket context only) would diverge on generics `<` vs less-than, prefix
vs binary `&` / `-` / `*`, `(` of calls vs control. -> the Crux formatter carries a syntax-shape
parser (recursive descent, no semantics, no AST beyond roles + statement ends). That parser is the
seed of S2's parser (same grammar, grows an AST later), so the work is not throwaway.

## Approach

Port the algorithm, not the lines. Crux-idiomatic shape:

- Data = flat arrays of small structs indexed by `usize` (token / item / role tables), spans into one
  source `Slice<u8>`; no per-token owned text (C++ copies `std::string` per token). Cheaper than C++
  and needs no owned text until the output buffer.
- Stages as pure functions over views: `lex::next(src, at) -> Token`, `layout::parse(tokens) ->
  roles`, `render(items, options, out)`. Interfaces for the two sinks that vary: output (`Sink`:
  fixed buffer today, `String` / file after R5 / R6a) and diagnostics.
- Ownership: the source is borrowed for the whole run; tables are owned (fixed capacity today,
  `ArrayList` after R5); output owned `String` after R5.
- Errors: `fails` results (`LexError`, `ParseError`, `FormatError` with C++ codes FMT0001 / E0902).

## Features today vs needed (main @ a28ca404)

| Need | Today | Lands | Workaround until then |
| --- | --- | --- | --- |
| byte views, structs, enums, match, `fails`, modules / imports | yes | - | - |
| `b'x'` byte literals, `"..".bytes()` | yes | - | - |
| interfaces on concrete types | c2 slice 1 | - | sinks as interfaces from slice 3 |
| arrays of borrowed elements (`StringView[N]`) | E0901 | ? (friction row) | `||` chains of `starts()` |
| `ref struct` (lexer cursor holding the view) | not built | R4 | pass `(src, at)` to free functions |
| generics (`ArrayList<T>`, `Option<T>` helpers) | c3 running | R4c c3-c8 | fixed arrays sized by caller / harness |
| closures (render callbacks) | no | R4d | explicit loops |
| collections + owned text (`String`, `ArrayList`) | no | R5 | fixed-capacity tables, exit-code results |
| files / args / stdin / stdout | no | R6a | harness embeds input as array literals, result = exit code |
| process exit status beyond 0..255 (Linux) | n/a | - | exit 10 + token index, capped |

## Steps (each slice < 1 h, only features on main; each grows when a feature lands)

1. [x] slice 1 `s1-fmt-doc`: this doc; `tools/fmt-cx/lex.cx` token stream (kinds + spans, trivia
   skipped, BOM); `tests/lex_probe.cpp` C++ dump; ctest `fmt-cx-lexer` (34 corpus files equal).
2. [x] slice 2 `s1-fmt-2` (hex constants -> `b'x'` deferred, debt): lexer completeness: trivia stream (kinds + spans, for comments / blank lines), `$"`
   holes with nested literals (port `scan_interpolated` rules), char literal validation, error codes
   E0006 / E0007 / E0100 as `fails LexError`; hex byte constants -> `b'x'`; negative tests (each C++
   lex error -> same code). Corpus: + `tests/fixtures` / manual examples, + `runtime`.
3. [x] slice 3 `s1-fmt-3` (+ slice 2 review: E0002 cap D-C48, git-tracked corpus, probe guard): `layout.cx` syntax-shape parser part 1: declarations (module / import / const / type /
   struct / enum / fn signatures / annotations) -> role table + logical token split (`>>`); C++ side:
   probe dumps `SyntaxLayout.roles` + logical tokens; compare.
4. [x] slice 4 `s1-fmt-4` (+ slice 3 nits): layout part 2: statements + expressions (precedence,
   prefix / suffix, generics `<`, match arms, `T*` / `const T*`); compare roles on whole corpus.
   Statement ends -> slice 5 (D-C82).
5. [x] slice 5 `s1-fmt-5` (+ slice 4 carries, statement ends): `Writer` + `render` with fixed
   output buffer; options default only; differential: Crux output bytes == `crux fmt` output on
   corpus (expected bytes embedded, compared in the program; stdout once R6a lands).
6. [x] slice 6 `s1-fmt-6` (+ slice 5 carries): options (indent, width, tabs, braces, wrapping,
   commas, newline auto D206), signature + fixpoint safety net (E0902); D-C87-D-C89.
7. [x] slice 7 `s1-fmt-7`: tables -> `ArrayList`, output -> `ArrayList<u8>` (D-C249); capacity
   limits dropped (memory `no-arbitrary-limits`), depth caps kept.
8. [x] slice 8 `s1-fmt-8`: real CLI `fmt-cx` exe (files, `--check`, `--stdin`, config lookup); harness reads
   corpus files directly; fuzz differential (C++ `crux-fuzz-formatter` seeds -> both formatters,
   bytes equal or both refuse).
9. [x] perf A/B vs C++ (`crux fmt` on corpus + generated 100k project, paired, host lease); then decide
   swap-in (D-C43 below). [x] slice 9a `s1-fmt-9`: directive text decode, A/B (O2 fmt-cx 0.55-0.62x
   C++ wall), CMake O2 in Release. [x] slice 9b `s1-fmt-9b`: swap-in per D-C261 + cheap D-C258 flags.

Dogfood rule: when a feature lands on main (generics, closures, `ref struct`, collections, I/O), the
next lane C slice uses it in `tools/fmt-cx` at once and logs friction.

## File map

- `tools/fmt-cx/lex.cx` (module `lex`): tokens. Later `trivia`, `layout.cx`, `items.cx`, `render.cx`,
  `writer.cx`, `options.cx`, `main.cx` (CLI after R6a). Crux project (not `src/`): built by `cruxc`.
- `tools/fmt-cx/main.cx` (module `fmt_cx`, slice 8): the CLI; CMake target `fmt-cx` builds
  `fmt-cx.exe` with the in-tree `cruxc` (ALL).
- `tests/lex_probe.cpp` (`crux-lex-probe`): C++ token dump; grows `--roles` (slice 3).
- `tests/test_fmt_cx.py`: harness (`<cruxc> <probe> <workdir> [files]`), ctest `fmt-cx-lexer` (fast);
  `--render` / `--cli` / `--fuzz` drive the exe (ctest `fmt-cx-render`, `fmt-cx-cli`, `fmt-cx-fuzz`).

## Verification plan

- Per slice: C++ dump == Crux result on the corpus (`tests/formatter/*.cx`, `examples/*.cx`, std,
  `tools/fmt-cx` itself; grow to every `.cx` in repo).
- Formatter slices: byte-identical output vs C++ `crux fmt` on corpus, every option combo in
  `tests/formatter`; safety-net cases (E0902) refuse the same inputs.
- After R6a: fuzz differential (seeded mutations, both refuse or bytes equal); HX phase owns depth.
- Perf: Release, paired, `scripts/host_lease.py`, CPU time; budget >= C++ (S1 line).

## Bootstrap / build integration

- Built by the in-tree `cruxc` (stage0 C++) at test time: harness copies `tools/fmt-cx/*.cx` beside
  a generated `main.cx` per corpus file, `cruxc build`, runs it. No CMake build of Crux sources yet
  (no stable exe until R6a I/O). After R6a: CMake `add_custom_command` builds `fmt-cx.exe` from
  `tools/fmt-cx/main.cx` with `$<TARGET_FILE:cruxc>`; ctest runs it vs `crux fmt`.
- `crux fmt` keeps the C++ path until slice 9 passes; swap = `crux fmt` execs / links the Crux one
  (D-C43). C++ formatter stays as the differential oracle until S6.

## Calls

- D-C42 (slice 1): harness embeds source + expected C++ triples as array literals, result via exit
  code (0 ok, 1 / 2 length mismatch, 10 + index first mismatch, capped 210); no file / stdin I/O until
  R6a. Alternative (C++ host calling exported Crux) rejected: `export C` not built.
- D-C43 (open, slice 9): swap-in policy for `crux fmt` once Crux output == C++ and perf >= C++:
  default = `crux fmt` runs the Crux formatter, C++ kept as test oracle until S6.
- D-C44 (slice 1): formatter keeps a syntax-shape parser (roles + statement ends) instead of a
  bracket heuristic: byte-identical output needs the C++ parser's role decisions; it seeds S2.
- D-C45 (slice 2): lex errors = `.invalid` piece carrying `error` (C++ code number, E0007 -> 7) +
  the C++ diagnostic span, not `fails LexError`: keeps `piece` / `next` pure + streaming, and every
  scan helper returns a plain `Scan` struct (no `try` at each recursive hole / literal call). A
  `fails` wrapper can sit on top once the layout parser wants it.
- D-C46 (slice 2): C++ E0002 (`$"` nesting over the stack-derived `depth_limits().nesting`) not
  ported: host-dependent limit; Crux recursion has no cap yet (harness skips E0002 inputs, debt).
  Superseded by D-C48.
- D-C48 (slice 3): `$"` nesting cap = fixed `lex::max_nesting` 32 (deeper -> `.invalid` error 2,
  span = the `$"`, C++ E0002 shape). Fixed, not stack-derived: Crux has no stack-size query; 32 is
  under the C++ Windows main-thread limit (42), so corpus inputs C++ accepts stay accepted. Harness:
  C++ E0002 input -> Crux error 2, span not compared (limits differ). Depth 33..42 = Crux rejects,
  C++ accepts (no corpus case).
- D-C49 (slice 3): layout part 1 skips what it does not parse yet (function bodies inside the
  `{` Block mark, const / global initializers, array lengths) by bracket depth and records the
  ranges; the differential compares C++ roles + splits outside those ranges only. Part 2 replaces
  each skip with the real statement / expression parse and drops the filter.
- D-C50 (slice 3): parse errors are not ported: `Layout.failed` = 1 (parse) / 2 (table full), no
  code / span, no recovery; files the C++ parser rejects are skipped by the layout differential.
  The formatter refuses to edit on any parse error, so only accept / reject must match (slice 5).
- D-C80 (slice 4): one nesting counter `layout::max_depth` 256 for every type level, `[N]` / `*`
  suffix, expression, statement and block (C++ `Guard`); deeper = `failed` 3. C++ derives its cap
  from the stack (~42 on a Windows main thread), so depth 43..256 = C++ E0002, Crux accepts (no
  corpus case). C++ `tree_limit` (expression tree depth of long binary chains / dotted names) not
  ported: chains are loops in both parsers, Crux accepts what C++ refuses there (debt).
- D-C81 (slice 4): D560 scan memo = sorted verdict table (`max_verdicts` 4096, binary search) +
  open candidates of one scan (`max_open` 1024, front / back indices = the C++ deque); overflow =
  `failed` 2 (refuse, never a wrong role); fixed tables until R5 (slice 7; done D-C249).
- D-C82 (slice 4): statement ends (match / annotation / initializer ends that force a break) not
  produced yet: C++ computes them from the AST walk, the probe does not dump them, and only the
  Writer (slice 5) reads them -> slice 5 adds probe `e <byte>` lines + the Crux side together.
- D-C83 (slice 5): render differential = default options only (`crux fmt --config <empty>`); the
  expected output is embedded and compared in the program (no checksum: an exact first-mismatch
  line in the exit code is cheaper to debug). `crux fmt` E0902 inputs are skipped until the
  safety net (slice 6; none in the corpus today); `deep-interpolation.cx` = Crux cap refusal
  (D-C48, `CAP_REFUSALS`), C++ formats it on its bigger frontend stack.
- D-C84 (slice 5): Writer tables fixed (`max_items` 16384, `max_output` 128 KiB, render nesting
  512) on the 1 MiB main stack (~400 KiB `Format` + ~260 KiB `Layout`): Crux has no global
  storage yet (E0901 "active global variable storage"); overflow refuses (`failed` 2) -> R5
  slice 7 drops the caps (done D-C249). R4d d2: `max_output` 192 KiB (`layout.cx`
  itself formats to ~130 KiB under `combo-wide-always`; `cap-output` snippet 200 KB).
- D-C85 (slice 5; **fixed both `fmt-dc85`**): annotation statement ends follow C++ exactly. Slice
  5 C++ walked only imports / functions / structs / enums / consts / globals / aliases, so
  `@target` on an interface or on an impl without methods forced no break after `)`; Crux was kept
  bug-compatible. User 2026-11-22 "fix in both": C++ `statement_ends` walk now covers
  `module.interfaces` + `module.implementations` (b390ee91, probe copy too; `test_formatter`
  `test_target_annotations_break_on_interfaces_and_impls`, fails on old code), Crux
  `layout.declaration` keeps every declaration's ends (399ce8e4; snippet `annotation-ends`).
  No tracked `.cx` changes format (no annotated interface / impl in the repo).
- D-C86 (slice 5): probe `e <byte>` = a copy of the formatter's file-local `statement_ends` walk
  in `tests/lex_probe.cpp` (src/ stays untouched), dedup'd (methods repeat impl ends).
- D-C87 (slice 6): option matrix (11 sets: each option non-default once + 2 combos) compares
  length + a polynomial hash mod a 32-bit prime inside the one program per corpus file (default
  options keep the exact byte compare): 12 embedded outputs do not fit the 1 MiB stack and 12
  builds per file cost ~12x ctest time. Exit 230 + set index names the failing set.
- D-C88 (slice 6): safety net = `writer::safety_net` after `format`: copy output + source splits
  into a caller-owned `Check` (132 KiB, fixed until R5), `format` the copy again into the same
  `Layout` / `Format`, then signature (logical tokens via `lex::piece` + splits, comments / BOM by
  text, `,` before a closer skipped, as C++ `signature`) and fixpoint bytes. Refusal `failed` 6
  (E0902); a cap the reformat hits keeps its own code (2 / 3 / 5), so caps never read as E0902.
- D-C89 (slice 6): `Format.failed` codes: 5 = `$"` nesting cap (layout reports lex E0002 as 5),
  6 = E0902, 7 = E0005 (widths outside indent 1..16 / line 40..240; enum fields cannot be
  invalid). Forced trips test the public `safety_net` on a corrupted output (signature, fixpoint,
  reparse), no test hook inside `format`.
- D-C249 (slice 7): growable tables = `ArrayList` storage + the old `*_count` / `len` field as
  live length (`layout::room` grows one slot before a write at `count`; a reset only zeroes
  counts, so the safety-net reparse reuses storage and every index loop stays as in C++).
  Output = `ArrayList<u8>`, not `String`: the Writer copies source spans byte by byte and
  `String` has no byte append (only validated `StringView` / `char`); CLI (slice 8) converts
  once via `String.from_utf8`. `failed` 2 (table overflow) retired; caps left = depth
  (`layout::max_depth` 256, `writer::max_groups` 512, `lex::max_nesting` 32 D-C48).
- D-C258 (slice 8): `fmt-cx` CLI scope = the C++ `crux fmt` human CLI (FILE / DIR / `@LIST`,
  `--check`, `--stdin` + `--stdin-filepath`, `--config`, same messages + exit codes 0 / 1 / 2,
  same walk skips, `crux-fmt.toml` walk-up); left out: no-operand package discovery (refused
  FMT0001: needs the manifest reader), `--format json` (refused), full TOML (subset: `key =
  value`, `#` comments, integers, booleans, strings without escapes; else FMT0001), source size
  cap, source-changed-meanwhile recheck, diagnostic positions (refusals print `E0902` / code
  lines, no line:col). Output goes out as bytes (no `String.from_utf8`, D-C249 note superseded).
- D-C259 (S1.8b): split in two slices. Slice 1 = type forms (`extern C fn(..)`, pointer type
  args) + gap sweep fixes; slice 2 = built-in annotations (`@layout::*`, `@link::*`,
  `@build::*`: C++ H3.1a registry, attach rules, argument checks), after which the bind-c
  goldens join the render corpus. fmt-cx mirrors the C++ parser, not the spec, where they differ
  (spec 14 names params in `extern C fn(context: void*?, ..)`; C++ refuses, so fmt-cx does).
- D-C260 (S1.8b slice 2): fmt-cx mirrors the C++ formatter's line ends: only `@target`
  conditions end a line (`target_conditions` spans); built-in directives do not, so
  `@link::name("type")` + newline + `pub extern C fn ..` joins one line under both formatters
  and the bind-c golden layout is not fmt-stable (bind-c keeps its own layout). Alternative
  (user call): C++ + Crux end a line after a top-level directive stack (field stacks stay
  inline), then bind-c output == `crux fmt` output.
- D-C261 (slice 9a, settles D-C43 default; built in slice 9b): perf condition met (O2 fmt-cx 0.55-0.62x
  C++ wall, PERFORMANCE.md S1 slice 9), so `crux fmt` runs `fmt-cx` from beside `crux` (same
  dir, spawned with the arguments; output / exit code passed through). C++ path stays in-tree
  as the differential oracle (until S6) and serves what fmt-cx lacks: `--format json`, no-operand
  package discovery, and every fmt-cx exit 2 (re-run under C++ so refusals keep C++ line:col
  diagnostics; fmt-cx applies no edits before a refusal). Stdin mode: `crux` reads stdin once and
  hands it to fmt-cx through a file, so the C++ re-run sees the same bytes. Oracle switch:
  `CRUX_FMT_ENGINE=cxx` (tests / harness). Missing `fmt-cx` beside `crux` -> C++ path silently;
  `CRUX_FMT_ENGINE=crux` turns any fallback into FMT0002 exit 2 (stage-install proves the engine).
  LSP format-on-save keeps the in-process C++ `format_source` (no spawn per keystroke-save;
  output identical by the differential). Alternative (user call): remove the C++ CLI path now
  and port json / discovery / diagnostics to fmt-cx first.
- D-C263 (slice 9b): `fmt-cx` stays inside the CMake `BUILD_TESTING` block and has no install
  rule, so a packaged `crux` (no `fmt-cx` beside it) formats with the C++ path; dev / test trees
  run fmt-cx. Packaging it needs the in-tree `cruxc` + std at configure time even without tests.
  Alternative (user call): build `fmt-cx` in every configuration and `install(PROGRAMS ..)` it
  next to `crux`. Flipped in S1.9b slice 2 (lead default, ROADMAP S1.9b): every configuration
  builds fmt-cx and installs it to `bin/` beside `crux`; ctest `stage-install` checks a staged
  install.
- D-C285 (S1.9b slice 2): `string::split` and fmt-cx `StringView` text wait for D557 (StringView
  values carry no loans). Today a `StringView` made from a `Slice<u8>` is transient (only a call
  argument / `try` operand), a `ref struct` holding `StringView` fields can not name them in
  `from` (E0204 "must name a borrowed input"), and a plain struct can not hold them (E0204), so
  a borrowing `Split` iterator yielding `StringView` pieces can not be written, and validated text
  can not be bound as a `StringView` local / passed on (test harnesses call `layout::parse(&src)`
  with bytes). Both stay bytes until lane A gives StringView loans. Alt: `split` yielding byte
  ranges now (not Rust parity), or an owned `String` text. Lifted by D776 (StringView loans), done
  in slice 3 (D777).
- D777 (S1.9b slice 3, lead default, user-overridable): `string::split(text, sep): Split from text,
  sep` is a free function (R5c.1 flips it to `text.split(sep)`), `Split` a `ref struct impl Iterator`
  with `Item = StringView` borrowing `text` only (`next ... from self.rest`). Rust `str::split(&str)`
  parity for non-empty `sep`; an empty `sep` stops the program (`split: empty separator`, Rust splits
  between scalars: a `chars` iterator is the right tool). fmt-cx lexer / layout / writer take the
  source as `StringView`; raw file / stdin bytes become text only through `writer::format_bytes`
  (`check_utf8` first, else E0001). Alt: Rust's scalar-split on an empty pattern.
- D-C284 (S1.9b): std can not declare methods on built-in types (`fn u8.m` / `fn StringView.m`
  are E0100 `Self`; R5c.1), so the S1.9b std helpers are free functions named after Rust:
  `slice::eq / starts_with / ends_with / find<T: ops::Eq>`, `string::starts_with / ends_with /
  find` on `StringView`, `std::ascii` `is_alpha / is_digit / is_hexdigit / is_alphanumeric /
  is_whitespace / to_lower / to_upper` (like `collection::equal`, D835). Flip to methods
  (`b.is_ascii_digit()`, `text.starts_with(..)`) in R5c.1. Alt: wait for R5c.1 first.
- D-C47 (slice 2): differential corpus = every `.cx` in the repo (minus `.git`, `.claude`,
  `third_party`, `build*`) + 44 inline snippets; files C++ rejects are negative cases (code + span
  must match), so fixture rejects (`char-rejects.cx`, `editors/.../invalid.cx`) count too.

## Notes

### slice 1 (`s1-fmt-doc`)
- `lex::next(src, at)` is pure (no cursor struct: `ref struct` not built); caller feeds `t.end` back.
  `.invalid` kind = where C++ reports a lex error (no codes yet, slice 2).
- `$"` scanning skips holes by brace depth; nested text literals inside holes are not scanned
  (corpus has none) -> slice 2. Raw literal close-quote rules match `scan_raw_text`.
- Corpus: 34 files, 7.7k tokens, all equal (kind + start + end, End token included).

### slice 2 (`s1-fmt-2`)
- Review nits first: unterminated `/*` fails at its opener; `$"` `\` + CR/LF = E0007.
- `lex::piece(src, at)` = token or trivia piece at exactly `at` (whitespace / line / block
  comment / BOM kinds 8-11 = 8 + C++ `Trivia::Kind`); `next` = `piece` skipping trivia.
  `check_utf8(src)` = C++ `Source::validate` E0001 (run before lexing).
- Errors (D-C45): E0001 / E0006 / E0007 / E0008 / E0009 / E0100 with C++ spans. Ported:
  `scan_raw_text`, `scan_plain_text`, `decode_text` escape checks, `decode_raw` shape checks
  (D561 lone CR), `scan_char_literal`, `scan_hole` + `scan_interpolated_body` (recursive: nested
  `$"`, text, char, comments, brackets, format text in holes). Not ported: E0002 (D-C46); C++
  E0901 branch unreachable (`"` always lexes as text).
- Probe prints tokens + trivia merged in source order, or `error <code> <start> <end>`.
- Corpus (D-C47): 66 repo files + 44 snippets (7 ok, 37 err); 21218 pieces equal; 42 error
  cases equal code + span; `deep-interpolation.cx` skipped (E0002). Harness ~3.5 s, all cores.

### slice 3 (`s1-fmt-3`)
- Slice 2 review first: `lex::max_nesting` 32 -> error 2 (D-C48; hostile `$"{` x 20000 was a
  stack overflow 0xC00000FD, now E0002; `deep-interpolation.cx` checked, code only); corpus =
  `git ls-files` (untracked / ignored .cx never count); probe guards empty diagnostics on Stop.
- `tools/fmt-cx/layout.cx` (module `layout`): `parse(src, &mut Layout)` = C++ `Parser::module`
  declaration grammar: module / import (`as`) / `@target::..(..)` annotations / `pub` / `inline`
  / const / type alias / enum (payload variants) / struct / interface (assoc types, requirement
  signatures) / impl (assoc types, methods) / global var / let / drop / unsafe / fn signatures
  (generic params with bounds + `const N: T`, `var` params, `:` result, `fails`, `from`), types
  (`&` / `&mut` / `own` / `(T)` / paths / `Self.X` / `Result` / `Slice` / `SliceMut` / type
  args incl. negated literal args / `[N]` suffixes / `?`). Roles: Prefix (`&`, `@`, `-` arg),
  Suffix `?`, AngleOpen / AngleClose, Block (body `{`), Members, Enum, List (params `(`, variant
  `{`), Tight (`[`, annotation `(`). `close_angle` splits `>>` / `>=` / `>>=` (split byte list).
  `mark` = `SyntaxLayout::mark` (sorted, later mark on a byte wins).
- Probe `crux-lex-probe --roles <file>`: `r <byte> <role>` + `s <byte>` (logical token starting
  where no lexer token starts) or `error <code> <start> <end>` on a lex / parse error.
- Type nesting cap `layout::max_depth` 256 (`failed` 3; every type recursion passes
  `type_head`): C++ E0002 inputs (`& ` x 3000, deep `$"`) must be refused by Crux too (without
  the cap Crux accepted the 3000-deep type).
- ctest `fmt-cx-layout` (`test_fmt_cx.py --layout`): 58 corpus files + 4 declaration snippets
  match (1906 C++ roles total, compared outside skips, D-C49) + 2 deep inputs refused; 10
  C++-rejected files skipped (D-C50). Mutation check: params `(` List -> Tight fails 55 of 58.
- Not yet: statement ends (annotation ends belong to part 1 but need the item merge, slice 5),
  `type_paths` (LSP only, formatter does not read them).

### slice 4 (`s1-fmt-4`)
- Slice 3 review first: `$"` cap `>=` (exactly 32 levels; Crux-side tests `cap-32` / `cap-33`);
  layout as strict as C++ on declarations: `@target` namespace / predicate / Text argument,
  reserved words never identifiers (C++ `reserved_word` list), `Self.X` only on the one-segment
  `Self`, `.` after a type path refused. The reserved list is one word string + loop: a 45-term
  `||` chain hit the C++ expression depth cap (E0002) and made `layout.cx` itself unformattable.
- Ported `Parser::expr` (precedence 1-11, `??` right-assoc, prefix `& * - -% + ! ~` Prefix, `move`,
  `try`, `.variant` Prefix + `{` List, `new T<..> {` List, `[..]` / `[v; n]` List, `{` initializer
  List after a name when `named`, call `(` List, index `[` Tight, `as` type with `in_cast` = no `*`
  suffix (D591), member / dotted names), match (`{` Match, arms `_` / `ok(` Tight / `err(` /
  literal + `..=` + `|` / `.v {` List, block or expr bodies; a statement match with block arms
  ends the expression), `block` / `simple` / `stmt` (`(` Control for if / while / for; `if let`
  without named initializers; `unsafe {`; assignment ops; C++ `later` words refused).
- Types gain H2.1a raw pointers: `const` + `*` suffix (Suffix) per level, `(const T*)?` rule,
  repeated `?` / suffix after `?` / `<` after a type refused. Array lengths parse as expressions.
  Main's H2.1a review carries ported after rebase: `T*=` splits into `*` Suffix + `=` (shared
  `split_first`, a logical split like `>>`), `(` in a cast type clears `in_cast` (`as (u8*)`).
- D560 scan (`type_arguments_follow`) ported token for token over a re-lexing cursor; each scan
  decides every `<` it opens (memo D-C81), so `a < b, c < d, ...` stays linear.
- `$"` holes have no roles (C++ parses holes with a null layout sink): the literal is one atom.
- Skips (D-C49) removed: `fmt-cx-layout` compares whole files. 59 corpus files + 7 snippets match
  (3616 C++ roles), 17 refusals (6 deep: type / expr / prefix / block / pointer / `$"`; 11
  `reject-*` C++-rejected shapes, Crux `failed` too), 10 C++-rejected corpus files skipped (D-C50).
  Mutation check: `while (` Control -> List + D560 verdict "any" -> 15 of 82 fail.

### slice 5 (`s1-fmt-5`)
- Slice 4 carries first: D560 verdicts behind the parser dropped before each scan (cap bounds one
  scan); calls only on a name / member (C++ E0901 indirect calls refused: `a[0](1)`, `f()(x)`,
  `.v(1)`); `(a)` returns the inner shape (`(a) { x: 1 }`, `(a).b` as C++). `layout.ends` =
  statement `match` `}` ends + `@target` `)` ends (D-C85); probe `e` lines compared by
  `fmt-cx-layout` (exit 11). 87 layout cases pass (+ `statement-ends`, 3 `reject-indirect-*`).
- `tools/fmt-cx/writer.cx` (module `writer`): `format(src, &mut Layout, &mut Format)` = C++
  `format_source` minus safety net. Items = `Item { start, end, closing, info }` (info = role |
  kind << 4 | flags: comment, line comment, statement end, has newline, opener, closer); texts are
  source spans (line comments end before trailing `\r`). Bracket matching via a linked stack in
  `closing` (no extra table). Writer = C++ `Writer` field for field (pending lines / space,
  `line_ends`, indent 4, width 100); "output empty" = `len == base` (BOM written first, C++
  prepends it after). D206 newline auto from the first whitespace `\n` / line comment end.
- ctest `fmt-cx-render` (`test_fmt_cx.py --render <cruxc> <crux> <work>`): 101 cases byte-equal
  (106 KB output: corpus + layout snippets + 5 `render-*` snippets: comments / blank lines,
  wrapping, CRLF + pattern signs, BOM, annotation ends), 29 refusals equal (C++-rejected corpus
  files + 17 deep / reject snippets + 3 indirect), `cap-items` / `cap-output` refuse `failed` 2,
  `deep-interpolation.cx` skipped (D-C83). ~13 s with lexer + layout tests (-j 3).

### slice 6 (`s1-fmt-6`)
- Slice 5 carries first: `load-verdicts` layout-only snippet (5000 `x = a < b;`, over
  `max_verdicts` without `drop_verdicts`: exit 7 when the trim is removed); `$"` cap = own code
  (layout / writer `failed` 5), render `CAP_REFUSALS` wants exactly exit 10.
- `writer::Options` = C++ `FormatOptions` (enums `Braces` / `Wrapping` / `Commas` / `Newline`,
  `defaults()`), `Format.options` read by `format`: indent width + tabs (one tab per level, column
  still counts `indent_width`), line width, next-line braces on hard groups, preserve / always
  wrapping on lists, multiline trailing commas (item flag `is_extra_comma`, C++ `extra_commas`,
  repeat literals skipped), newline lf / crlf over D206 auto. Width validation = E0005 (`failed` 7).
- Safety net `format_checked` / `safety_net` (D-C88): C++ E0902 inputs in the render corpus now
  must refuse with `failed` 6 (none today; the slice 5 skip is gone).
- ctest `fmt-cx-render` (110 ok): 74 files x 12 option sets equal `crux fmt` (+ `render-options`
  snippet: multiline commas on enum / commented list / nested closer / repeat literal, preserve,
  next-line braces), 29 refusals, 2 caps, 3 forced trips (`net-signature`, `net-fixpoint`,
  `net-reparse`), 2 E0005 option refusals; mutating the tab pad fails `tabs` (exit 232).
- Friction: enum `==` is E0102 ("operator requires numeric operands") -> `match` helpers
  (`next_line_braces`, `multiline_commas`).

### D-C85 fix (`fmt-dc85`)
- C++ + Crux annotation ends on interfaces / method-less impls (D-C85 Calls); writer.cx unreachable
  trailing returns after `while (true)` dropped (checker accepts; slice 6 review nit).

### c-fmt-generics
- Layout: `raw_address_follows` (C++ D595 token set: `mut`, non-keyword word, operand keyword, number / char /
  text, `*`; float = borrow as in C++) and `T.Name` via `type_parameter` (word after `<` / `,` / `const` in
  `params_start..params_end`, set per `signature`, cleared after fn / impl method bodies = C++
  `type_parameter_names`). `T*` / `const T*` / `T*?` / `never` / generic decls / instances / aliases already matched.
- C++ formatter correct on all new forms (no fix). Fixture `tests/formatter/generic_types`; fmt-cx-render 123 ok
  (38 refused), layout 98 ok, lexer 123 ok.

### c-fmt-generics2
- `type_parameter` counts only depth-1 words (C++ matches `g.name`; nested words unreachable today). Interface
  requirements clear `params_end` after their signature, as `src/parser.cpp` now clears `type_parameter_names`
  (snippet `reject-requirement-param-dot`, failed on old: C++ accepted). Byte-equal render kept.

### c-static-assert-ed2
- `parse` takes a module-level `static_assert(c, "m");` as an expression + `;` (C++ `Parser::module`; fixture
  `static-assert-offset-of` failed on old: exit 6 = Crux refused). `offset_of<T>(.s.b)` needed no change (leading-dot
  + member, as C++). Fixtures `static-assert-offset-of`, `generic-impl-bound` byte-equal; annotated static_assert
  differs (debt row).

### slice 7 (`s1-fmt-7`)
- Layout `marks` / `splits` / `verdicts` / `open` / `ends`, Writer `items` / `out`, safety-net `Check`
  `out` / `splits` = `ArrayList` (D-C249). `max_marks` / `max_splits` / `max_verdicts` / `max_open` /
  `max_ends` / `max_items` / `max_output` gone; ~660 KiB fixed `Layout` + `Format` off the main stack.
- Generic helper `layout::room<T: Copy>(&mut ArrayList<T>, count, blank)` + `collection::as_slice<u8>`
  for the safety-net views: no friction (ArrayList `[]` read / write / field access through `Index`).
- Harness: `cap-items` / `cap-output` (refused `failed` 2) -> `load-items` (> 16384 items) /
  `load-output` (200 KB) formatted == `crux fmt` x 12 option sets; layout `load-tables` (1000 `>>=`
  splits, 4200 statement ends, 12403 roles, 1200 `<` open in one scan) == C++ roles.
- ctest: lexer 178 ok, layout 169 ok (20817 roles), render 205 ok (522 KB output, 56 refused);
  `deep-interpolation.cx` stays a D-C48 depth-cap skip. Render ~29 s (-j 3 with lexer + layout).

### slice 8 (`s1-fmt-8`)
- `tools/fmt-cx/main.cx` (~800 lines): args via `env::args` (`OsString` bytes), files gathered as
  one byte blob + `Entry` spans (absolute, `normalize`d), per-directory insertion sort by name
  (separators low = C++ `std::set<fs::path>` order), skips hidden / `third_party` / `vendor` /
  `build*` dirs + links (`read_dir` kinds), config walk-up cached per directory, all inputs
  formatted before any `fs::write_atomic` (only changed files), stdin via `io::read_to_end`, stdout
  via `io::BufWriter`. `main(): i32 fails io::Error` wraps `run(): i32 fails Stop` (exit 2 needs
  catching: `main fails` exits 1, friction log).
- Fuzz find fixed: layout accepted assignment to a non-place (`a + b += 1`, C++ E0106); new
  `shape_place` (deref / index) + check in `simple` (snippets `render-assign-*`).
- Harness: `--render` now runs the exe per file x 12 option sets (no generated wrapper; NET_TRIPS /
  BAD_OPTIONS keep generated programs for internal hooks); `--cli` 27 checks (stdin, check exit
  codes, walk skips, nested config == `crux fmt`, mtime kept, `@LIST`, errors); `--fuzz` 53 seeds
  (`crux-fuzz-formatter` replay dirs) x (1 + 24 seeded mutants) = 1325 inputs, 0 mismatches
  (2 D-C48 cap skips).
- ctest: render 239 ok (720 KB, 64 refused) ~27 s, cli ~3 s, fuzz ~18 s, lexer / layout unchanged.
- Left (slice 9 / HX): D-C258 omissions, perf A/B vs `crux fmt` (slice 9), fuzz on option sets.

### S1.8b parse gaps (`s1-8b-parse-gaps`, slice 1)
- `type_atom`: `extern C fn(..)[: R]` (other ABI word / no `fn` refuse, C++ E0608 / E0003).
- D560 scan: H2.3a `*` branch (a postfix pointer only before `>` `>>` `,` `*` `?` `[` `)`),
  `const` pointee after `<` `,` `(`, result colon only at `parens >= 0`: `transmute<void*>(x)`,
  `size_of<const u8*>()`, `g<i32*?, u8*[2]>(1)` now type args, as in C++.
- Gap sweep (C++ parser vs fmt-cx): chained comparisons refuse (E0004, `a < b * c > (d)` is
  one), `inline` / `noinline` before a non-fn refuse (E0003), `distinct D: T;` parses. Both
  refusal fixes formatted on the slice 8 exe (shown).
- io.cx: R6a.4f workaround reverted, the hook takes `extern C fn()` (no `memory::transmute`,
  `import std::memory` gone); runtime/stdout.c already typed `void (*)(void)`.
- Tests: render snippets `render-extern-c-fn`, `render-pointer-type-args`, `render-distinct`,
  `reject-extern-*`, `reject-chained-*`, `reject-inline-const`; render 250 ok (69 refused),
  fuzz 1325 inputs 0 mismatches; io tests 13, std-os-fault, link-size pass.
### S1.8b slice 2 (`s1-8b-s2-annotations`): built-in directives
- `annotations` reads the whole `@` stack like C++ `target_annotations`: `@target` keeps its
  path (line end); a reserved non-target namespace goes to `builtin_annotation` (registry
  lookup E0801, repeat E0803, one argument: number via `literal_number` (u64, `_`, `0x` /
  `0o` / `0b`), text, const path `m::N`; E0802 argument checks by kind). The registry is one
  row string + `directive_row` (attach targets, effective targets, argument kind), copied
  from src/annotations.cpp; a new C++ row = one name + one `match` arm.
- Attach: module loop classifies the declaration by its first tokens (`directive_target`,
  C++ `directive_attachable`: struct / c struct / c union / let-var / extern C let-var /
  extern-export C fn) and refuses rows that do not attach or have no effect there yet (D695
  `pending`: `align` on statics, `cb_element`, `gpu("hlsl_cbuffer")`); `@link::name` on a
  plain `let` refuses. Field stacks: directives only (`@target` E0122), `@layout::vec` only
  in a `@layout::gpu` record. Expressions: `@build::embed` / `embed_text` (`Parser::embedding`).
- Gap fixes: `export C let` (C++ E0610), `extern Rust fn` declaration (E0608) refuse.
- Render corpus takes git-tracked `*.cx.golden` (bind-c outputs): both == `crux fmt` x 12
  option sets. Render 272 ok (87 refused), fuzz 1325 inputs 0 mismatches.
- Refusal sweep: the 69 refused before = 44 `reject-*` / cap snippets + 25 corpus files C++
  refuses too (15 editors/vscode scope fragments without `module` or with lex errors on
  purpose, bind-c `sdk_main.cx` template with a `LAYOUT_CHECKS` placeholder, 9 fuzz reject
  regressions). No fmt-cx-only refusal is left (the render check fails on one). After: 87 =
  those 69 + 18 new `reject-*` snippets.
- Left: D-C260 user call; escaped `@layout::gpu` choice spellings (debt).
### slice 9a (`s1-fmt-9`): directive decode + perf A/B
- S1.8b s2 nit: `lex::text_equals` decodes a plain text like C++ `decode_text` (escapes, `\u{..}`)
  and compares; `$"` directive / `@target` texts refuse (E0007), `@layout::gpu` escaped spellings
  accept, `@target` values checked (E0121). Snippets `render-directive-escapes`,
  `reject-link-interp`, `reject-gpu-interp`, `reject-link-escape`, `reject-target-value`,
  `reject-target-interp`.
- Fuzz: formatter-only seed dir tests/fuzz/fmt (directive stacks), appended after the shared
  seeds so their fixed-RNG mutants stay the same: 54 seeds, 1350 inputs, 0 mismatches. A reroll
  (per-seed RNG) finds 3 / 1350 mismatches, all `$"` hole contents fmt-cx does not parse (debt, HX).
- Perf A/B (PERFORMANCE.md "S1 slice 9"): Release, `--check`, paired, lease: corpus 134 files
  154 -> 84 ms (0.55), 100k project 839 -> 519 ms (0.62); O0 fmt-cx 2.22x slower -> CMake
  `fmt-cx` gets `--release` in Release configs (`COMMAND_EXPAND_LISTS`: Debug passes no empty
  arg). No hot-spot work needed (budget >= C++ met).
- Swap-in design settled: D-C261; built in slice 9b.
- Left (slice 9b): swap-in per D-C261 (`crux fmt` spawns fmt-cx, C++ fallback for json /
  discovery / exit 2, stdin via file), cheap D-C258 flags (`-` stdin alias, `--help`, `--format
  human`, source size cap, changed-meanwhile recheck), test_formatter.py via the Crux engine,
  S1 phase end G3.

### slice 9b (`s1-fmt-9b`): swap-in + D-C258 flags
- `crux fmt` (src/format_main.cpp `run_fmt_cx`) parses its arguments as before (C++ messages for
  bad flags, `--help` from C++), then, unless `--format json` or no operand, spawns
  `fmt-cx[.exe]` from `executable_path()`'s directory via `capture_process`; exit 0 / 1 ->
  captured stdout / stderr copied out, anything else -> C++ path. Stdin is read once (`input()`)
  before the spawn; `capture_process(.., input)` writes it to a tmpfile and dup2s it onto fd 0
  for the child; the C++ re-run formats the same string.
- `CRUX_FMT_ENGINE=cxx` = oracle path: `tests/test_fmt_cx.py` sets it process-wide, so render /
  cli / fuzz still compare fmt-cx against C++. `test_formatter.py` (ctest `formatter`) runs the
  default engine = fmt-cx for every human-mode call.
- Found by test_formatter via fmt-cx: fmt-cx accepted `fn[move y]() {}` with no `y` in scope
  (C++ `local_names`, E0100). layout.cx now keeps `locals` (params, let / var, `if let name`,
  closure params; truncated at block / closure end) and refuses unknown, twice-captured and
  parameter-shadowed captures (snippets `render-capture-scopes`, `reject-capture-*`).
- fmt-cx: source / stdin size cap (`INT32_MAX - 1`, FMT0001, C++ text) and write-mode recheck
  (every input re-read == bytes formatted before any write, FMT0002). `-`, `--help`, `--format
  human` were already in (slice 8).
- `--cli` gains `check_swap`: stub fmt-cx (prints `stub`, exit 1) beside a copy of crux proves
  the spawn for files + stdin; `--format json`, engine=cxx and a missing fmt-cx take C++;
  refusals (file + stdin) show C++ `file:2:` diagnostics. Render 286 files 0 failed (97 refused),
  fuzz 1350 inputs 0 mismatches, cli 0 failed.
- D-C263: fmt-cx is built only in BUILD_TESTING trees and not installed.
- Left (HX): `$"` hole sub-parse (debt row S1 s9), recheck / size-cap tests, install rule.

### S1.9b slice 1 (`s1-9b-clean`): std helpers + fmt-cx sweep
- First: R6a.9g calls renumbered D-C280..D-C283 (D-C276 clashed with R6a.9f slice 2); source.cpp
  `\u{}` loop reuses `hex_digit`.
- std (D-C284): stdlib/std/slice.cx `eq` / `starts_with` / `ends_with` / `find`, stdlib/std/string.cx
  `starts_with` / `ends_with` / `find` (String's private `slice_equal` -> `slice::eq`), new
  stdlib/std/ascii.cx. Test: conformance `test_std_slice_text_ascii` (Rust parity values, O0 + O2).
- fmt-cx: `same()` gone (`slice::eq`), `starts` / `same_signature` on `slice::`, lex `alpha` / `digit`
  + layout number prefix on `std::ascii`, `0x24` -> `b'$'`; UTF-8 range checks stay numeric.
  `help_text()` = multi-line raw literal, fmt-cx-cli pins the `--help` bytes.
- Check: fmt-cx lexer / layout / render / cli / fuzz pass; Release `--check` over 136 corpus files
  paired 9 rounds old min 85 ms / new min 73 ms (no regression; shared host, wall time).
- Left (slice 2): text as `StringView` after `check_utf8` (lex / layout / writer signatures, bytes only
  for file contents + paths), `string::split` (needs the L1 Iterator protocol), D-C263 build +
  install fmt-cx in every config beside `crux`; R5c.1 then flips the free functions to methods.

### S1.9b slice 2 (`s1-9b2`): ship fmt-cx, split blocked
- First: slice 1 review nits: main.cx `is(bytes, text)` / `takes_value(arg)` helpers replace the
  uneven `slice::eq<u8>(..) ||` chains; stale duplicate `'\x41'` debt row dropped.
- D-C263 flipped: the fmt-cx custom command + `install(PROGRAMS .. DESTINATION bin)` sit next to
  the crux targets, outside `BUILD_TESTING`. scripts/stage_install.py = `cmake --install` into a
  fresh prefix, then staged crux + fmt-cx side by side, staged `fmt-cx --help`, staged `crux fmt
  --stdin` == `CRUX_FMT_ENGINE=cxx` bytes, `--check` exit 1; ctest `stage-install` (fast). A
  Release `BUILD_TESTING=OFF` tree builds fmt-cx at -O2 and stages it (0 failed).
- Blocked (D-C285, friction log 2026-11-24 "StringView carries no loans"): `string::split`
  ref-struct iterator and fmt-cx `StringView` text after `check_utf8`.
- Check: fmt-cx lexer / layout / render / cli / fuzz pass; Release `--check` over stdlib + tools +
  tests/formatter + examples, paired 9 rounds: new min 61.4 ms / old 63.8 ms (A/A 60.9 / 60.0,
  shared host, wall time) -> no regression.
- Left (slice 3, after D557 lift): `string::split` (`ref struct Split impl iter::Iterator`, Item
  `StringView`), fmt-cx text as `StringView` after `check_utf8` (lex / layout / writer + the
  tests/test_fmt_cx.py harness programs).

### S1.9b slice 3 (`s1-9b3`): split + StringView source
- std (D777): stdlib/std/string.cx `split` / `Split` (see Calls); test `test_std_string_split` (Rust
  parity pieces O0 + O2 + RECHECK, empty-separator stop, rejects: String write under a live piece
  E0202, piece of a local String returned E0204).
- fmt-cx: lex / layout / writer `src` parameters are `StringView` (bytes via `src.bytes()`);
  `check_utf8` / `utf8_width` stay on `Slice<u8>` (they establish the guarantee). New
  `writer::format_bytes(bytes, ..)` = `check_utf8` then `format_checked`; main.cx `format_one` uses
  it. The safety-net output view goes through `trusted_text` (format re-validates). Harness programs
  in tests/test_fmt_cx.py wrap the byte array with a `view()` helper; the refuse program calls
  `format_bytes`.
- Check: fmt-cx lexer / layout / render / cli / fuzz pass. Not re-measured: Release perf A/B
  (hardening-debt row).
- Left (slice 4): `word: Slice<u8>` params (`is` / `at` / `eat` / `piece_is` / `text_equals`) ->
  `StringView` (drops the `"x".bytes()` call-site noise), main.cx names / config text as
  `StringView` after validation, `text.split(sep)` (D778) for the config / response-file line loops.

### S1.9b slice 4 (`s1-9b4`): word params + validated main.cx text
- fmt-cx `word` params (layout `at` / `eat` / `need` / `mark_need` / `is` / `spells` / `piece_is`,
  lex `starts`, writer matchers) and `lex::text_equals(want)` are `StringView`; ~500 `"x".bytes()`
  call sites pass the literal. Word tables (`let words =` / `rows` / `symbols`) and `PathView.new`
  literals stay bytes.
- main.cx: directory entry names go through `utf8::view` (lossy text for a non-UTF-8 name: same
  ASCII answers) -> `visit` / `hidden_or_unowned` / `is_source` on `StringView`. Config bytes ->
  `utf8::view` -> `parse_config(text: StringView)` over `text.split("\n")` rows, key / value as
  `piece(row, a, b)` views (ASCII-delimited, so `from_utf8_unchecked` with a SAFETY note) ->
  `setting(key, value: StringView)`. `@LIST`: validated, then `split("\n")`.
- Parity gained: C++ `response_file` refuses a NUL / non-UTF-8 line as FMT0001 `@LIST:LINE: ...`
  before any path is used, and toml++ refuses a non-UTF-8 config; fmt-cx did neither. Now both
  match (earlier line first, NUL first on one line); CLI tests `list-nul` / `list-utf8` /
  `list-same-line` / `config-utf8` + C++ oracles, failing on the old fmt-cx.
- Args stay bytes (OS input, `is(bytes, text)`); `same(a, b)` stays until `==` on `StringView`
  (ROADMAP L1 carry).
- Check: fmt-cx lexer / layout / render / cli / fuzz pass. Not re-measured: Release perf A/B vs
  slice 9a (hardening-debt row from slice 3 still open; D787 makes `word.bytes()` a projection).
