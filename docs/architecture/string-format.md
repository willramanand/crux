# String interpolation, raw strings, concatenation

Design for text formatting syntax. Follows C# (interpolated strings `$"..."`, raw string literals `"""`, interpolated
string handlers; https://learn.microsoft.com/en-us/dotnet/csharp/language-reference/tokens/interpolated) where it fits
spec §10: formatting into a writer is distinct from allocating text, allocation + allocator choice visible,
format-literal checking = bounded compiler feature (no macros). User call 2026-11-21: C# where possible; the four
deviations below accepted as defaults (D600-D603). Calls D600-D614, D625.

## Problem
- No interpolation, no concatenation, no formatting API. Literals = static `StringView` (spec §10; R2 open), escapes
  spec §3 (`\n \r \t \0 \\ \" \u{HEX}`). Lexer (src/parser.cpp:75-98): one-line `"..."` only, `$` unused.
- Owned `String`, allocators, writers arrive in R5; interfaces (spec §11) later. Design must phase across them.

## Syntax (C# shape)
- **Interpolated:** `$"Hello {name}, {count,5} items, {ratio:F2}"`. Hole = `{expr[,alignment][:format]}`.
  `{{` / `}}` = literal brace. Escapes as in plain literals.
- **Hole split (D604):** `,` / `:` split only at nesting depth 0 (outside `()` `[]` `{}` and nested literals);
  `::` path separator never splits (`{m::count:X4}` = expr `m::count`, format `X4`). Format text runs to the closing
  `}`, no escapes inside it (C#).
- **Alignment:** constant integer expression; `+n` right-aligns (pad left), `-n` left-aligns, width counted in
  Unicode scalars (D605; C# counts UTF-16 units, Crux has no UTF-16 text). Spaces pad; never truncates.
- **Newlines in holes:** allowed in every interpolated form (C# 11). Literal text segments of non-raw strings still
  refuse raw newlines (E0007 rule).
- **Raw literals (C# 11):** `"""..."""`, 3+ quotes; content may hold any run of quotes shorter than the delimiter.
  Single-line: opening + closing on one line. Multi-line: opening quotes end their line, closing quotes start their
  own line; the closing line's leading whitespace is removed from every content line (each line must start with that
  exact whitespace, else error); first + last newline not part of the value. No escapes in raw content.
- **Raw interpolated:** `$"""..."""`; `$$"""..."""` -> holes are `{{expr}}`, single `{` / `}` are content (JSON).
  N dollars = N braces open / close a hole; content brace runs must be shorter than N; a run of N+k braces
  (k < N) before / after a hole = k literal braces + the hole delimiter (C# rule).
- **Not adopted (D606):** verbatim `@"..."` (`@` = attributes; raw literals replace it); C#-only escapes
  (`\a \b \f \v \x \U \e`) - spec §3 escape set stays; culture / `IFormatProvider` (spec §10: locale = library).

## Typing (the deviations)
1. **No bare allocation (D600):** `$"..."` has no standalone runtime type. It must be target-typed: to a handler
   parameter (below) or folded as a constant. `let s = $"{x}";` with runtime holes -> error, fix-its for
   `String.format(...)` / writer forms. C# makes it a `string` (silent allocation).
2. **`+` on text (D601):** only constant `StringView` operands, folded at compile time to one static literal
   (`const GREETING = "Hello, " + NAME;`). Runtime operands -> error naming `$"{a}{b}"` into a target or
   `String.append`. No `string + object` conversion, no implicit `to_string`.
3. **Invariant formatting only (D602):** fixed `.` decimal separator, `,` group separator for `N`, no currency.
4. **Formattable types (D603):** until interfaces (spec §11) only built-ins format: integers (incl. 128-bit), floats,
   `bool`, `char`, `StringView` / `String`. Other hole types -> error. User types + derived enum names: F2.
- **Constant interpolation (C# 10, D607):** every hole a constant `StringView` and no alignment / format -> folds to
  a static `StringView`, usable in `const`. (C# 10 rule; numbers stay runtime until `const fn` formatting, F2.)

## Handlers (C# interpolated string handler pattern)
A handler is a type the compiler lowers `$"..."` into; no intermediate string, no allocation unless the handler
allocates. Lowering of `f($"a{x,4:X}b")` where `f` takes a handler parameter `h: H`:
```
let h = H.begin(literal_len = 2, hole_count = 1 [, receiver/args]) [-> enabled: bool];
if (enabled) { h.literal("a") && h.formatted(x, 4, "X") && h.literal("b"); }
f(h);
```
- Holes evaluated left to right, each once, inside the `&&` chain: an `Append` that returns `false` (buffer full)
  skips the remaining holes **and their side effects** (C# rule, D608; documented gotcha). `enabled = false` (lazy
  log / assert) skips all holes.
- Handler argument (C# `InterpolatedStringHandlerArgument`, D609): a handler may take earlier call arguments into
  `begin` (receiver `w` in `w.write($"...")`, allocator in `String.format(alloc, $"...")`).
- Borrowing: holes are evaluated as ordinary expressions (temporaries end at the statement); `formatted` takes
  `&T`; the handler holds `&mut` of its receiver for the call. Borrow checker sees the lowered calls (no new rules).
- F1 handler set = compiler-known, std-only (sealed list, D610): `std::fmt::Writer` sink (`w.write($"...")`,
  `std::io::print($"...")` once R6 has stdout), `std::fmt::Buffer` fixed buffer
  (`buf.try_write($"...") fails FormatOverflow`, C# `TryWrite` into `Span`), `String.format(alloc?, $"...")`
  (allocator per R5 default-allocator rule), `String.append($"...")`, lazy `assert(cond, $"...")` / debug log.
  User handlers via `interface InterpolationHandler` once interfaces land (F2).

## Format specifiers (C# standard numeric subset, D611)
- Integers: `D[n]` (min digits), `X` / `x[n]` hex, `B[n]` binary (.NET 8), `N[n]` grouped, default = `D`.
- Floats: `F[n]`, `E` / `e[n]`, `G[n]`, `N[n]`, `P[n]` (x100 + ` %`, invariant); default = shortest round-trip
  (C# `R` behaviour); `NaN`, `Infinity`, `-Infinity` (invariant culture symbols).
- `bool` -> `true` / `false` (Crux spelling, D612; C# prints `True`). `char` -> the scalar. Text -> as is.
- Custom picture formats (`"0.00"`, `"#,##0"`) + `C` currency: not adopted in F1 (culture / later, D613).
- **Checked at compile time (D614):** format text is a constant; unknown specifier, precision out of range, or
  specifier vs hole type mismatch -> error at the hole (C# throws `FormatException` at run time). Precision cap = the
  .NET cap (999,999,999) -> representation limit, no arbitrary lower cap.

## Rust comparison (user 2026-11-21: weigh Rust too)
- Same direction as Rust, so kept: `format_args!` = zero-allocation, writer-targeted formatting (our handlers);
  format strings checked at compile time (D614); `write!` into `fmt::Write` returns a `Result` (our
  `Buffer.try_write ... fails`); `{name}` inline capture (Rust 2021 = C# holes, but Crux allows any expression).
- Rust gaps not copied: formatting only through macros (Crux: language syntax, no macros, spec §10); no raw
  interpolated literals with brace-count control (Rust raw `r#"..."#` cannot interpolate; C# `$$"""` can).
- **Debug form (D625):** Rust's `Display` / `Debug` split is useful: `{x:?}` = debug rendering (quoted + escaped
  text, `Option`-style optionals, struct / enum field dump). F1: built-ins only (text quoted, optionals,
  results); F2: derived for user types (`reflect struct`, spec §13) + `interface DebugFormat`. `?` is no C#
  standard specifier, so no clash.
- Rust `{:>8.2}` / `{:#x}` mini-language not adopted: C# `,align` + `:F2` / `:X` chosen (user call).

## Phases + roadmap slots
- **F0 (R2, allocation-free):** lexer `$"`, `"""`, `$$..."""` tokens + hole scanning (nested literals, newline
  rules); parser AST `Interpolated{segments, holes}`; constant `+` folding (D601); constant interpolation (D607);
  D600 error for runtime holes until F1; formatter (`crux fmt` keeps literals byte-identical, formats hole exprs),
  tree-sitter + VS Code grammars (hole injections), LSP semantic tokens / hover / go-to-def inside holes.
- **F1 (R5, with `String` + allocators + writers):** handler lowering + sealed handler set (D610), primitive
  formatting (D611, fast paths: no temp strings, integer digits written backwards into a stack scratch), format
  checks (D614), lazy handlers, `Buffer.try_write`.
- **F2 (after spec §11 interfaces):** `interface Format` for user types, `interface InterpolationHandler`, derived
  fieldless-enum names, `const fn` numeric formatting in constants.

## File map (F0)
src/parser.cpp lexer (:75-98 text literal) + expression parser; src/checker.cpp constant folding + types;
src/formatter.cpp; editors/zed/languages/crux/*.scm + tree-sitter grammar, editors/vscode grammar; src/lsp
semantic tokens / hover; docs/Crux_Language_Spec_v0.md §3 + §10 (amendment lines); docs/manual chapter on text.

## Verification plan
- Lexer / parser tables: every C# raw-literal rule (quote runs, indentation errors, `$$` brace runs, newline holes)
  as conformance cases (`docs/conformance_cases.json`), positive + negative with spans; libFuzzer lexer harness gets
  `$` / `"""` seeds.
- Fold tests: const `+` / const interpolation produce byte-identical static data (IR snapshot), 0 runtime calls.
- F1: format output vectors cross-checked against .NET invariant culture output (generated once, committed, cited);
  shortest round-trip floats vs a reference (Ryu-class) on random + edge vectors; short-circuit + lazy tests count
  hole side effects; borrow tests (hole borrows `&mut` of the receiver -> E0202); no-allocation test (allocator
  counter = 0 for Writer / Buffer forms); perf: `$"{i}"` into Buffer vs hand-written digit loop within 10%.
- Formatter idempotence + grammar corpus cases for every literal form.
