# Friction log

Language / std / tooling pain found while writing real Crux (dogfood std code from R4, self-hosting S, Rhift G).
One entry per pain point. Reviewed at each phase end: each entry -> spec amendment, std addition, roadmap item, or
"won't fix" with reason. Never silent hacks.

Entry format:

```
## <date> <phase/step> <short title>
- Hurt: what was hard / impossible / verbose (code sample, <= 10 lines)
- Workaround: what was done instead
- Proposal: language / std / tool change
- Outcome: (filled at phase-end review) amendment / roadmap / won't fix + why
```

## Entries

## 2026-11-20 M step 2 (manual ch. 07) defer holds its loan to block exit
- Hurt: a deferred call's `&mut` argument is borrowed from the `defer` line until the block ends, so a second
  `defer` on the same place (or a later field write) is E0202:
  `defer bump(&mut counter); defer bump(&mut counter);` -> `E0202: access conflicts with exclusive loan at 13:16`
- Workaround: one `defer` calling a helper that does both steps; no writes to the place after the `defer`.
- Proposal: borrow the deferred arguments at block exit (when the call runs), not at the `defer` statement
  (Zig / Go evaluate-at-defer differs; Crux could snapshot only copy args and re-borrow places at exit).
- Outcome:

## 2026-11-20 M step 2 (manual ch. 09) nested result has no `fails` spelling
- Hurt: `fn inner(): i32 fails A fails B` is E0003 (`expected '{', found 'fails'`); a result inside a result
  needs the internal spelling `Result<i32, A> fails B` (as in `examples/nested-results.cx`), which the manual
  never introduces.
- Workaround: manual shows only one `fails` level; nested cases use `Result<T, E>`.
- Proposal: decide one public spelling (parenthesized `(i32 fails A) fails B`, or document `Result<T, E>` as
  the canonical type name) and amend the spec.
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) no way to read input
- Hurt: a formatter needs its input file, but there is no file, stdin or args API (R6a) and no
  stdout: a Crux program can only return an exit code.
- Workaround: `tests/test_fmt_cx.py` generates one program per corpus file with the source bytes and the
  expected C++ token triples as `u8[N]` / `u32[M]` array literals; result = exit code (10 + mismatch index).
- Proposal: pull a minimal `std::io` (read all stdin to bytes, write bytes to stdout, args) ahead of the
  rest of R6a; it unblocks every tool-shaped dogfood program (fmt, Rhift asset tools).
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) no table of string views
- Hurt: the operator table (`"<<=", ">>=", "::", ...`) cannot be data:
  `let ops: StringView[2] = ["<<=", ">>="];` -> `E0901: arrays of borrowed elements are not implemented`
  (also no `const` arrays of text). C++ uses `static const std::vector<std::string> pairs`.
- Workaround: 30-way `||` chain of `starts(src, at, "<<=".bytes())` calls in `lex::operator`.
- Proposal: allow arrays (and `const` arrays) of `StringView` / `Slice<T>` elements whose loans are all
  static (literals): no borrow tracking needed for `'static` text; general borrowed elements later.
- Outcome:

## 2026-11-21 S1 slice 1 (fmt-cx lexer) cursor must be threaded by hand
- Hurt: the natural lexer is `ref struct Lexer { src: Slice<u8>; at: usize; }` with
  `fn Lexer.next(self: &mut Lexer): Token`; `ref struct` (spec section 6) is not built yet.
- Workaround: pure `lex::next(src, at): Token`; caller passes `t.end` back each call.
- Proposal: land `ref struct` (spec already specifies it) before more S1 slices; every tool / parser
  wants a borrowed cursor.
- Outcome:

## 2026-11-21 S1 slice 2 (fmt-cx lexer) error results without `fails` plumbing
- Hurt: every scan helper (hole -> interpolated -> plain / raw / char, recursive) can fail with a
  code + span; `fails` would need `try` at each call and a catch in `piece`; no `Option` /
  generic `Result<T, E>` yet (R4c), no `min` / `max` helpers.
- Workaround: one `Scan { end, error, from, to }` struct, `error != 0` checks after each call
  (D-C45); hand-written `escape_end` / `char_end` for `std::min`.
- Proposal: generic `Result` + `?`-style propagation for value-returning scanners after R4c;
  `std` integer `min` / `max`.
- Outcome:
