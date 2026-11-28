# Core ergonomics (phase L)

Nine everyday features modern users expect, each checked against spec §1 rule 11 (feature filter). Models: C#,
Rust, Zig, Odin. User 2026-11-21: all nine approved, roadmap in this order. Calls D627-D652. Placement: phase L after
R4d (interfaces + closures exist) and before R5, so R5 std code is written with them (dogfood rule); item 9 in R9.

## 1. Range `for`, ranges, slicing (resolves r4-foundations.md D103 open question)
- **Syntax (D627):** `for (x in expr) { }` - parens like C-style `for` / `while` (C# `foreach (var x in xs)` shape,
  Crux keeps one `for` keyword). Index + element: `for ((i, x) in xs.enumerate())` (`i: usize`); `enumerate` over
  arrays / slices is a compiler fast path (same index loop, D631). No separate index form (D-C203, simplicity-review.md).
  C-style `for` stays; a plain counting loop gets a lint with a quick fix to `for (i in 0..n)` (D-C219).
- **Ranges (D628):** `a..b` half-open, `a..=b` inclusive (Rust). Value type `std::ops::Range<T>` /
  `RangeInclusive<T>` for integer T (two fields, copyable). `..b`, `a..` only in slicing. No C# `^1` from-end index
  (D629: one obvious way; `xs[xs.len() - 1]`, `xs.last()`).
- **Element binding (D630):** over arrays / `Slice<T>`: `x: &T` (no copies; reads through like any `&`).
  `for (x in &mut xs)` over `T[N]` / `SliceMut<T>` -> `x: &mut T`. Ranges yield values. The loop holds a loan on
  the sequence (spec §6): mutating / growing it in the body = ordinary borrow error.
- **Protocol (D631):** compiler-known fast paths for ranges, arrays, slices, `StringView` (`.scalars()`, `.bytes()`)
  lower to an index loop (bounds check hoisted, filter (c)). Anything else implementing `std::iter::Iterator`
  (`next(self: &mut Self): Self.Item?`) lowers to `while let x = it.next() { }`. Fixed protocol, no macro.
  `while let` becomes user syntax in L1, with the full pattern grammar like `if let` (D-C221).
- **Slicing (D632):** `xs[a..b]`, `xs[..b]`, `xs[a..]`, `xs[..]` on arrays, slices, `StringView` (scalar-boundary
  checked, spec §10) -> view borrowing the source; the one way: the `.slice(a, b)` method is dropped and its uses
  migrate in L1, no compat (D-C205). `&mut xs[a..b]` ->
  `SliceMut`. Bounds-checked, panics `P0002`-class like indexing.
- Rust: same ranges / `for in`; not taken: `into_iter` by-value magic (Crux: explicit `move` drain API in std).

## 2. Tuples, multiple returns, destructuring
- **Tuple type (D633):** `(A, B, ...)`, 2+ elements (no 1-tuples, no `()` unit: `void` stays). Literal `(a, b)`,
  access `t.0`. No element names (D-C202): a result that wants names is a struct. Structural (spec §5 fundamental
  constructor rule). A tuple holding a borrow is a ref value by inference (closure precedent, spec §11) and takes the
  `ref struct` storage limits (D-C207).
  Copyable when all elements are; layout = anonymous struct (implementation order, not C ABI: extern C refuses
  tuples, E-code with "use a `c struct`" fix).
- **Multiple return (D634):** = returning a tuple; `fails` composes: `fn split(s): (StringView, StringView) fails E`.
- **Destructuring (D635):** `let (a, b) = f();`, `let (_, b) = ...`, `let { x, y } = point;` (struct, field names;
  `{ x: px, y }` renames), nested. Moves / copies per element by ordinary rules; `let (a, ..) = t` ignores rest.
  Same patterns in `match` arms and `for ((k, v) in pairs)`. Struct patterns mirror initializers (D-C223):
  `{ x, y }` with an expected type, `Point { x, y }` otherwise. No assignment destructuring (D-C204 drops D636): swap
  is std `swap(&mut a, &mut b)` / `xs.swap(i, j)` (GE.1). `let _ = e;` is an error with the fix `discard e;`, and a
  `_` / `..` pattern never drops a `Result` or a linear element (D-C206).
- Go-style unnamed multi-return without tuples not taken (tuples cover it, one mechanism).

## 3. Test declarations + `assert`
- **Syntax (D637, Zig):** top-level `test "adds two numbers" { assert(add(1, 2) == 3); }`. Compiled only by
  `crux test` (zero cost in `build`); same module scope (may test private items). Name = string literal, unique per
  module. Body may use `try` (implicit `fails` any error; an error fails the test with its error-return trace, §8).
- **`assert(cond)` / `assert(cond, $"...")` (D638):** builtin, on in every build profile (spec §1 rule 4: checks
  preserved); message lazy per string-format.md D609. Panics `P00xx assertion failed` + location + both message and
  the condition source text. `debug_assert` = dev / test profiles only (named, so visible, filter (e)).
- **Runner (D639):** panics abort (no unwinding, §8) -> runner starts the test binary, it runs tests in order; on a
  failure the binary reports and exits, runner restarts it from the next test. Filters `crux test NAME`, per-file
  filter (closes hardening-debt :71 gap), `--format json`, timeouts per test. Expected-panic tests
  `test "x" panics P0001 { }` (D640).
- LSP: run / debug lens on each `test` (R3d lens exists for `fn main`).

## 4. Compile-time file embed
- **Syntax (D641):** `@embed("shaders/blit.spv"): Slice<u8>` (static, read-only, no allocation);
  `@embed_text("help.txt"): StringView` (UTF-8 validated at compile time); `align = N` argument for GPU / SIMD data.
- **Rules (D642):** path relative to the source file, must resolve inside the package root (no `..` escape, no
  symlink escape - security: build inputs are trusted only inside the package); content digest enters the build
  cache key + input manifest (P1 cache) so edits rebuild; size bounded only by representation (no arbitrary cap,
  memory note `no-arbitrary-limits`), reads streamed. `crux check` reads but never emits.
- Zig `@embedFile` / Rust `include_bytes!` / C23 `#embed` equivalent.

