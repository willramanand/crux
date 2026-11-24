# R2 bounded text slice (allocation-free)

Status: steps 1-4 done (`r2-1-char`, `r2-2-match`, `r2-3-strview`, `r2-4-utf8`). Roadmap: `ROADMAP.md` `## R2 Bounded text slice`.

## Problem

Crux has no text type a program can hold. Text literals lex (E0007 escapes) but are E0901 in expressions;
there is no `char`, no byte literal, no UTF-8 decode. Spec §10 (byte vs scalar length), core-ergonomics D650
(`'a'..='z'` ranges) and string-format D612 (`char` -> the scalar) already assume `char`. R2 adds the
allocation-free core: `char`, static `StringView` literals, a `std::string::utf8` module in Crux, and the F0
text syntax. Owned `String`, allocation and lossy replacement wait for R5 (allocator).

## Approach

- `char` = built-in named type, one Unicode scalar value (0..=0x10FFFF minus 0xD800..=0xDFFF), 4 bytes,
  `u32` representation (`i32` in IR, unsigned compares). Not an integer: `Type::integer()` is false, so every
  arithmetic / wrapping / bit operator rejects it through the existing E0102 path; compares accept it.
- Literals decode in the lexer (bounded: at most one scalar + one escape), so the checker never re-parses
  them. `'x'` -> `Expr::Integer` with `literal = Char`, `b'x'` -> `Expr::Integer` with `literal = Byte`
  (type `u8`). No new `Expr` kind: borrow analysis (lane A) and lowering see an ordinary constant.
- `c as <integer>` = `c as u32` then the normal checked integer cast; `as u32` emits no instruction (same
  width); `as i64` / `as u64` emit one `zext`. `x as char` is rejected: `char.from_u32(x): char?` is the one checked
  entry (constant out of range = E0501; run time -> `null`). It is a `Cast` node with an optional target, so
  no new node kind either.
- `StringView` (step 3) = `{ptr, len}` like `Slice<u8>` with a UTF-8 invariant; literals are static data.
  `std` (step 4) is the first Crux-source package shipped with the compiler (`stdlib/`).
- Untrusted input: every UTF-8 decoder (lexer escapes, `utf8::validate`, `decode-next`) is bounded and
  rejects overlong / surrogate / > 0x10FFFF forms; step 7 audits it.

## File map

| Area | Files |
| --- | --- |
| Lexer char / byte literals (`'` / `b'` always start one) | `src/parser.cpp` (`lex`, primary), `src/source.cpp` (`decode_char`), `src/crux.hpp` (`Token::Char`, `Expr::literal`) |
| `char` type predicates | `src/source.cpp` (`Type::bits`), `src/crux.hpp` (`Type::character`) |
| Checker | `src/checker.cpp` (Integer literal, `hint`, Binary compare / reject, Cast, `char.from_u32`) |
| Lowering | `src/lowering/expressions.cpp` (`Backend::cast`, optional `into`) |
| Tests | `tests/test_compiler.py` (`test_char_*`) |
| std package (step 4) | `stdlib/std/string/utf8.cx`, `src/modules.cpp` (`request` std fallback, `std_root`), `src/config.hpp.in` + `CMakeLists.txt` (`CRUX_STDLIB_DIR`) |
| Vectors | `tests/vectors/utf8.json` -> `test_utf8_vectors` (generated fixture) |

## Steps

- [x] 1 built-in `char` (`r2-1-char`): type, `'a'` / `'\n'` / `'\u{1F600}'`, `b'a'`: u8, compares, `as`
  integer, `char.from_u32`, arithmetic rejected. Check: `test_char_*` lexer edge cases + checker rejects,
  O0 + O2 run, IR `as u32` = no instruction.
- [x] 2 `char` + integer patterns in `match` (`r2-2-match`): literal arms, `'a'..='z'` / `0..=9` ranges,
  or-patterns (D650 subset), exhaustiveness = `_` or full domain coverage. Check: `test_match_value_*` O0/O2
  run, rejects (E0310 / E0311 / E0312), IR `switch` + range `icmp ule`.
