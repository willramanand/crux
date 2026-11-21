# Core ergonomics (phase L)

Nine everyday features modern users expect, each checked against spec §1 rule 11 (feature filter). Models: C#,
Rust, Zig, Odin. User 2026-11-21: all nine approved, roadmap in this order. Calls D627-D652. Placement: phase L after
R4d (interfaces + closures exist) and before R5, so R5 std code is written with them (dogfood rule); item 9 in R9.

## 1. Range `for`, ranges, slicing (resolves r4-foundations.md D103 open question)
- **Syntax (D627):** `for (x in expr) { }` - parens like C-style `for` / `while` (C# `foreach (var x in xs)` shape,
  Crux keeps one `for` keyword). Index form `for (i, x in xs)` (Odin / Go): `i: usize`, no tuple needed.
- **Ranges (D628):** `a..b` half-open, `a..=b` inclusive (Rust). Value type `std::ops::Range<T>` /
  `RangeInclusive<T>` for integer T (two fields, copyable). `..b`, `a..` only in slicing. No C# `^1` from-end index
  (D629: one obvious way; `xs[xs.len() - 1]`, `xs.last()`).
- **Element binding (D630):** over arrays / `Slice<T>`: `x: &T` (no copies; reads through like any `&`).
  `for (x in &mut xs)` over `T[N]` / `SliceMut<T>` -> `x: &mut T`. Ranges yield values. The loop holds a loan on
  the sequence (spec §6): mutating / growing it in the body = ordinary borrow error.
- **Protocol (D631):** compiler-known fast paths for ranges, arrays, slices, `StringView` (`.scalars()`, `.bytes()`)
  lower to an index loop (bounds check hoisted, filter (c)). Anything else implementing `std::iter::Iterator`
  (`next(self: &mut Self): Self.Item?`) lowers to `while let x = it.next() { }`. Fixed protocol, no macro.
- **Slicing (D632):** `xs[a..b]`, `xs[..b]`, `xs[a..]`, `xs[..]` on arrays, slices, `StringView` (scalar-boundary
  checked, spec §10) -> view borrowing the source; `xs.slice(a, b)` stays as the method form. `&mut xs[a..b]` ->
  `SliceMut`. Bounds-checked, panics `P0002`-class like indexing.
- Rust: same ranges / `for in`; not taken: `into_iter` by-value magic (Crux: explicit `move` drain API in std).

## 2. Tuples, multiple returns, destructuring
- **Tuple type (D633):** `(A, B, ...)`, 2+ elements (no 1-tuples, no `()` unit: `void` stays). Literal `(a, b)`,
  access `t.0`. Optional element names (C#): `fn bounds(v: Slice<f32>): (min: f32, max: f32)` -> `r.min`; names are
  documentation + access only, types match by position. Structural (spec §5 fundamental constructor rule).
  Copyable when all elements are; layout = anonymous struct (implementation order, not C ABI: extern C refuses
  tuples, E-code with "use a `c struct`" fix).
- **Multiple return (D634):** = returning a tuple; `fails` composes: `fn split(s): (StringView, StringView) fails E`.
- **Destructuring (D635):** `let (a, b) = f();`, `let (_, b) = ...`, `let { x, y } = point;` (struct, field names;
  `{ x: px, y }` renames), nested. Moves / copies per element by ordinary rules; `let (a, ..) = t` ignores rest.
  Same patterns in `match` arms and `for ((k, v) in pairs)`. Assignment destructuring `(a, b) = (b, a);` (swap,
  D636; evaluates right side fully first).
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

## 6. Default parameter values + named arguments
- **Defaults (D645):** `fn draw(sprite: &Sprite, flip_x: bool = false, scale: f32 = 1.0)`; default = constant
  expression (same rule as field defaults, spec §9 Construction, destruction, and defer: no calls, allocation, side effects); defaulted params
  after required ones; not on `params` (variadics.md) or `extern C` functions.
- **Named args (D646, C# syntax):** `draw(sprite, scale: 2.0)`; positional first, then named in any order; each
  param once; arguments evaluate in **written** order (C# rule, filter (e)). Parameter names become public API
  (`crux api` lists them; renaming = breaking change, flagged by the API diff).
- Call-site sugar only: callee ABI unchanged, function pointers carry no defaults / names (D647).

## 7. Default method bodies in interfaces
- **D648:** an interface method may have a body; an `impl` may omit it (uses the default) or define it. The default
  can call other interface methods (static dispatch on `Self`; `&Interface` vtables point at the default).
  No default associated types (spec §11 stays), no specialization.

## 8. `match` refinements
- **Guards (D649):** `.damage { amount } if amount > 10 => ...` (Rust). Guarded arms never count for
  exhaustiveness. Guard evaluates after bindings; may borrow bindings, not move them.
- **Or-patterns + ranges (D650):** `.quit | .close => ...`; integer / `char` ranges `0..=9`, `'a'..='z'`
  (inclusive only in patterns; half-open `a..b` refused in patterns, Rust 2021 rule). Same bindings in every
  alternative of an or-pattern.
- **Slice patterns (D651):** `[]`, `[x]`, `[first, .., last]`, `[head, rest @ ..]` over arrays / slices; `rest`
  binds a sub-view. Lowers to length compare + index (filter (c)).

## 9. Generators (deferred, R9)
- **D652:** `gen fn numbers(n: u32): u32 { ... yield i; ... }` returns an anonymous `Iterator` type; lowers with the
  same state-machine transform as `async` (spec §12), no allocation (the state lives in the returned value).
  Designed + built in R9 after async lowering exists; recorded here so the R9 design reuses it.

## Phase L steps (one builder step each, slices if > 1 h)
L1 range `for` + ranges + slicing (1) · L2 tuples + destructuring + multi-return (2) · L3 `test` + `assert` + runner
(3) · L4 `@embed` (4) · L5 labeled break / continue (5) · L6 defaults + named args (6) · L7 interface default bodies
(7) · L8 match guards / or / range / slice patterns (8). Each step: spec amendment lines (§4 / §5 / §7 / §11),
parser + checker + lowering, formatter, tree-sitter + VS Code grammars, LSP (hover / completion / signature help /
semantic tokens), manual chapter section, conformance cases.

## Verification plan
- Per step: positive + negative conformance cases with exact diagnostics; IR checks for the zero-cost lowering
  claims (range / slice `for` = index loop without iterator calls, tuple = aggregate, label = branch, defaults =
  constants at call site, guards = branches); borrow tests (mutation inside `for`, destructuring moves, guard moves
  refused); formatter idempotence + grammar corpus; LSP tests for new syntax.
- L3: runner restart-after-panic, filters, JSON schema, timeout; L4: package-escape refusals (`..`, symlink),
  cache invalidation on content edit (security review: untrusted path input at the build boundary).