## 5. Labeled `break` / `continue`
- **Syntax (D643):** `outer: for (...) { ... break outer; ... continue outer; }` (Zig / Odin style, no Rust `'`).
  Labels on `for` / `while` only; `break label` = one jump past the loop, `continue label` = one jump to its next
  iteration (cleanup / `defer` of exited scopes runs, as for plain `break`). Unused / duplicate / shadowing labels
  -> errors. Labeled blocks with values (Rust `break 'a v`) not taken (D644).

## 6. Optional inputs: options struct (L6 cut, D-C200)
- **User 2026-11-22: L6 cut** (simplicity-review.md D-C200). Default parameter values (D645), named arguments
  (D646) and their call-site rules (D647) are withdrawn. No `= value` on parameters, no `name: value` arguments.
- **The one way:** an options struct with field defaults + the contextual initializer (spec §4 initializers, spec §9
  field defaults):
  `struct DrawOptions { flip_x: bool = false, scale: f32 = 1.0 }`,
  `fn draw(sprite: &Sprite, options: DrawOptions)`, call `draw(&s, { scale: 2.0 })` / `draw(&s, {})`. Field
  defaults are constant expressions (spec §9 rule: no calls, allocation, side effects).
- Why: one mechanism instead of two (rule 11(f)); parameter names stay out of the public API (`crux api` manifest
  needs no names, no schema bump); interfaces, fn pointers and closures need no default / name rules (D-C209 moot).
- Cost (accepted): one type declaration per API with options; a single flag reads `draw(&s, { flip_x: true })`.
  R5 `String.format(alloc?, ..)` -> `String.format(..)` + `String.format_in(alloc, ..)` (or an options struct).

## 7. Default method bodies in interfaces
- **D648:** an interface method may have a body; an `impl` may omit it (uses the default) or define it. The default
  can call other interface methods (static dispatch on `Self`; `&Interface` vtables point at the default).
  No default associated types (spec §11 stays), no specialization.
- **D-C224:** a type conforming to two interfaces that both supply a default for the same method `m`, with no
  `fn T.m` of its own, -> E0416 (ambiguous default). An explicit `fn T.m` that satisfies several interfaces at once is
  documented in the manual and shown in hover. Spec §11 conformance paragraph updated.

## 8. `match` refinements
- **Guards (D649):** `.damage { amount } if amount > 10 => ...` (Rust). Guarded arms never count for
  exhaustiveness. Guard evaluates after bindings; may borrow bindings, not move them.
- **Or-patterns + ranges (D650):** `.quit | .close => ...`; integer / `char` ranges `0..=9`, `'a'..='z'`, and
  half-open `0..10` (D-C220: both range forms everywhere, Rust 1.80 rule).
  Same bindings in every alternative of an or-pattern.
- **`if let` / `while let` (D-C221):** take the full pattern grammar (spec grammar `if let` currently takes only an
  identifier); amended with L8 for `if let`, L1 for `while let`.
- **Slice patterns (D651):** `[]`, `[x]`, `[first, .., last]`, `[head, rest @ ..]` over arrays / slices; `rest`
  binds a sub-view. Lowers to length compare + index (filter (c)).

## 9. Generators (deferred, R9)
- **D652:** `gen fn numbers(n: u32): u32 { ... yield i; ... }` returns an anonymous `Iterator` type; lowers with the
  same state-machine transform as `async` (spec §12), no allocation (the state lives in the returned value).
  Designed + built in R9 after async lowering exists; recorded here so the R9 design reuses it.

## Phase L steps (one builder step each, slices if > 1 h)
L1 range `for` + ranges + slicing (1) · L2 tuples + destructuring + multi-return (2) · L3 `test` + `assert` + runner
(3) · L4 `@embed` (4) · L5 labeled break / continue (5) · L6 cut (D-C200; options struct, no build work) · L7 interface default bodies
(7) · L8 match guards / or / range / slice patterns (8). Each step: spec amendment lines (§4 / §5 / §7 / §11),
parser + checker + lowering, formatter, tree-sitter + VS Code grammars, LSP (hover / completion / signature help /
semantic tokens), manual chapter section, conformance cases.

## Verification plan
- Per step: positive + negative conformance cases with exact diagnostics; IR checks for the zero-cost lowering
  claims (range / slice `for` = index loop without iterator calls, `enumerate` over arrays / slices = the same
  index loop, tuple = aggregate, label = branch, guards = branches); borrow tests (mutation inside `for`,
  destructuring moves, guard moves refused); formatter idempotence + grammar corpus; LSP tests for new syntax.
- Simplicity-review negative cases (simplicity-review.md §5; builders assign exact codes, E0416 fixed):
  - `neg_index_for_form` (D-C203, L1): `for (i, x in xs)` -> parse error with fix `for ((i, x) in xs.enumerate())`.
  - `neg_slice_method` (D-C205, L1): `xs.slice(a, b)` -> unknown method, fix `xs[a..b]`.
  - `neg_counting_c_for_lint` (D-C219, L1): `for (var i = 0; i < n; i += 1)` -> lint + quick fix `for (i in 0..n)`.
  - `neg_tuple_element_names` (D-C202, L2): `fn f(): (min: f32, max: f32)` -> parse error, fix "use a struct".
  - `neg_assign_destructure` (D-C204, L2): `(a, b) = (b, a);` -> error, fix `swap(&mut a, &mut b)`.
  - `neg_let_underscore` (D-C206, L2): `let _ = f();` -> error, fix `discard f();`; `let (_, b) = r_pair;` where
    `_` would drop a `Result` or a linear element -> error.
  - `neg_ref_tuple_escape` (D-C207, L2): `(&x, 1)` stored in a struct field / returned past its loan -> `ref struct`
    storage error.
  - `neg_struct_pattern_no_type` (D-C223, L2): `let { x, y } = e;` with no expected struct type -> error, fix
    `Point { x, y }`.
  - `neg_two_defaults_same_method` (D-C224, L7): `struct T impl A, B` where `A` and `B` both default `m`, no
    `fn T.m` -> E0416.
  - `pos_half_open_range_pattern` (D-C220, L8): `0..10 =>` accepted; `neg_overlap_half_open` overlapping arms ->
    unreachable-arm warning like `..=`.
  - `neg_if_let_full_pattern` (D-C221, L8): `if let .damage { amount } = e` accepted; refutable binding misuse
    keeps the `match` diagnostics.
  - `neg_l6_default_param` / `neg_l6_named_arg` (D-C200): `fn f(x: i32 = 1)` and `f(x: 1)` -> parse errors with
    fix "use an options struct with field defaults".