- [x] 3 string literal -> static `StringView` (`r2-3-strview`) (no allocation), `.bytes(): Slice<u8>`, `.byte_len()`; literals
  typed without import, `StringView` name needs import (ROADMAP line). Check: IR = one private constant +
  `{ptr, len}`, run tests, E0901 removed for text expressions.
- [x] 4 (`r2-4-utf8`) `stdlib/` package `std` + `std::string::utf8` in Crux: `validate`, `decode_next(Slice<u8>, usize):
  Decoded?` (yields `char`), `encode(char, SliceMut<u8>)`, `scalar_count`. Check: oracle vectors (shared JSON ->
  generated Crux fixtures), O0/O2, Windows + Linux.
- [x] 5 (`r2-5-view`, D554-D557) minimal `unsafe fn` + one reviewed retype primitive -> `utf8::view(Slice<u8>): StringView fails
  Utf8Error`. Check: safe callers cannot retype; unsafe call outside `unsafe` = diagnostic.
  Revisit D548 here: views of borrowed slices make a StringView field in a plain struct unsound ->
  `ref struct` / borrowed-struct rule (spec section 6) before `view` ships.
- [x] 6 F0 text syntax (`string-format.md` F0): `$"..."`, raw `"""`, `$"""` lexing + AST, const `+` / const
  interpolation folding (D601, D607), runtime holes = error until R5 (D600). Check: string-format.md
  verification (lexer tables, fold IR).
- [x] 7 (`r2-7-end`, D563) phase end: security review (UTF-8 validation + lexer escapes = untrusted input: bounds, overlong,
  surrogates, truncation), fuzz seeds for `utf8::validate` / `decode_next` and char literal lexing, audit
  `docs/audits/<date>-r2-security.md`, phase gates G1 G8 G2 G7 G3, sign-off checklist in ROADMAP.

## Lane split (ROADMAP split rule)

| Lane | Work |
| --- | --- |
| B (core) | steps 1-7: lexer, parser, checker, types, lowering, `stdlib/`, runtime, tests, this doc, spec clarifications |
| A (borrow) | none expected (`char` / `StringView` are Copy views); a `StringView` borrow-shape check if step 3 needs one |
| C follow-ups | Tree-sitter + TextMate: `'x'` / `b'x'` / `'\u{..}'` char tokens, `char` builtin type; formatter: `Token::Char` printed verbatim (done), fixture; LSP hover shows `char` + scalar; manual: `char` section in 03-types + E0008 / E0009 in 13-diagnostics (regenerate `diagnostic_index.inc`); conformance cases for char literals; later steps: StringView / utf8 manual + grammar for `$"`/`"""` |

## Verification plan

Per step: targeted `python tests/test_compiler.py <build>/cruxc.exe <work> -k test_char` (or the step's
prefix) + `gates.ps1 -Gates G1,G2` on the rebased tip (FAST MODE). Phase end: G1 G8 G2 G7 G3 + G4 Linux,
fuzz seeds, security audit.

## Calls

