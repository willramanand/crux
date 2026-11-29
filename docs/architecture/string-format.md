# String interpolation, raw strings, concatenation

Design for text formatting syntax. Follows C# (interpolated strings `$"..."`, raw string literals `"""`, interpolated
string handlers; https://learn.microsoft.com/en-us/dotnet/csharp/language-reference/tokens/interpolated) where it fits
spec §10: formatting into a writer is distinct from allocating text, allocation + allocator choice visible,
format-literal checking = bounded compiler feature (no macros). User call 2026-11-21: C# where possible; the four
deviations below accepted as defaults (D600-D603). Calls D600-D614, D625-D626.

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
- **Raw interpolated:** `$"""..."""` (F0). Brace-count form `$$"""..."""` -> holes are `{{expr}}`, single `{` / `}`
  are content (JSON): **deferred, low priority (D626)**, lands only if `{{` / `}}` escapes prove painful in real
  code. When added: N dollars = N braces open / close a hole; content brace runs shorter than N; a run of N+k
  braces (k < N) before / after a hole = k literal braces + the hole delimiter (C# rule).
- **Not adopted (D606):** verbatim `@"..."` (`@` = attributes; raw literals replace it); C#-only escapes
  (`\a \b \f \v \x \U \e`) - spec §3 escape set stays; culture / `IFormatProvider` (spec §10: locale = library).

## Typing (the deviations)
1. **No bare allocation (D600):** `$"..."` has no standalone runtime type. It must be target-typed: to a handler
   parameter (below) or folded as a constant. `let s = $"{x}";` with runtime holes -> error, fix-its for
   `String.format(...)` / writer forms. C# makes it a `string` (silent allocation).
2. **`+` on text (D601):** only constant `StringView` operands, folded at compile time to one static literal
   (`const GREETING = "Hello, " + NAME;`). Runtime operands -> error naming `$"{a}{b}"` into a target or
   `String.append`. No `string + object` conversion, no implicit `to_string`.
3. **Invariant formatting only (D602):** fixed `.` decimal separator, no grouping, no currency.
4. **Formattable types (D603):** until interfaces (spec §11) only built-ins format: integers (incl. 128-bit), floats,
   `bool`, `char`, `StringView`. SA.7 (D-C304): a named type conforming to `std::fmt::Describe`
   (`String`, `io::Error`, user error types) formats as `description()`. Other hole types -> error. User types + derived enum names: F2.
- **Constant interpolation (C# 10, D607):** every hole a constant `StringView` and no alignment / format -> folds to
  a static `StringView`, usable in `const`. (C# 10 rule; numbers stay runtime until `const fn` formatting, F2.)

## Handlers (C# interpolated string handler pattern)
A handler is a type the compiler lowers `$"..."` into; no intermediate string, no allocation unless the handler
allocates. Lowering of `f($"a{x,4:X}b")` where `f` takes a handler parameter `h: H`:
```
h.literal("a"); h.formatted(x, 4, "X"); h.literal("b");   // h = the target (writer / buffer / String)
```
Simplified from C# (spec §1 rule 11: what you see runs):
- **Every hole always evaluated (D608):** left to right, each once, no `bool`-returning appends, no short-circuit.
  A full `Buffer` records the overflow and ignores later appends; `try_write` then fails `FormatOverflow`.
  (C# skips the remaining holes and their side effects - not adopted.)
- **Whole-message laziness only (D609):** `assert(cond, $"...")` / debug log evaluate the message (all holes)
  only when it is emitted, like an `if` around the whole call - visible at the call site by name, never per hole.
  No `begin` / `enabled` / `literal_len` protocol, no C# `InterpolatedStringHandlerArgument`: the target is the
  receiver or first argument (`w.write($"...")`, `String.format(alloc, $"...")`), fixed by the sealed set.
- Borrowing: holes are evaluated as ordinary expressions (temporaries end at the statement); `formatted` takes
  `&T`; the handler holds `&mut` of its receiver for the call. Borrow checker sees the lowered calls (no new rules).
- F1 handler set = compiler-known, std-only (sealed list, D610): `std::fmt::Writer` sink (`w.write($"...")`,
  `std::io::print($"...")` once R6 has stdout), `std::fmt::Buffer` fixed buffer
  (`buf.try_write($"...") fails FormatOverflow`, C# `TryWrite` into `Span`), `String.format(alloc?, $"...")`
  (allocator per R5 default-allocator rule), `String.append($"...")`, lazy `assert(cond, $"...")` / debug log (D609).
  User handlers via `interface InterpolationHandler` once interfaces land (F2).

## Format specifiers (core C# subset, D611)
- Built-in set = `D X x B F E e G` only (spec §1 rule 11: language keeps the core; app-level conveniences such as
  `N` grouping / `P` percent / custom pictures = library functions returning formatted values, F2).
- Integers: `D[n]` (min digits), `X` / `x[n]` hex, `B[n]` binary (.NET 8), default = `D`.
- Floats: `F[n]`, `E` / `e[n]`, `G[n]`; default = shortest round-trip
  (C# `R` behaviour); `NaN`, `Infinity`, `-Infinity` (invariant culture symbols).
- `bool` -> `true` / `false` (Crux spelling, D612; C# prints `True`). `char` -> the scalar. Text -> as is.
- `N`, `P`, custom pictures (`"0.00"`, `"#,##0"`), `C` currency: not built in (D613; `N` / `P` / pictures may come
  as std library helpers, currency = locale library).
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
- **F0 (R2, allocation-free):** lexer `$"`, `"""`, `$"""` tokens (`$$` = D626, deferred) + hole scanning (nested literals, newline
  rules); parser AST `Interpolated{segments, holes}`; constant `+` folding (D601); constant interpolation (D607);
  D600 error for runtime holes until F1; formatter (`crux fmt` keeps literals byte-identical, formats hole exprs),
  tree-sitter + VS Code grammars (hole injections), LSP semantic tokens / hover / go-to-def inside holes.
- **F1 (R5, with `String` + allocators + writers):** handler lowering + sealed handler set (D610), primitive
  formatting (D611, fast paths: no temp strings, integer digits written backwards into a stack scratch), format
  checks (D614), lazy assert / log (D609), `Buffer.try_write`.
- **F2 (after spec §11 interfaces):** `interface Format` for user types, `interface InterpolationHandler`, derived
  fieldless-enum names, `const fn` numeric formatting in constants.

## File map (F0)
src/parser.cpp lexer (:75-98 text literal) + expression parser; src/checker.cpp constant folding + types;
src/formatter.cpp; editors/zed/languages/crux/*.scm + tree-sitter grammar, editors/vscode grammar; src/lsp
semantic tokens / hover; docs/Crux_Language_Spec.md §3 + §10; docs/manual chapter on text.

## Verification plan
- Lexer / parser tables: every C# raw-literal rule (quote runs, indentation errors, newline holes; `$$` brace runs with D626)
  as conformance cases (`docs/conformance_cases.json`), positive + negative with spans; libFuzzer lexer harness gets
  `$` / `"""` seeds.
- Fold tests: const `+` / const interpolation produce byte-identical static data (IR snapshot), 0 runtime calls.
- F1: format output vectors cross-checked against .NET invariant culture output (generated once, committed, cited);
  shortest round-trip floats vs a reference (Ryu-class) on random + edge vectors; tests count hole side effects (all holes run on overflow;
  none when a lazy assert holds); borrow tests (hole borrows `&mut` of the receiver -> E0202); no-allocation test (allocator
  counter = 0 for Writer / Buffer forms); perf: `$"{i}"` into Buffer vs hand-written digit loop within 10%.
- Formatter idempotence + grammar corpus cases for every literal form.

## Implementation notes
- F0 slice 1 (`r2-6-f0`): raw `"""` literals (lexer extent in src/parser.cpp `lex`, value +
  indentation rule in src/source.cpp `decode_raw`, D561 CRLF -> LF in r2-text.md Calls). Open: `$"`
  / `$"""` hole scanning + AST, const `+` / const interpolation folds, D600 diagnostic.
- F0 slice 2 (`r2-6b-interp`, D562 in r2-text.md Calls): `$"` / `$"""` lexed as one Text
  token (src/parser.cpp `scan_interpolated`, `scan_hole`: D604 split, `{{` / `}}`), parser
  `interpolated` -> `+` chain (`Expr::interpolation`), checker `concatenate_text` folds
  D601 / D607, runtime holes / alignment / format = E0901 until F1. Not yet: `const` text
  items, hole-expression formatting (verbatim), conformance json cases.
- F1 core (R5.9a, `r5-9a-fmt-core`, D842 in r5-alloc-collections.md Calls): `std::fmt` Writer / Buffer,
  handler lowering of `buf.try_write($"..")`, int / bool / char / text holes, D614 = E0125. Details:
  r5-alloc-collections.md `### R5.9a`. Not yet: Writer sink handler, floats (R5.9b/c), String.format (R5.9d).
- R5.9b floats: see `## R5.9b` below.

## R5.9b float holes + scalar bit casts (`float-fmt`, 2026-11-29, Vortex friction)

Problem: Vortex HUD / log code had no way to print a float (`{x}` = E0901) and spelled `u8` <-> `i8`
reinterprets as checked `as` (P0004 on 0x80..) or `memory::bitcast<..>`.

- **D1112 bit-cast names = Rust's.** `std::math`: `x.cast_unsigned()` / `x.cast_signed()` on every same-width
  integer pair (8..128 bits, `isize` / `usize`), `f32` / `f64` `.to_bits()` + `T.from_bits(bits)`. Kept Rust
  names (std endian helpers already mirror Rust `from_le_bytes`); rejected `i8.from_bits(u8)` because
  `from_bits` already means "from a raw unsigned pattern" (`Flags.from_bits`, `Ipv4Addr.from_bits`, floats).
  Each is one `bitcast`, safe (Plain -> Plain); `as` stays the value conversion.
- **D1113 scalar static calls.** `f32.from_bits(b)` was E0110 (the dotted name read as a module path; only the
  compiler-known `T.from_be` family and `char.from_u32` worked). checker `scalar_static`: a single-dot call
  whose root is a scalar type name finds a non-receiver fn of that exact name in this module, an imported
  module or an imported symbol's module (impl_method's home set); two homes = E0101; none -> the old path.
- **D1114 f32 shortest = generalized d2s.** `format_shortest(neg, mant, exp, mbits, bias)` runs Ryu's d2s with
  the f64 tables for both widths: the 125-bit table precision covers any mantissa up to 53 bits and the
  `q <= 21` / `q < 63` trailing-zero tests are exact for smaller inputs (just not minimal work). Checked against
  a Python search oracle (fewest digits that round back, closest to the exact value) + 20k random f32
  round trips through `parse_f32`. No f2s tables.
- **D1115 hole lowering.** `{v}` / `{v:F3}` on an `f32` / `f64` -> `fmt_float(v as f64, bits, align, spec,
  digits)` on the handler (`Buffer`, `io::Printer`); `f32` travels as its exact f64 plus `bits = 32` so the
  shortest form uses f32 digits. Default = std `format_f64` / `format_f32` layout (ECMAScript ranges, `.0` on
  integral values, `1e21`, `-0.0`; same as `std::json`), not .NET `R` (`42`, `1E+21`): a float hole always
  reads as a float. Fixed = exact `BigInt` (m * 5^n shifted by e + n, round half to even on the dropped bits):
  C / Rust / Python results, vectors from CPython `format(x, ".Nf")`. Digits past 1074 (the longest exact f64
  fraction) are zeros the handler writes without storage, so `F999999999` needs no 1 GB scratch; a hole's
  stack scratch is 1392 bytes for `F`, 32 for shortest.
- **D1116 specifiers.** Floats take nothing or `F[n]`; `F` alone = `F2` (.NET `NumberDecimalDigits`); `D X x B`
  on a float and `F` on an integer = E0125 (.NET prints `5.ToString("F2")` = `5.00`; refused: an integer
  hole asking for fraction digits is more likely a wrong variable). `E e G` stay E0901 (R5.9c).
- **D1117 non-finite text** = `NaN` / `Infinity` / `-Infinity` (spec D611, .NET invariant) for every float
  spec; NaN sign / payload ignored. `-0.0` keeps its sign in both forms (`-0.00`), as C / Rust / Python /
  .NET Core 3+.
- API: `Buffer.write_f64` / `write_f32` / `write_f64_fixed(v, digits: u32)` / `write_f32_fixed` (whole or
  nothing, run-time digits); `std::string::float.format_f32`, `format_f64_fixed` / `format_f32_fixed`,
  `fixed_len_bound`, `FIXED_EXACT_DIGITS`; handler helpers `fmt::special_text` / `shortest_text` / `fixed_text`.
- Files: stdlib/std/{fmt.cx, io/stdio.cx, math.cx, string/float.cx}, src/checker.cpp (`hole_format`,
  `interpolation_handler`, `scalar_static`), scripts/gen_fmt_float_vectors.py -> tests/vectors/fmt_float.json
  (1129 cases), manual ch 29 + ch 3.
- Verification: test_fmt_float_vectors (O0 + O2), test_fmt_float_round_trip (20k f64 + f32 shortest, 20k
  `F17` on [1, 2)), test_fmt_float_print (Printer), test_scalar_bit_casts, test_fmt_rejects rows; all fail
  on the base binary.
- Not yet: `E e G` (R5.9c); a fast path for small `F` precisions (BigInt each hole, ~2.7 KB zeroed stack);
  shared Buffer / Printer hole formatter (hardening-debt R6a.4e row).