- L3: runner restart-after-panic, filters, JSON schema, timeout; L4: package-escape refusals (`..`, symlink),
  cache invalidation on content edit (security review: untrusted path input at the build boundary).

## Implementation notes

### L3 (`l3-test-decls`)

- Parser: `test` is contextual (a string literal must follow), so `let test = 1;` stays legal. A test becomes a
  `Function` with `test = true`, the decoded name in `test_name`, the code in `test_panics` and the internal name
  `$test<n>` (users cannot spell it). Empty / control-char names, repeats per module and a `panics` code not
  `P` + 4 digits give E0880.
- Checker: tests are checked in every build like any `() -> void` fn (D-C225). `assert` is a builtin only when
  no function or local named `assert` is in scope; it becomes `PointerMethod "assert"` carrying the panic text
  `assertion failed: msg (cond source)` (D-C228). Message must be a string literal today.
- Lowering: test fns are declared / lowered only with `LoweringOptions::test` (`cruxc --test`, own cache key);
  with tests they take hidden linkage so the entry CGU's `@.test.table` links across CGUs. The entry `main` then
  calls the runtime `crux_test_main(argc, argv, count, table, list)` (runtime/panic.c), which answers
  `--crux-test-list` and `--crux-test-run I J...` with begin / end markers on stdout. Normal builds: no test IR,
  `crux_test_main` gc'd (function sections), hello-world size unchanged.
- Runner (`crux test`, src/project_main.cpp `run_unit_tests`): build `tests/<pkg>-tests.exe`, list, filter
  (D-C230), run the rest in one process; on a crash, symbolize stderr, read the `Pxxxx` code, record the open test
  and restart at the next one. Human lines + summary; `--format json` adds `test_cases` / `test_summary` (D-C229).
  Every source-root module but the entry goes to `cruxc --test --test-modules FILE` (one logical name per line;
  the entry gets a synthetic import of each, so a module nothing imports still runs its tests); the list is
  hashed into the test build key, a new file is no stale no-op hit.
- Editors: tree-sitter `test_declaration` (+ corpus), keywords in tree-sitter / Zed / VS Code, Zed outline +
  per-test runnable (D-C227); LSP outline shows `test "name"`; crux fmt needed no change. Zed pin re-pin after
  merge.
- Not done (docs/hardening-debt.md L3 rows): lazy `$"..."` messages, `try` in test bodies, `debug_assert`,
  per-test timeouts, per-file filter, LSP run lens.

Calls:

- **D-C225 [L]:** test declarations are parsed and checked by every command (`check`, `build`), lowered only
  by `crux test` / `cruxc --test`. Catches broken tests without running them; build output unchanged.
- **D-C226:** test names: any non-empty string without control characters; uniqueness per module, compared after
  escape decoding. The runner's `module::name` is the identity.
- **D-C227:** Zed: one runnable per `test` runs `crux test <name>` (substring filter, may run look-alike names)
  until the LSP lens lands.
- **D-C228:** assertion panic = `P0009`, text `assertion failed: <msg> (<cond>)` or `assertion failed: <cond>`,
  condition = its source text with newlines / tabs as spaces; location = the `assert` call.
- **D-C229:** JSON via the existing `--format json` envelope (no new `--json` flag): `test_cases[]` {module, name,
  expected_panic, status pass|fail, message, stdout, stderr} + `test_summary` {passed, failed, filtered}; any
  failure -> PKG0010 and exit 1.
- **D-C230:** `crux test FILTER` = substring of `module::name` (module spelled with `::`, package prefix
  stripped); no glob / regex yet.

### L4 (`l4-embed`, slice 1: embed + embed_text; `align = N` = slice 2)

- Parser (`Parser::embedding`): `@build::embed("p")` / `@build::embed_text("p")` in expression position (D-C217)
  -> `Expr::Integer` with `Literal::Bytes` / `Literal::Text`, `embed_pending`, `text` = written path; one string
  literal only (E0802), unknown `@build::x` E0801, `, align = N` E0901 (slice 2). Sites go to `Module::embeds`
  (node + first byte): parser recovery and `select_target` drop the sites of nodes they free. In declaration
  position the table rows (`Expression` target, `EmbedPath` argument, listed by `capabilities`) give E0801.