534. D534 (1): `char` is not an integer: no `+ - * / %`, bit ops or wrapping ops on it (E0102 "char has no
     arithmetic; convert with `as u32`"). Offsets go through `as u32` + `char.from_u32`.
535. D535 (1): `c as T` accepts every integer `T` (value = scalar as `u32`, then the normal checked cast, so
     `'\u{1F600}' as u8` traps P0004 / constant E0501). `x as char` is E0102: use `char.from_u32`.
536. D536 (1): new lexer codes: E0008 = malformed char / byte literal (empty, unterminated, more than one
     scalar, bad escape, surrogate or > 0x10FFFF escape); E0009 = byte literal outside ASCII (`b'é'`,
     `b'\u{..}'`). `b'\xNN'` escapes deferred (no `\x` in text literals either).
537. D537 (1): char literal escapes = text literal escapes (`\n \r \t \0 \\ \" \u{..}`) plus `\'`; text
     literals also accept `\'` for symmetry.
538. D538 (1): match ranges on `char` moved to step 2 (match has no literal patterns yet); step 1 ships
     compares only.
539. D539 (2): integer / char `match` without `_` must cover the whole domain by its literals + ranges
     (char = 0..=0x10FFFF minus surrogates); otherwise E0310 naming the first uncovered value.
540. D540 (2): overlapping patterns (shared value between any two patterns, also inside one or-pattern) =
     E0311 error, like a duplicate enum arm (spec §7: no fallthrough; spec silent on overlap). Lowering may
     then test patterns in any order.
541. D541 (2): empty range `5..=3` = new E0312; half-open `a..b` in a pattern = E0003 (D650: inclusive only).
542. D542 (2): or-patterns only over literals / ranges this step; enum or-patterns (`.quit | .close`, need
     same bindings per alternative, borrow-visible) wait for a later step.
543. D543 (2): `match &x` on an integer / char = E0102 (no bindings, so a borrowed scrutinee buys nothing);
     pattern bounds are literals only (`-` allowed), no named constants yet.
544. D544 (3): `StringView` = compiler-known Named type `std.string.StringView` (shown
     `std::string::StringView`), Copy, laid out / passed like `Slice<u8>`, no borrow facts: every view
     this step is a static literal. Views over runtime bytes (step 5 `utf8::view`) need it to carry a
     loan (lane A).
545. D545 (3): identical literals in one module (CGU backend) share one `private unnamed_addr constant`
     (NUL-terminated, `len` excludes the NUL); across CGUs they are separate globals (LLVM may merge).
546. D546 (3): until `std` ships as source, `import std::string::StringView [as X];` and the qualified
     `std::string::StringView` resolve to the built-in; bare `StringView` without import = E0100 naming
     the import. `String` stays E0901. A text literal is not a constant expression yet (`const` = E0901).
547. D547 (3): `.bytes()` / `.byte_len()` are checker-intercepted like `len()`; the result of `.bytes()`
     has no loan, so it works as a call argument / subslice base but `let b = s.bytes();` is E0902
     (reference liveness) until lane A gives literal views a static provenance.
548. D548 (3): a StringView field is allowed in an ordinary struct for now (static data only); spec
     section 6 restricts borrowed fields to `ref struct` - enforce with D544's loan (step 5).
     Superseded by D555.
549. D549 (4): `std` ships as Crux source in `stdlib/` (`CRUX_STDLIB_DIR`, the source tree, set at
     configure). LEAD OVERRIDE (step 5, user review): `std` is a reserved root - every `std.*`
     import resolves to `stdlib/`; a local module file under `std` is E0116 (D554), never a silent
     shadow (supply-chain / confusion risk). `examples/imports` moved its fixture tree to `kit/`.
     `std::string::StringView` stays the built-in (D546).
550. D550 (4): `validate(Slice<u8>): bool` plus `first_error(Slice<u8>): Utf8Error?` = `{offset, kind}`
     (spec: offset of the first invalid sequence + kind). `Utf8ErrorKind` = stray_continuation,
     invalid_lead (0xF5..=0xFF), overlong (0xC0 / 0xC1 too), surrogate, too_large, bad_continuation,
     truncated. Offset = start of the bad sequence; the second-byte range check precedes truncation
     (`E0 80` = overlong, `ED A0` = surrogate, `F4 90` = too_large even when cut short).
551. D551 (4): `decode_next(bytes, at): Decoded?` (`{scalar: char, length: usize}`) = null at / past the
     end and on an invalid sequence; the reason comes from `first_error`.
552. D552 (4): `encode(c, out: SliceMut<u8>): usize` writes at `out[0..]`, returns 1..=4, or 0 and writes
     nothing when `out` is shorter than `encoded_len(c)` (no `fails`: 0 is never a valid length).
553. D553 (4): `scalar_count(bytes): usize?` = null when `bytes` is not well-formed.
554. D554 (5): E0116 = an import of `std` / `std::*` while a local module file exists at that path
     (outside `stdlib/`). Std modules load once per compilation under the key `std#<name>`, shared by
     every importing package (source plans included). `doc-examples-std` now checks `stdlib/`.
555. D555 (5, replaces D548): StringView is a borrowed type (spec section 6 `ref struct` storage
     rule): locals, parameters, returns and `&StringView` only. A struct field, enum payload or
     `own` payload of StringView (or `StringView?` / a Result holding one) is E0204; an array of
     StringView is E0901 like other borrowed elements. No `ref struct` yet, so no struct may hold
     one; `ref struct` fields come with spec section 6 borrowed structs.
556. D556 (5): minimal unsafe = `unsafe fn` (declaration modifier) + `unsafe { }` block statement.
     Calling an unsafe fn outside an unsafe block = E0830. Spec section 15 wins over the step plan
     ("body is unsafe context"): an unsafe fn body is NOT an implicit unsafe block, so `view` and
     any unsafe fn wrap their unsafe calls in `unsafe { }` (user review). The one retype
     primitive `StringView.from_utf8_unchecked(Slice<u8>): StringView` is recognized only in
     units loaded from the shipped stdlib/ (`Unit::shipped_std`, std#key) and only inside
     `unsafe { }` (E0830); elsewhere the spelling is an unknown module alias (E0110), so safe code
     has no path to it. Lowering = identity Cast (same {ptr, len}, no copy).
557. D557 (5): the borrow engine (lane A) does not track loans through StringView values, so a view
     of borrowed bytes is "transient": a call returning a StringView-holding type with a borrowed
     argument (Slice / reference / StringView), `try` of one, or a borrow-returning call taking
     one. A transient value may only be a call argument, `try` operand or `.byte_len()` receiver;
     binding, returning, `.bytes()`, `&`, match / if-let scrutinee = E0902. So `view` never
     outlives the call that made it (returning a view of a local array is rejected), at the cost
     of rejecting `let v = try utf8::view(b);` and views of param slices returned with the
     param's lifetime. Lift when lane A gives StringView values loans (then StringView =
     `contains_borrow`, view's result loan = its argument's).
558. D558 (5 fix): `&mut T` / `SliceMut<T>` where T holds a view (`stores_borrow(T)`) = E0901 at
     `resolve_type`. Else a callee given a transient view could store it through `&mut StringView`
     (`*out = t`) past the call D557 bounds it to (dangling stack read in safe code). Shared
     `&StringView` stays legal. Lift with D557 when StringView carries loans.
     D557 + D558 lifted by D776 (dogfood-fixes.md Calls): StringView carries loans.
561. D561 (6): raw `"""` literal line breaks read as LF whatever the source uses (CRLF -> LF; a lone
     CR inside a multi-line raw literal = E0007), so the value never depends on checkout line
     endings (git autocrlf). C# keeps the source newline. Blank content lines may be shorter than
     the closing indentation (C#); a non-blank line not starting with it = E0007.
562. D562 (6): F0 diagnostics: runtime `+` operand = E0102 (D601 is permanent); runtime
     hole and any hole alignment / format = E0901 ("needs R5", lifted by F1 handlers);
     hole / text shape errors = E0007; stray tokens in a hole = E0003. A multi-line raw
     literal with no content line = E0007 (C# also refuses it).
563. D563 (7): `$"{$"{...}"}"` nesting shares the stack-derived nesting limit (E0002, 1365
     levels on the 256 MiB frontend stack) instead of its own fixed cap; a parse scans each
     interpolated literal once (scan table shared with hole parsers), so nesting costs linear time.
     Text constants (`const X: StringView`) stay E0901 (not small: bindings, cross-module reads
     and lowering are scalar-only) -> debt.

## Implementation notes

- 1: `'` (and `b'`) always starts a char literal (no lifetimes in Crux, so `'` has no other use);
  `scan_char_literal` reports E0008 when no closing `'` follows the scalar / escape. The token text stays the source spelling (formatter prints it verbatim); the parser
  turns it into `Expr::Integer` with decimal `text` and `literal`. `scan_char_literal` (source.cpp) is
  shared by both, so validation lives in one place. `Type::bits("char") = 32`, `integer()` false: IR `i32`,
  layout 4 bytes, compares unsigned. `char.from_u32` is intercepted by spelling in the checker (`hint`,
  `validate_qualification`, Call) and becomes a `Cast` to `char?`; lowering `into` stores the
  `x < 0xD800 || 0xE000 <= x <= 0x10FFFF` flag + value. Formatter prints `Token::Char` verbatim (checked by
  hand). Debt: `hardening-debt.md` `char |` lines.
- 2: `MatchArm::values` (crux.hpp) = `ValuePattern{low, high}` list; parser `pattern_literal` (optional `-`,
  Number / Char token) and `..=`; lexer gained `..` / `..=` and stops a number before `..` (`0..=9`).
  Checker `check_value_match`: bounds checked with the scrutinee type as hint (E0501 out of range, E0102 type
  mismatch), intervals sorted -> overlap (E0311) + coverage sweep (E0310); arm bodies share
  `match_arm_body` with the enum path. Lowering `matching_values`: literals -> one `switch_` (<= 4 cases =
  icmp chain, builder rule), ranges -> `sub` + `icmp ule` chain on the default edge. Borrow analysis needs no
  change: value arms have no symbols and integers carry no tag facts. Lane C follow-ups: formatter `..` /
  `..=` / `|` spacing in patterns, grammars, manual ch 8 prose for value patterns + E0312. Debt: `match |`
  lines.
- 3: parser turns a `Token::Text` primary into `Expr::Integer` with `literal = Text` and the decoded bytes in
  `text` (no new node kind, as for char); checker types it `StringView` (no constant), `hint` too.
  `array_method` answers `bytes` / `byte_len` on a StringView receiver; the call becomes a `Cast` node
  whose lowering (`Backend::cast`) is identity (`bytes`) or `extractvalue 1` (`byte_len`). Lowering
  `text_view` (types.cpp) emits `@.text.N` once per distinct literal + two `insertvalue`; `ir_type`,
  `layout_step`, `Phases::layout` and debug types treat StringView like `Slice<u8>`. Import: modules.cpp
  `follow` records `Unit::builtin_types` instead of loading a module. Step 2 carry: E0311 sweep keeps
  the furthest-reaching interval and lists further clashes as related locations; `-'a'` in a pattern
  = E0003. Debt: `strview |` lines.
- 4: `stdlib/std/string/utf8.cx` = one private `step(bytes, at)` decoder (RFC 3629 table: lead class,
  second-byte low / high bound, continuation loop) behind validate / first_error / scalar_count (ASCII
  byte fast path) and decode_next (`char.from_u32` builds the scalar). modules.cpp `request` probes the
  local path first, then `std_root()` (canonical `CRUX_STDLIB_DIR`, once). Vectors: 58 decode + 13
  encode (Kuhn-style: boundaries, noncharacters, overlong, surrogates, > U+10FFFF, 5/6-byte leads,
  truncation, stray continuations); the fixture checks validate, first_error offset + kind, scalar_count,
  a decode_next walk up to the error, encode bytes + encoded_len + short buffer = 0 + round trip; returns
  the failing vector index. Run O0 + O2 on Windows and Linux (WSL ext4 clone, targeted tests).
  Step 3 carry: `&StringView` auto-derefs for `bytes()` / `byte_len()`; E0311 primary = later arm in
  source, related = earlier arms it overlaps. Linux: IR body regexes now allow function attributes.
  Perf note (one run each, Release, CPU time, 64 KiB x 64000 passes = 4.2 GB, host lease): ASCII Crux
  5592 MB/s vs C twin (clang -O2, same algorithm) 4709 MB/s; mixed 1-4 byte Crux 1087 vs C 1284 MB/s
  (0.85x). No gate. Debt: `utf8 |` lines.
- C (lane C follow-ups, `c-r2-follow`): Tree-sitter `char_literal` token (expressions, scrutinees,
  patterns) + `range_pattern` / `or_pattern` / `negative_literal` (half-open `..` and `-'a'` stay
  rejected as in the parser), wrapping ops `+% -% *%` (tests/formatter/wrapping fixtures failed
  editor-grammars on main); highlights @character, StringView builtin, `..=`. TextMate
  `constant.character` + escape captures, StringView `storage.type.view`, `..=` range operator.
  Formatter: `..` / `..=` tight, a `-` before a number after `{ , | ..=` = prefix sign (parser
  pattern_literal gives it no Prefix role); fixture `tests/formatter/text.*.cx`. LSP `literal_site`
  hover: char = `U+XXXX (n)`, byte = value + hex, text = StringView + decoded byte_len (lexer helpers on a
  scratch Source). Manual ch 3 `char` / StringView / utf8 sections, ch 8 `Matching values`; conformance
  `test_char_lexing_and_value_match_conformance`. `unsafe` already in both grammars (no change).
  Debt: `char |` / `match |` / `strview |` / `utf8 |` lane C lines closed or narrowed.
- 5: parser: `unsafe` before `fn` sets `Function::unsafe_function`; `unsafe` before `{` in a statement
  = Block with `Stmt::unsafe_block`. Checker: `unsafe_depth` (Block, reset per body); E0830 in the
  Call path after resolution; `retype_primitive()` beside the `char.from_u32` intercepts (hint,
  qualification, Call) -> Cast to StringView, lowered by `Backend::cast` as identity. D557 transient
  tracking = `Expr::transient_view` + `view_consumer` (set by `consume_view` for call arguments,
  `try`, `byte_len`; any other `expression()` of a transient value = E0902). D555 storage ban =
  `stores_borrow()` at struct fields, enum payloads, `own` and array elements. `view` = first_error
  then `unsafe { return ok(StringView.from_utf8_unchecked(bytes)); }` with a SAFETY comment. D554:
  modules.cpp `request` probes the local path for every `std.*` import (E0116) then always routes
  to `std_root()`. Run O0 + O2 Windows; Linux targeted (WSL mirror). Debt: `unsafe |`, `view |`.
- 6 slice 1 (`r2-6-f0`, D561): c1 carries first: `type_arguments_follow` memoizes verdicts per `<`
  token; one `scan_type_arguments` pass keeps every open `<` on a deque (height / paren base each),
  pops closers from the back, paren-crossed `>` from the front -> linear (test hook
  `CRUX_INTERNAL_TYPE_SCAN=1`, `test_generic_rule_scan_linear` 4n/n <= 4.4); E0901 pinned at each
  checker type site (all go through `resolve_type_shape`). Raw `"""`: lexer finds the extent (opening
  run N, next run == N closes, longer = E0007); `decode_raw` (source.cpp, via `decode_text`) checks
  shape + indentation and builds the value, so a raw literal is an ordinary `Token::Text` ->
  static StringView, formatter verbatim. Slice 2 (open): `$"..."` / `$"""` holes, const `+` /
  interpolation folding (D601 / D607), D600 runtime-hole error, conformance cases.
- 6 slice 2 (`r2-6b-interp`, D562): slice 1 carry: any lone CR in a multi-line raw literal =
  E0007 (was only at a line end, so a lone CR first break read as LF); `"""`+LF+`"""` refused.
  `$"` / `$"""` = one Text token (`scan_interpolated` / `scan_hole`, src/parser.cpp); parser
  `interpolated` re-lexes each hole range (`lex_range`) into an inner Parser and builds a
  left `+` chain marked `Expr::interpolation`; raw form masks holes as U+0001 so decode_raw
  keeps the indentation rule. Checker `concatenate_text` folds `+` / holes of constant text to
  one literal (IR: one `@.text.N`), else D562 errors. Formatter verbatim. checker.cpp:543 G8
  carry: already clean on main tip (no change). Left: text constants (`const X: StringView`),
  conformance json cases, hole formatting, spans after the first hole in raw `$"""` errors.
- 7 phase end (`r2-7-end`, D563): step 6 review carry first: parenthesised const `+` chains fold
  (generic binary path folds once a checked operand is StringView), comments skipped in holes,
  escape / segment / raw-after-hole diagnostics at the real offset (decode_text span = escape when
  the token span is exact; raw holes masked byte for byte). Security review
  `docs/audits/2026-11-21-r2-security.md`: two fixes (nesting bound T2, linear nested scan T3),
  `crux-fuzz-utf8` harness + `tests/fuzz/utf8` / `tests/fuzz/text` seeds (all frontend replays),
  Linux libFuzzer short runs. Text constants kept as debt.
- R5.5c (owned `String`, `r5-alloc-collections.md` `### R5.5a` / `### R5.5b`): the allocation-free slice above stays
  as written; `std::string::String` (an `ArrayList<u8>` that only holds well-formed UTF-8) sits beside it in
  `std/string.cx`. `StringView` stays compiler-known (`import std::string::StringView;`), `utf8::first_error` /
  `maximal_subpart` back `String.from_utf8` / `from_utf8_lossy`. Manual ch 3 "Owned text: `String`" (String vs
  StringView table, bytes in / text out, `try_` forms); debugger views show a `String` as its text. Runtime
  `$"..."` holes (D600) stay `E0901` until R5.9 formatting.
