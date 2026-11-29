# `if` expressions

User-approved 2026-11-28 (Vortex friction): `let x = if c { a } else { b };`.

## Problem

A value chosen by a condition needed `var x = b; if (c) { x = a; }` or a `match c { true => a, false => b, }`:
noise, a mutable binding, and no definite-init help. Vortex code hit it constantly (frame math, clamps, picks).

## Approach

- **D1107 desugar.** In expression position `if c { a } else { b }` parses to the value match `Expr::Match` with
  `text = "if"`: `args = {c}`, `arms = {then, else (wildcard)}`. No new AST kind or field, so the Crux frontend
  AST schema stays. The checker types `c` as `bool` and gives the then arm a synthetic value pattern `1` (bool),
  so lowering's `matching_values` switches on the `i1`. `else if` nests another `if` expression as the else arm's
  `expr`. `if let PATTERN = v { a } else { b }` is `text = "if let"` with the pattern on the then arm (the
  `if let` statement's D-C221 form).
- **Arm values.** An arm block `{ stmts.. value }` ends in an expression without `;` (parser `tail_allowed` /
  `tail_found`, set only directly inside an `if` arm, cleared by `block()`). `{ a }` -> `arm.expr`;
  `{ s; a }` -> `arm.body` (Block of the statements) + `arm.expr`; `{ s; return x; }` -> body only, which must
  leave (D1068 rules). No implicit tail anywhere else: fn bodies keep `return`.
- **Statement `if` unchanged.** At statement start `if` is the statement (`if (c)`, `else` optional). Inside an
  arm, `if` not followed by `(` / `let` is a nested `if` expression (the arm's value).
- **D1108** the expression condition is any expression (parentheses optional, as grouping).
- **D1109** the formatter lays an `if` arm out like a match body (role `Match`: always broken, no line break
  after its `}`), so `if c {\n a\n} else {\n b\n} + 1` stays one expression.
- **D1110** an arm whose value is a call of a `never` fn (`else { process::exit(4) }`) joins any type
  (`void_call_value`: a void-hinted call without expected type, `arm.terminates` from the call). Applies to value
  `match` arms too (`_ => process::exit(3),`).
- **D1111** limits (E0901, carry): `if let name = optional` as an expression (use `??`, a `match`, or the
  statement); nested control flow (`if (..) {}`, loops) before an arm value (straight-line `let` / assign / call /
  `discard` only, D1068's rule). A value borrowing an arm local is E0204 ("cannot borrow a local of its arm").

## File map

- `src/parser.cpp` `if_expression`, `if_arm`, tail flags in `block` / `simple` / `stmt`.
- `src/checker.cpp` `check_if_expression`, `match_arm_body(.., if_arm)`, `value_match_block_arm`, `void_call_value`.
- `src/lowering/expressions.cpp` `arm_statements`, `never_arm`, bool dispatch in `matching()`.
- `src/borrowing.cpp` / `src/borrow_cfg.cpp`: arm statements before the value, arm locals closed with the arm,
  never arms unreachable. `src/const_eval.cpp`: arm statements in const fns. `src/async_transform.cpp`: refusal text.
- `compiler/src/syntax/grammar.cx` `if_expression` / `if_arm` (same AST; 0 fallbacks).
- `tools/fmt-cx/layout.cx` twin; `editors/tree-sitter-crux` `if_expression` / `value_block`.
- Docs: spec section 7 + grammar `if_expr`, manual ch 1 + ch 13 E0901 row.

## Verification

- `tests/test_compiler.py` `test_if_expression_values` (O0 + release, exit 42) and `test_if_expression_rejects`
  (E0003 missing else, E0102 mismatch / cond / no value, E0901, E0203, E0202, E0204); both RED on the base binary.
- `tests/formatter/if_expression.{input,expected}.cx` (C++ fmt + fmt-cx corpus); tree-sitter corpus `match.txt`.
- `tests/frontend_diff/parse/if_expr.cx`: frontend_diff all modes 0 diffs.

## Implementation notes

- The then arm's value pattern is rebuilt in every check (generic instance clones copy arms).
- Arms leaving on both sides give `void` ("void cannot be used as a value type"): acceptable, no special code.
- `body.cx` (Crux checker) punts Match already; no change.