- Loader (`Loader::embed_file`, src/modules.cpp; trust boundary): lexical refusals first (empty, control char,
  `\`, `:`, leading `/`, empty component, trailing `.` / space, Windows device names incl.
  `COM¹` / `CONIN$`; `..` is allowed) -> E0890; then `canonical(source dir / path)` (`..`, symlinks, junctions,
  reparse points resolved; a missing target is checked with `weakly_canonical` first, so an escape is E0890 not
  E0891) must lie inside canonical `embed_root` (package root in a project build, module root single-file,
  std root for std) -> E0890; regular file -> E0891; `read_bounded(embed_size_limit())` -> E0892; text: UTF-8
  -> E0894. Records the canonical-path and regular-file probes and `Unit::embedded` {canonical path, bytes}.
- Checker: `Bytes` -> `Slice<u8>`; pending literal outside a load -> E0891. Borrowing: a shared loan on the
  static-text root (like `text.bytes()` of a literal). Lowering: `text_view` (same `{ptr, len}` constant).
- Cache: unit CGU key adds `embeds=N` + (path, BLAKE3 of bytes) per file only when the unit embeds (other keys
  unchanged); the input manifest lists the embedded bytes the build used (no re-read, so no race between build
  and record). LSP root recheck refuses when the root embeds (full load reads + checks the files).
- Tests: tests/test_embed.py (ctest `embed`, fast): accepts (bytes, text, nested dir, imported module, empty,
  in-package symlink, in-package `..` such as `../data/x` from a subdirectory), one refusal per guard asserting
  its own message (all 18 fail with the guards muted, RED run in this step), `..` escape (existing and missing
  target), junction escape (Windows), symlink escape (skips with reason when symlinks are not permitted),
  inactive `@target` declaration never reads, edit rebuilds (no-op miss + 0 CGUs reused), same-size edit with
  mtime restored rebuilds, unchanged build is a no-op. Project mode (`crux run`, takes the `crux` binary):
  `../assets/x` from `src/` accepted, edit rebuilds, `..` past the package root refused; a path dependency is
  bound to its own root (`..` or a symlink into the root package refused E0890). Manual: 11-arrays-views.md
  "Embedding files" (run + E0890 doctests), E0890-E0894 rows.
- Not done (docs/hardening-debt.md L4 rows): `align = N` (slice 2), returning an embed from a fn without a
  borrowed parameter (E0204: no static lifetime in signatures), TOCTOU between canonical check and read, hard
  links, bytes held twice in memory, tree-sitter expression rule (slice 2; Zed re-pin = lead).

Calls:

- **D-C231:** embed bound = 4 GiB - 1 bytes (representation: one in-memory constant), no lower policy cap
  (no-arbitrary-limits); `CRUX_INTERNAL_EMBED_LIMIT` lowers it for tests and joins the no-op context. Paths:
  `..` allowed (the standard `crux.toml` + `src/` layout embeds `../assets/x`; the canonical package-root check
  catches every escape, a lexical ban would only narrow the bound to the source directory), `/` only, `:` and
  Windows device names refused on every host (a package means the same everywhere); in-package symlinks allowed.
  Fix round 1 revised the first cut (`..` refused anywhere). Codes E0890-E0894 (E0893 unused; the first cut
  took E084x, which belongs to layout: E0841 gpu, E0842 bits, E0843 over-aligned `new`).

### L5 (`l5-labels`)

- Parser (`Parser::stmt`): a non-reserved word + `:` at statement start is a label (`Stmt::label`); anything but
  `while` / `for` after it -> E0913. `break` / `continue` take an optional identifier before `;`.
- Checker: `loop_breaks` = `LoopFrame` {broke, label_used, label}. Loop entry: label equal to any enclosing
  frame's -> E0911; loop exit: label never named -> E0912. Labeled jump: innermost frame with that label, else
  E0910; marks that frame used (and broke for `break`), stores its stack index in `Stmt::loop_depth` (-1 =
  innermost, plain jump). So `outer: while (true)` left by `break outer` from an inner loop is not divergent, and
  an inner `while (true)` left only by `continue outer` stays divergent. Outside any loop -> E0105 as before.
- Borrow CFG (both builders, `target_loop`) and lowering (`Stmt::Break` / `Continue`) index their own per-body loop
  stacks with `loop_depth`; lowering runs `cleanup_from(loop_scopes[target])`, so every scope inside the target
  loop's body is cleaned up innermost first (destructor order D, C, B in the test). Generic instance clone copies
  `label` + `loop_depth`.
- Formatter: no change (token layout); `outer: while (true) {` round-trips (tests/formatter/labels.*).
- Editors: tree-sitter `_loop_label` on `while_statement` / `for_statement`, optional `label` field on
  `break_statement` / `continue_statement` (node `label`, `@label` in both highlights); conflict
  `[_loop_label, _field_identifier]` for `{ x:`. VS Code TextMate scopes label + colon. Zed pinned to 6a11636b
  (lead re-pins after merge if rewritten).
- Tests: test_compiler.py `test_labeled_break_continue` (3-deep nested loops with destructors, drop trace debug +
  release; labeled continue / break results; one reject per E0910-E0913 + E0105), formatter pair, tree-sitter
  corpus "Labeled loops", manual tour run + E0912 doctests.
- Not done: no closures yet (R4d) -> a closure body must start a fresh label stack (debt row); LSP has no label
  semantic token / go-to-label (debt row).

Calls:

- **D-C232:** loop-label diagnostics take the free block E091x (E0910 unknown, E0911 shadowing, E0912 unused,
  E0913 label on a non-loop): E085x is the spec's SIMD block, E084x layout, E088x tests, E089x embed. Labels
  live in their own namespace (a label may equal a local's name). An unused label is an error, not a warning,
  as §5 says.

### L1 slice 1 (`l1-range-for`: range `for`, `for` over arrays / views, slicing, `while let`)

- Parser rewrites, no new Stmt kind: `Parser::range_for` turns `for (x in a..b)` / `a..=b` into a Block
  (`Stmt::range_for`) `{ let $endN = b; var $iN = a; for (; $iN < $endN; $iN += 1) { let x = $iN; body } }`
  (start bound first unless it is a literal); `for (x in xs)` into `{ let $sN = &xs[..]; var $iN: usize = 0;
  for (; $iN < $sN.len(); $iN += 1) { let x = &$sN[$iN]; body } }` (a call / literal iterable is first bound
  `let $aN = ..;`, and the `&` keeps the view shared so a `SliceMut` / `&mut` operand stays readable). The label stays on the inner `for`, so
  `continue` runs the increment and labels work. Checker `Stmt::Block`: in a `range_for` block the second
  hidden binding takes the first one's type (D-C264), integer only (E0102).
- Borrow: the `$sN` view holds the loan on `xs` for the loop, so `a[0] = ..` in the body = E0202 (note points
  at the iterable).
- `while let` (`Parser::while_let`): `while (true) { if let .. { body } else { break; } }`, both `if let`
  forms (`let_name_form` shared); `else` after it = E0003.
- Slicing: `Expr::range_index` Index (args base, start [, end]; `..=` end = `b + 1`); checker `subslice`
  (also from `&xs[..]` / `&mut xs[..]`, `access` 0 / 1, E0104 for `&mut` of an immutable place); 2 args =
  to the length (lowering uses the length, borrowing skips the end); `xs[..]` lowers without the P0006
  guard. `hint` types a range Index as the view. `.slice(a, b)` on arrays / views = E0102 with the fix;
  ~200 callers migrated by script (std, fmt-cx, tests, manual, spec; archive docs keep history);
  `PathView.slice` (a std method) stays. LSP drops the `slice` completion.
- fmt-cx `layout.cx` parses the three forms (`let_condition` shared by `if let` / `while let`); C++ formatter
  is token-based and needed nothing.
- Tests: `test_l1_range_for_slicing_while_let` (run debug + release; P0006 panic; rejects slice method,
  index form, float bounds, mutate in loop, `while let .. else`, `&mut` view of `let`); manual ch11
  "Loops over ranges and views" (doctested).
- Not done (slice 2): `std::iter::Iterator` protocol (`next(self: &mut Self): Self.Item?`, ref-struct
  iterators with `&T from self.<field>` items for R5c / R5d / R5.10b) + `for` over ArrayList / any
  Iterator; `for (x in &mut xs)`; `enumerate` fast path (needs L2 tuples); `Range<T>` / `RangeInclusive<T>`
  as values (ranges exist only in `for` heads and slicing); `StringView` slicing + `.scalars()` /
  `.bytes()` fast paths; D-C219 counting-loop lint + quick fix; tree-sitter grammar (no tree-sitter CLI on
  the host to regenerate `src/parser.c`) + VS Code grammar + LSP hover / semantic tokens for the hidden
  locals; O2 IR snapshot test of the index loop.

Calls:

- **D-C264:** a range `for` counts in one integer type: the bound that is not a literal fixes it (both
  literals = `i32`); mixed non-literal types are a type error, no widening. `..=` slicing ends at `b + 1`.

### L1 slice 2 (`l1-2-iter`: Iterator protocol, ArrayList `for`, `&mut` form, E0202 note)

- `std::iter::Iterator` (stdlib/std/iter.cx): `ref type Item; fn next(self: &mut Self): Self.Item?` (`ref
  type` so a ref-struct iterator's items can be `&T from self.<field>`; owned items still conform).
- Parser `range_for` view form also sets `Stmt::for_in` (+ `for_exclusive` for a written `&mut xs`, which
  views with `&mut xs[..]` and binds `&mut $sN[$iN]`). Checker `for_in_form` runs on the Block before its view
  binding: type from `hint(xs)` (or the bound `$aN` call result). Arrays / views / params keep the index
  loop. Struct with `next` -> protocol form `var $sN = xs` (or `&mut xs`), `$iN` dropped, the `for` gets
  condition `true`, no increment, body `if let x = $sN.next() { body } else { break; }` (labels / `continue`
  keep the loop). Else `as_slice()` / `as_mut_slice()` -> the view binding becomes that call (index loop, the
  call's `from self` keeps the loan). Else `iter()` / `iter_mut()` -> protocol over that. Else E0102.
- E0202 note: the borrow checker records `$sN` binding spans (`for_heads`); a conflict whose loan starts in
  one adds "the `for` loop borrows this until the loop ends; ..." with the index-loop way out.
- Fix round 1: `for (x in it)` takes `it` by value (copyable = copied, non-copyable needs `move it`, else
  E0205; spec 7 / manual 11 reworded). `for (x in &mut mk())` binds the hidden `$aN` as a `var`; `for (x in
  &mut w)` over a ref-struct iterator drops the `$sN` / `$iN` bindings and calls `w.next()` on the place
  (a reference to a ref struct cannot be bound, E0902). Test `test_l1_for_iterator_borrow_and_move_forms`.
  The debt row for the grammars / LSP / lint now targets L1 slice 3.
- Tests: test_compiler.py `test_l1_for_iterator_protocol_and_containers` (debug + release; owned + ref-struct
  iterators, `&mut it`, labels, ArrayList by `&` / `&mut`, `&mut` array, call-result iterator, generic body;
  rejects grow-in-loop E0202 + note, non-iterable E0102, `&mut` of a `let` array E0104); manual ch11
  iterate doctest.
- Not done (slice 3): `enumerate` fast path (blocked on L2 tuples); `Range<T>` / `RangeInclusive<T>` values;
  `StringView` slicing + `.scalars()` / `.bytes()`; D-C219 counting-loop lint + LSP quick fix; O2 IR snapshot
  of the index loop (bounds check hoisted); tree-sitter grammar (+ Zed pin) / VS Code grammar for `for (x in
  ..)`; LSP hover / completion in `for` heads; std `iter()` ref-struct iterators on containers (R5c).

Calls:

- **D-C265:** `for` picks its form from the iterable's type in the checker (the parser cannot type): array /
  view index loop; `next()` -> Iterator protocol; `as_slice()` / `as_mut_slice()` -> index loop over that view
  (the fast path for contiguous containers, no iterator struct); `iter()` / `iter_mut()` -> protocol. Method
  presence decides, not a declared `impl iter::Iterator` (structural, like operator lookup by name would be;
  tighten to the conformance when generic `T: Iterator` bounds iterate). `for (x in it)` moves `it`; `&mut it`
  borrows it.

### L1 slice 3 (`l1-3`: D-C219 counting-loop lint + LSP quick fix, O2 IR check)

- W0920 (src/lint.cpp `lint`, after a clean check, entry package only, `only` = one unit for the
  editor): a C-style `for` with `var i = A` (no `$` hidden name), `i < B` / `i <= B`, step `i += 1` /
  `i = i + 1` (the checker keeps `+=` with value `<place> + 1`), bounds literal / local / field /
  `x.len()`, body never assigns / `&mut`-borrows / method-calls on `i` or `B`'s root local, and the
  range keeps `i`'s type (D-C264: non-literal bounds already of `i`'s type; two literals = `i32`).
  Span = the head's parentheses; `Diagnostic::fix` holds `(i in A..B)` / `..=`.
- CLI: `cruxc check FILE --lint` (E0005 on build / run). LSP: documents.cpp adds the open file's lints
  to `source.warnings` before the doc checks; features_actions.cpp offers "Rewrite as a range `for`".
- O2 check: test_compiler.py `test_l1_view_for_o2_drops_bounds_check` runs the `--release --emit-llvm`
  IR through `CRUX_CLANG -O2` (the compiler has no post-pipeline dump): the `noinline` view-loop fn
  keeps P0006 before, has no `crux_panic` and a `<4 x i32>` vector body after.
- Tests: `test_l1_counting_for_lint` (3 hits incl. labeled `<=` + `j = j + 1`; stepped counter,
  `u8` literal bounds, mutated bound, step 2 stay quiet; plain check quiet; `build --lint` E0005),
  test_lsp.py `test_code_action_counting_for_to_range`; manual ch11 counting example (doctested).
- Not done (slice 4): `Range<T>` / `RangeInclusive<T>` values; `StringView` slicing (char-boundary
  check) + `.scalars()` / `.bytes()` iterators; tree-sitter grammar (+ Zed pin) / VS Code grammar for
  `for (x in ..)`; LSP hover / completion in `for` heads; `enumerate` (L2 tuples); std `iter()`
  ref-struct iterators on containers (R5c).

Calls:

- **D-C266:** the lint is opt-in on the command line (`--lint`) and always on in the editor: many
  existing programs and tests use counting C-style loops, and plain `check` / `build` output stays
  unchanged. JSON `fixes` stays empty for W0920 until the compiler can fill the schema's
  `original_sha256`; the fix lives in the message and the LSP quick fix.

### L1 slice 4 (`l1-4`: StringView slicing, editor grammars for L1 syntax)

- `s[a..b]` / `[a..=b]` / `[..b]` / `[a..]` / `[..]` on a `StringView` (or `&StringView`): checker
  `subslice` hands text to `text_slice`, which rewrites to `Cast(StringView, Subslice(*Cast(Slice<u8>,
  s), a, b))` (the `bytes()` / `from_utf8_unchecked` casts, no new node kind); Subslice `text` "utf8"
  makes `Backend::subslice` check each end below the length is not a continuation byte
  (`b & 0xC0 == 0x80`, a branch so `s[len]` is never read) after the P0006 range guard; the whole `[..]`
  form skips both. `hint` types a text range Index as the text. `&mut s[a..b]` = E0104.
- tree-sitter: `for_in_statement` (pattern / value / body, label), `range_expression` (`a..b` / `a..=b`
  anywhere; open forms `..b` / `a..` / `..` only as an index, aliased to the same node),
  `while_statement` takes `let_condition`. `float_literal` now needs a digit after `.` (`0..10` lexed
  as float `0.` + error before). Queries: `"in"` @keyword.repeat, for-in scope + definition (locals),
  Zed `"in"` keyword; Zed pinned to the grammar commit (lead re-pins after merge if rewritten).
  CLI: `npm ci` in editors/tree-sitter-crux, then `npx tree-sitter generate` (no global install).
  VS Code: `in` scoped only in a `for (x in` head (contextual word, not reserved).
- Tests: test_compiler.py `test_l1_string_view_slicing` (debug + release; P0006 on start / end inside a
  scalar and out of range; `&mut` E0104); corpus "Range for, slicing and while let"; VS Code scope
  lines in test/scopes/expressions.cx; manual ch3 "Slicing text" (2 doctests).
- check-editor-grammars: 22 -> 15 failing fixtures; the 15 left predate L1 (closure / `Fn` bounds,
  `<ref I: ..>` generics, layout field attributes, interpolation) - debt row.
- Not done (slice 5): `Range<T>` / `RangeInclusive<T>` values (`let r = a..b; for (i in r)`: std
  `std::ops::Range` + an expression form the checker types; grammar already parses it);
  `.scalars()` iterator (and `for` over `.bytes()` yielding values, not `&u8`); LSP hover / completion
  in `for` heads; `enumerate` (L2 tuples); std `iter()` ref-struct iterators on containers (R5c).

Calls:

- **D-C267:** a text slice whose end falls inside a UTF-8 sequence panics `P0006`, the same code as an
  out-of-range or reversed bound (spec 10: slicing text validates range and scalar boundaries); one
  panic class for "bad slice bounds", no new code. Bounds are byte offsets (no scalar index, spec 10).

### L1 slice 5 (`l1-5`: float_literal parity, `Range<T>` values)

- Review carry: tree-sitter `float_literal` is an external token (editors/tree-sitter-crux
  src/scanner.c) mirroring `lex()`: digits, then a `.` not followed by `.` makes a float (`1.`,
  `1._0`, `1.foo` suffix), `e` exponent, alphanumeric suffix; `0x` / `0b` and plain digits fall
  back to the `integer_literal` regex. A regex token cannot look past the `.`. Corpus "Float
  literals match the compiler lexer"; Zed pinned to the scanner commit (lead re-pins after rebase).
- std/ops.cx `pub struct Range<T: Copy> { pub start: T; pub end: T; }` + `RangeInclusive<T>`.
  Parser `value_expr` (binding / `var` value, assignment value, `return` value): `a..b` ->
  Initializer `$Range{start: a, end: b}` (`$RangeInclusive` for `..=`); module() then adds a
  hidden symbol import `std.ops.Range as $Range` once, so no user import (like `$io` for
  failing `main`). T comes from the bounds (`2..5` = `Range<i32>`) or the expected type.
- Checker `for_in_form`: an iterable whose struct (template) is std.ops `Range` /
  `RangeInclusive` goes to `range_value_form`: `{ var $sN = r; for (; $sN.start < $sN.end;
  $sN.start += 1) { let x = $sN.start; body } }` (`<=` inclusive; the `$iN` binding dropped).
  Non-integer T = E0102.
- Tests: test_compiler.py `test_l1_range_values` (debug + release: let / var reassign / return /
  inclusive / loop twice / fields; f64 range E0102); manual ch11 range-values doctest.
- Not done (slice 6): `Range.next()` / passing a range as a generic `Iterator` (generic bodies
  cannot do `start += 1` on a `T: Copy`; needs an integer bound, friction log 2026-11-24 L1 slice
  5); range values as call arguments / field values (`f(0..n)` does not parse yet; `for (i in
  f())` over a returned range works); `StringView.scalars()` iterator +
  by-value `for (b in s.bytes())` (std cannot add methods to built-in `StringView`: friction log
  S1.9b, so a compiler-known method or a std free fn); LSP hover / completion in `for` heads;
  fmt-cx `layout.cx` for range values; `enumerate` (L2 tuples); std `iter()` ref-struct
  iterators on containers (R5c).

Calls:

- **D-C268:** a range value is a std struct the compiler names through a hidden import, and
  `for` over it is the compiler counting loop over a copy (D631 fast path), not `next()`: same
  code as `for (i in a..b)`, and `r` stays usable after the loop. Value positions in slice 5 =
  binding, assignment and `return` values only (for heads and index brackets keep their forms;
  call arguments next slice). tree-sitter float lexing follows the compiler (`1.` is a float).

### L8 slice 1 (`l8-match`: half-open ranges + `if let` patterns)

- Bug carry first: G2 `editor-grammars` failed on `test_operator_bound_args_run` #2/#3: not the grammar
  (`fn V.ops::Mul<f32>.mul` parses; crux fmt + fmt-cx accept it) but `source.replace("fn main(): i32 {", ...)`
  constant fragments the extractor took as sources. Plain literals now get the concatenation parts'
  `balanced()` filter (scripts/check-editor-grammars.py).
- Half-open `a..b` (D-C220): `ValuePattern::exclusive`; `ValuePattern::last()` = `b - 1` (computed, the AST
  keeps the written bound: slice 2 review carry), so E0310 coverage, E0311 overlap and the switch / range
  lowering (O0 + O2) are unchanged inclusive-interval code. `a..a` -> E0312. Formatter: `-` after `..` is a sign (tight
  `-5..-1`), C++ + fmt-cx writer. Grammar `range_pattern` takes `..`; `..` = @operator (tree-sitter + Zed).
- `if let PATTERN = v` (D-C221, D-C233): `Parser::if_let_pattern` builds `Stmt::Match` { PATTERN => body,
  `_` => else (empty block when absent; `else if` = nested stmt) }; `if_let_pattern` flag keeps the formatter
  / lex probe from treating it as a statement match end. `match_pattern` is shared with `match` (C++ parser +
  fmt-cx layout). Name form = word (not `_` / ok / err) followed by `=`.
- Tests: test_compiler.py `test_l8_half_open_ranges_and_if_let_patterns` (run debug + release; E0310 / E0311 /
  E0312 / E0102 / E0100 rejects); the two old half-open E0003 cases now probe E0311 / E0312; formatter pair
  `match_patterns_l8`; tree-sitter corpus "Half-open range patterns and if let patterns"; manual ch8 doctests.
- Shipped before L8 (R2.2): inclusive `a..=b` ranges + value or-patterns `1 | 2` (integer / char only).
- Not done (slice 2+): guards (D649; needs borrow CFG edge for the guard + guard-failure re-dispatch in
  `matching` / `matching_values`, no moves of bindings), or-patterns across enum variants (D650; MatchArm holds
  one variant, borrow `narrow` keyed by `variant_index`), slice patterns (D651). `while let` is L1, not L8.


### L8 slice 2 (`l8-match-2`: review carry + guards)

- Review carry: `if let true / false / null = v` no longer takes the optional-unwrap name form (E0003
  "expected a pattern"; C++ parser + fmt-cx); `ValuePattern::last()` computes the half-open end instead of
  writing `b - 1` into the AST (generic-instance run test); slice 1 Not-done wording.
- Guards (D649): `MatchArm::guard`, parsed `pattern if expr(1, false) =>` (not in `if let`). Checker
  `match_guard`: bool (E0102), no `move` anywhere in it (E0313), bindings in scope. Guarded arms skip
  coverage + value overlap; guarded arm after an unguarded one of its variant = E0311.
- Lowering (O0 + O2 share it): enum `dispatch(from)` = per variant the first arm >= from naming it or `_`
  (deduped switch cases); `match_guard` evaluates, drops guard temporaries, on false stores false into
  the arm scope's flags (owned payload bits stay in the match slot) and jumps to a lazily made retry
  block = `dispatch(i + 1)`. Value match with any guard = ordered compare chain (`ordered(from)`);
  guard-free = old switch + ranges, IR unchanged.
- Borrow: liveness CFG `arms()` pre-creates arm entries, the post-guard block gets an edge to every later
  entry; forward step graph `Step::ArmGuard`; tree engine evaluates the guard in the branch;
  `match_arm_possible` / `narrow` ignore guarded arms (false guard reaches `_`). A `&mut` scrutinee is
  frozen while a guard runs (fix round 1): `guard_expression` holds a shared loan on the scrutinee places
  (`guard_frozen`, tree + forward `Step::ArmGuard`), so a guard that writes / `&mut`-borrows it is E0202;
  lowering also re-loads the tag before each retry dispatch.
- Tests: `test_l8_match_guards` (run debug + release: enum / borrowed / value / statement guards,
  owned D payload dropped once after a false guard; rejects E0310 x2, E0102, E0313, E0311),
  `test_l8_if_let_literal_word_is_not_a_binding`, `test_l8_half_open_range_in_generic_instances`;
  formatter pair `match_guards_l8`; tree-sitter corpus "Match guards"; manual ch8 Guards + ch13 E0313.
- Not done (slice 3): or-patterns across enum variants (D650; `MatchArm` one variant -> `variant_indices`,
  same bindings each alt, borrow `narrow` keyed per variant), slice patterns `[first, .., last]` /
  `rest @ ..` incl. length exhaustiveness (D651).

Calls:

- **D-C233:** `if let PATTERN` is sugar for a two-arm statement `match` (bindings scoped to the block, no
  exhaustiveness demand); `if let name = v` keeps the optional-unwrap meaning, so a bare identifier is never a
  binding-pattern catch-all there.

### L2 slice 1 (`l2-1`: tuple types, multiple return, tuple destructuring)

- Tuple types `(A, B, ...)` (D633): parsed as `Type::Form::Tuple` with elements in `params`; resolved canonically in
  `make_tuple` (`src/checker.cpp`) to structural `Type::Named` records (`Structure::tuple = true` in
  `Program::tuple_structures`) named `"(A, B, ...)"` with public fields `"0"`, `"1"`, ... so layout (`src/layout.cpp`),
  `Plain` padding checks (D691), `Copy`/destructor/borrow/linear traits, borrow checking (`src/borrowing.cpp`), lowering
  (`src/lowering/*`), debug info, and build-cache `layout_text` handle tuples uniformly. Resource trace logging
  (`src/lowering/module.cpp`) skips tuple wrappers so space-containing canonical tuple names do not pollute drop traces.
- Parser (`src/parser.cpp`): 2+ element tuple types and literals (`Expr::Initializer` with `text = "$tuple"`), postfix
  `.0` and split `Token::FloatNumber` `.0.1` / `.0.x` index access, plus E0003 rejections for `()`, `(T,)`/`(x,)`, and
  named tuple elements `(x: T, ...)` / `(x: v, ...)` noting `"use a struct for named fields"`. Struct initializers
  `{ ... }` reject tuple target types (`E0102`), `wraps` rejects tuples (`E0305`), and `extern C` signatures / function
  pointers / storage / `c struct` fields reject tuples (`E0609`, `"use a \`c struct\`"`).
- Generics and interfaces: `substitute_instance_type`, `instance_parts` (`unify`), `mentions_type_parameter`,
  `canonical_type_text`, `spells_self`/`mentions_self`/`requirement_type`/`requirement_matches`, `Instantiator::clone`
  (`src/codegen/instances.cpp` cloning `Stmt::destructure` / `destructure_part` / `destructure_end`), and
  `forget_root_checking` / `body_effect_mark` support tuples across generic calls, structs, and incremental rebuilds.
- Tuple destructuring (D635, D-C204, D-C206): `let (a, b) = expr;`, `var (a, b)`, per-element `var`, `_`, trailing
  `..`, optional `: Type` annotation, and recursive nested `let ((a, b), c) = expr;`. `let _ = expr;` fails E0003
  (`discard expr;`), `(a, b) = ...;` fails E0106 (`swap`), and `_` / `..` over linear (`E0208`) or `Result` (`E0301`)
  elements is rejected.
- Tests (`tests/test_compiler.py`): `test_l2_1_tuples_basics_and_multi_return`,
  `test_l2_1_tuple_destructuring_and_diagnostics`, `test_l2_1_tuples_borrows_plain_c_abi_generics`, and
  `test_l2_1_tuples_incremental` (`--verify-incremental`), verified at debug+O0, release+O2, and
  `CRUX_INTERNAL_RECHECK_INSTANCES=1`.
### L2 slice 2 (`l2-2`: struct destructuring, `match`/`for` patterns, `enumerate()`, `sin_cos()`)

- Untyped and recursive binding destructuring (`src/parser.cpp`, `src/checker.cpp` `Stmt::Block` /
  `check_destructure`): `BindingPattern` parses arbitrary nested `(a, var b, _)`, `{ x, y: z, .. }`, and
  `Type<A> { x, .. }` patterns, allowing omitted struct type names (`let { x, y } = p;`), renames, per-binding
  `var`, and borrowed destructuring (`let { x, y } = &p;` / `let (a, b) = &mut t;` binding shared/mutable references).
- `for-in` destructuring + L1 `.enumerate()` fast path (`src/crux.hpp`, `src/parser.cpp`, `src/checker.cpp`,
  `src/codegen/instances.cpp`): `for (PATTERN in expr)` desugars the pattern via `Stmt::for_enumerate` /
  `for_in_form`. `for ((i, x) in xs.enumerate())` (and `(&mut xs).enumerate()`) compiles arrays, slices, and
  `as_slice()` / `as_mut_slice()` containers to a direct counter loop with zero intermediate tuple-iterator
  allocation; arbitrary `Iterator` implementations fall back to an enumerated loop yielding `(usize, Item)`.
- `match` / `if let` / `while let` tuple & struct patterns (`src/crux.hpp`, `src/parser.cpp`, `src/checker.cpp`
  `check_match_subpattern`, `src/borrowing.cpp`, `src/lowering/expressions.cpp`, `src/codegen/instances.cpp`):
  recursive `MatchPattern` supports tuple `(p1, p2, ..)`, untyped `{ f, f: p, .. }`, and typed `T { f, .. }`
  patterns (plus nested subpatterns inside `.var { .. }` / `ok(p)` / `err(p)`), with refutability/value-range
  field tests, borrow narrowing per field path, and reverse-order cleanup for unconsumed elements. Variant
  sub-patterns (`MatchPattern::Kind::Variant`, 2026-11-28 fix): `(true, .ping)` / `(.v { f: p }, _)` / `(ok(x), _)`
  = a tag field test + path step `MatchArm::match_variant_step | v` then the payload field; a c enum element = a
  raw-value test; E0310 sees the enum column.
- `H7.7` `sin_cos()` & `fast::sin_cos()` (`src/checker.cpp`, `src/lowering/expressions.cpp`,
  `src/lowering/math_fast.cpp`, `stdlib/std/math/fast.cx`): switched from `T[2]` to `(T, T)` `(sin, cos)` per
  D921.
- Tests (`tests/test_compiler.py`): `test_l2_2_struct_and_nested_destructuring`,
  `test_l2_2_for_destructuring_and_enumerate`, `test_l2_2_match_tuple_and_struct_patterns`, plus updated math
  & fast-math tests (`test_float_math_*`, `test_fast_math_*`).

### L2 slice 3 (`l2-3`: tooling — LSP, formatter/`fmt-cx`, editor grammars)

- LSP (`src/checker.cpp`, `src/parser.cpp`, `src/lsp/features_completion.cpp`, `src/lsp/features_navigation.cpp`):
  tuple element hover and `.0`/`.1` dot-completion (`index_member`, `Collector::members`), renamed/nested field
  links (`splice_pattern_elements` span fix, `check_destructure`, `check_match_subpattern`), tuple type-slot
  completion (`type_slot` resetting `commas` inside `(`), `for ((i, x) in ...)` head completion (`probe_texts`
  and `enumerate`), and tuple filtering in `type_definition`. Tested in `test_l2_3_tuples_hover_and_completion`.
- Formatter & `fmt-cx` (`src/formatter.cpp`, `tools/fmt-cx/writer.cx`, `tools/fmt-cx/layout.cx`): tuple types
  `(A, B)`, tuple literals `(a, b)`, `.0`/`.0.1`/`.0.x` chains, destructuring bindings, `for-in` patterns,
  `match` tuple/struct patterns, negative pattern signs in `(-1, { x: -2 })`, and tuple-paren vs call-paren
  spacing (`space_between`). Tested in `test_formatter.py::test_tuples_and_destructuring_patterns` and
  `test_fmt_cx.py`.
- Editor grammars (`editors/tree-sitter-crux`, `editors/vscode`, `editors/zed`): tuple types, tuple literals,
  tuple/struct destructuring, `for`-in pattern heads, `match` tuple/struct patterns, `..` rest patterns, and
  element access `.0`/`.0.1`/`.0.x`, verified via `tree-sitter test` (84/84), VS Code `npm test`, and
  `scripts/check-editor-grammars.py` queries/corpus.
