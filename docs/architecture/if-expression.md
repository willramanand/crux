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
- Arms leaving on both sides: D1119 E0102 "every arm .. leaves .., so it has no value" (was the generic
  "void cannot be used as a value type").
- `body.cx` (Crux checker) punts Match already; no change.
- Statement form (D1120 / D1121, if-expr carry): an arm with nested control flow (loops, `if` statements,
  `break` / `continue`, leaving after them) or any `if let name = optional` expression is checked as usual, then
  registered in `statement_forms`; the enclosing block (checker `Stmt::Block` loop, `if_statement_form`)
  rewrites the statement holding it: `let x = if ..;` -> `let x;` (Binding without initializer: the borrow
  engine stores it as moved out, lowering keeps its drop flag false) + `if` / `if let` / `match` statement whose
  arms run their statements then `x = value`; `return if ..;` assigns a fresh `$ifN` then returns it; `x = if
  ..;` assigns x; `discard if ..;` discards per arm. An `else if` value nests the same way, and an `if` whose
  arms all leave as an outer arm's value forces the form too (lowering had no value for it: E9000 before).
  Anywhere else the leftover registration is E0901 "bind it with `let` first". Borrow check, lowering and the
  async transform therefore never see control flow inside an expression arm.
- Formatter (D1122): if arm braces carry role IfArm; the first arm of a chain decides for all its arms: one line
  when no arm holds a `;`, nothing hard nests and the chain from the first `{` to the last `}` fits the line,
  else every arm breaks (match-body layout). Mirrored in tools/fmt-cx/writer.cx (`if_chain`).
- Await in arms (D1124, if-expr-2): `if_awaits` takes every expression `match` (an `if let PATTERN` is one) with
  an awaiting arm; `if_arms` lifts it to a statement `match` whose arms assign the `$if` local, the scrutinee
  lifted first like an `if` condition. A non-place scrutinee owning a resource stays refused (its drop would
  move across the suspension). Statement `match` arms: an expression-only arm that awaits becomes a block
  (`Stmt::Expression` / `Stmt::Discard`); an await in a guard or in an arm value after statements stays E0901.
  Evaluation order (review 1, also D1118): an operand of the same expression evaluated before a lifted
  awaiting `if` / `match` stayed in place and so ran after the arms (`x * if c { x = 7; await a } else
  { 1 }` read the new x). `lift` now copies a non-inert copyable operand into a `$argN` slot before the
  arms; a non-copyable one (`take(move b, if ..)`) is E0901.
- Hoist (D1125, if-expr-2): `hoist_statement_forms` walks a statement in evaluation order; a registered form
  whose earlier operands are inert (literals, constants, immutable non-`var` locals and their fields, borrows
  of those) moves into a `$ifN` local set by an `if` statement placed before the statement, and the
  expression reads `$ifN` (moved when it owns a resource). Visited: `let` / expression / `discard` /
  `return` values, `x = ..` with an inert place, `if` / `match` conditions; `&&` / `||` / `??` and match arms
  only their first operand (the rest runs conditionally). A resource-owning value is read as `move $ifN`, so
  as a temporary (an autoref receiver too) it still drops with its statement; `&if ..` is E0106 anyway.
- Two-phase argument (D1123, if-expr-2): fmt-cx `next_arm(src, f, f.items[k].closing as usize)` was a wrong
  E0202 (the reborrow of `f` taken before the later argument read `f`). See generics-borrowing.md D129 note.
