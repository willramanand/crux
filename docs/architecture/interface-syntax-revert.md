# IS1 Interface syntax revert: `struct T impl I` + module-scope `fn T.m`

## Problem
- Spec §11 + compiler use `impl I for T { .. }`: D390 / D391 / D568 = agent calls, never approved. User 2026-11-22
  approves addendum 0.3 form, overrides them. Very early project -> no compat period, no shim: `impl` -> E0701.
- `stdlib/` has 0 interfaces / impls -> std rewrite = none. Cost = compiler, fixtures, tooling, docs.

## Approach (syntax = user 2026-11-22; D-tagged = planner default)
```
interface Drawable { fn draw(self: &Self, canvas: &mut Canvas); }
struct Sprite impl Drawable, Debug { texture: Handle<Texture>; position: Vec2; }
fn Sprite.draw(self: &Sprite, canvas: &mut Canvas) { ... }
enum Shape impl Drawable { circle, square }
c enum Color: u32 impl Hash { red, green }       // `:` = representation only
struct Holder<T: Score> impl Score { item: T; }      // every instance; T bound-checked per instance (D478)
fn Holder.score(self: &Self): i32 { return self.item.score(); }
type Bytes.Item = u8;                                // assoc type, module scope
struct Vec3 impl Mul<f32>, Mul<Vec3> { x: f32; y: f32; z: f32; }
type Vec3.Mul<f32>.Output = Vec3;                    // qualified: two conformances declare Output
fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): Vec3 { .. }  // D701
struct Foo impl unsafe Share { p: u8*; }
u32 impl Hash;                                       // statement (user 2026-11-22): D700 placement
fn u32.hash(self: &u32): u64 { .. }
```
- Coherence = ONE rule, no exceptions (user 2026-11-22, D700): a conformance is declared in a module that defines
  one of its parts: T, I, or a type named in I's arguments. In T's module = list on the declaration; elsewhere = bare
  statement `T impl I<..>;` (`u32 impl Hash;` in Hash's module, `q::Sq impl Shape;` in Shape's, `f32 impl Mul<Vec3>;` in Vec3's ->
  `2.0 * v` works). Module owning none of the parts -> E0415. At most one per (I, args, T) across all modules -> E0418.
  A statement in T's own module -> E0415 "list it on the declaration" (D702, one spelling per place).
- Methods: requirement `m` of (I, T) = `fn T.m` in the conformance's module. `fn u32.m` / `fn q::Sq.m` are legal only
  where a statement names that type; otherwise the old E0003 message (D707).
- Assoc types: `type T.Name = X;` in the conformance's module. Short form only if exactly one conformance of T declares
  `Name`, else E0416 "qualify: type T.I<A>.Name". `Self.Name` in any `fn T.m` uses the same lookup.
- `unsafe` before an interface: only `Share` / `Transfer`; both are E0901 "lands with atomics" until they exist; on any
  other interface -> E0102 (D703). `c enum S: u32 impl Hash {}`: `:` = representation only, `impl` = conformances (D704 superseded by D709).
- `pub` on a statement -> E0003. Exposure = I pub && T pub -> E0417 if a satisfying method is not `pub`.
- Conditional conformance: none today (the impl grammar has no `<T>`; D479 = all instances). Later spelling, not
  built: statement `Holder<T: X> impl I;` in Holder's module (D705).
- Codes: E0701 = legacy `impl` block (user). E0412-E0418 keep their meanings, reworded impl -> conformance. E0416 =
  same-named requirements incompatible / ambiguous assoc type or call. D566 "name taken" is gone: an inherent method
  IS the implementation. E0411 retired (D706). Spec table renumbered to match (closes debt :289).

## Matching (where `fn T.m` meets requirements)
- Today: `check_implementations` (src/checker.cpp:7858) walks fns with `f.implementation == index`.
- New `check_conformances(Unit&)` at the same seam (:7497): after the unit's signature pass, before
  `instance_bounds_ready` (:7500). Per conformance: resolve I + args (lift :7866-7932 into a helper), coherence
  (:7953-8005), E0418 map, assoc types from `AssociatedDefinition`s (`program.associated_types`, :1782 projections).
  Then per requirement r: take qualified `fn T.I<A>.r`, else `fn T.r` from a per-unit owner -> methods index (built
  once; today = O(impls x fns) scan, debt :561).
- Compare: `requirement_matches` (:7692) + param count + `unsafe` + borrow `from` (:8070-8102). Mismatch E0413;
  missing E0412 (related span = requirement); not pub E0417.
- One method may satisfy several conformances (addendum §2:55). Same-named requirements that are incompatible after
  Self / args substitution, with no qualified method -> E0416 naming both interfaces.
- Output: `Program::conformance_methods[(Interface*, args, key)] -> Function*` per requirement, beside `conformances`
  (crux.hpp:1292) and `associated_types` (:1296). Users: bound-call dispatch, LSP go-to-impl, R4d vtables.
- `Function::implementation` (crux.hpp:917) is kept only for statement methods (foreign / primitive receiver) =
  statement index. That keeps `impl_method` (checker :3420; codegen/instances.cpp:384) and the D569 import rule.

## Inventory (@ebdf1a68; lines that need changes; grep function names if lines drift)
| Area | Count | Where |
| --- | --- | --- |
| spec | 11 lines | Crux_Language_Spec.md 562 572 582 588 619 636 750 1787 1832 1862 1904 |
| src | ~520 lines / 8 files | parser.cpp 1849-52, 1911-2010, Self subst 399/981/1412/2144; checker.cpp 3420-63, 3541, 7166-80, 7313-30, 7392-420, 7692-8121, 8713-21; crux.hpp 916, 978, 1034-77, 1106; codegen/instances.cpp 314-404; formatter.cpp 83; lsp/features_navigation.cpp 739-54, 1105-45; features_builtins.cpp 59 |
| std | 0 | - |
| tests | 128 lines | test_compiler.py 104 (~45 fixtures, 4738-5831, 6060-6111, 6725, 9435-86); test_lsp.py 11; test_fmt_cx.py 9; test_formatter.py 2; tests/formatter/interfaces.{input,expected}.cx 2+2 |
| manual | 32 lines | ch13 27 (8 rule sections 116-335 + index rows 386-393); ch04 5 (248, 332-345, 598) |
| editors | ~25 sites | tree-sitter grammar.js 148, 329-344 (struct list 252 exists); corpus 6 blocks / 4 files; queries highlights 174, tags 26; Zed highlights 92, outline 33; VS Code tmLanguage 188-191 + scopes/interfaces.cx; tools/fmt-cx/layout.cx 233, 670-694, 728 |
| diagnostics | 8+8+11 | diagnostic_index.inc 128-135 (from ch13 via gen_diagnostic_index.py); syntax_adjustment_cases.json 7-8, 23-30, 11 cases; pin design_extensions_manifest.json 59-61 (test_compiler.py:7606) |
| other docs | ~45 | hardening-debt open rows 283 288 289 537 548-564 714 727 739 760 779; architecture history kept + "superseded" lines |

## Steps (each commit builds + passes fast tests alone; old `impl` path lives until A5)
Lane A (compiler):
- A0 [S] Spec §11 + §20 to the target: sample :553-567, assoc :572, coherence :582, conformance :588 (drop D390 note),
  table :606-619 -> E0701 + E0412-E0418, operators :636 (`f32 * Vec3` via statement in Vec3's module, D700), Share :750 + E0863 :1787, grammar
  :1832/:1862 -> `conformance_stmt`, `assoc_def`, struct/enum `[":" conf_item {"," conf_item}]`, function receiver
  `type_path ["." iface_ref] "."`. Add "superseded (user 2026-11-22)" lines to docs-consolidation.md D390/D391 and
  r4-foundations.md D566/D570/D571/D593. Check: G1,G2 (doc-links).
- A1 [O] AST + parser. crux.hpp: `ConformanceDecl{interface_type, target, spans, unsafe_marker, statement,
  target_conditions, resolved_target, poisoned}` in `Module::conformances`; `AssociatedDefinition{owner, interface?,
  name, type, span, resolved}`; Function `receiver_path` + `conformance_qualifier`. parser.cpp: struct :1849 (list,
  not E0411), enum after :1812 (+ c enum rule), dotted `type` :1790, statement branch before :2011 (type [args]
  then keyword `impl`; no lookahead games), receiver :2050-2064. Checker reports E0411 on every new node (temporary gate; fixtures stay green).
  Check: parse tests per form, recovery test on a broken list (progress, no loop); G1,G2.
- A2 [O] Checker, list form (struct / enum / generic templates), assoc defs, `Self` / `Self.Name` in every `fn T.m`
  (extend adopt_owner_generics :6792 to non-generic owners), `check_conformances`, interface_text `conform` lines with
  args (:8626), prefix `crux-deep-4` (:8783), forget_root_checking (:8526) prune. Retire E0411: manual ch13 section +
  index row + regen .inc; syntax case `legacy_conformance_list_rejected` -> pass + re-pin. Check: full tests (soundness):
  each E0412-E0418 reject, bound met via list (E0414 gone), `Holder<T: Score>: Score` native O0+O2, one method / two
  interfaces, LSP root recheck after removing `impl Shape` -> E0414 (debt :555); G1,G2.
- A3 [O] Statements: primitives + foreign struct / enum per D700 placement, `fn u32.m` / `fn q::Sq.m`, interface_methods fill
  (logic from :7811), D569 import rule, link names (instances.cpp:363-404), prune root entries in interface_methods,
  D700 placement rule (module defines T, I or a type in I's args). Check: ports of multi-module tests 4811-4870 /
  4924-4952 native O0+O2; 4908 per D700; reject statement in a module owning no part (E0415); G1,G2.
- A4 [S] Fixture migration to the new form: test_compiler.py (104 lines; new codes: `extra`, `clash`, `twice` -> accept;
  `multiple_compatible_interfaces` -> run pass, reverses D593); syntax json header + meanings + 11 cases + re-pin;
  manual ch13 E0412-E0418 code blocks + ch04 :332-345 (manual blocks are executed tests). Check: G1,G2 +
  test_manual_selftest + test_supplied_seed_cases.
- A5 [S] Remove `impl` (needs A4, C2, C3): parser :1911-2010 -> E0701 "legacy implementation-block syntax; declare
  `struct T impl I` and define `fn T.m` at module scope" + skip the balanced block. Delete Implementation, implementations,
  check_implementations + implementation_* (:7749-8121), D566 block (:7166), interface_text impl lines, parser Self
  subst, formatter.cpp:83. Keep `impl` reserved (parser.cpp:22, project.cpp:909). Manual E0701 section + row + regen;
  syntax case `legacy_impl_block_rejected` + re-pin. Check: G1,G2; `grep implementations src` = 0.
- A6 [O] Qualified members `fn Vec3.Mul<f32>.mul`: declare key = name + qualifier, link name with interface args;
  bound-call dispatch via `conformance_methods` (instances.cpp :318/:354/:384, no name lookup); `v.mul(x)` ambiguous ->
  E0416 "call Vec3.Mul<f32>.mul(v, x)" (D701). Check: two-instance native O0+O2, ambiguous call reject; G1,G2.

Lane C (tooling):
- C1 [S] (after A1) Grammars: tree-sitter list `unsafe` item, enum list + c-enum repr, `conformance_statement`, dotted
  `associated_type_definition`, receiver path; regen src/; corpus -> new form + new cases; highlights / tags; Zed
  highlights / outline; VS Code tmLanguage list / statement / `type T.N` + scopes/interfaces.cx. `impl_declaration`
  stays until C4. Check: `tree-sitter test`, check-grammar.mjs; Zed `rev` bump (merge commit keeps it).
- C2 [S] (after A1) Formatters: formatter.cpp :81-83 annotation_ends(conformances, associated_definitions); fmt-cx
  layout.cx heads / statement / dotted type / receiver; tests/formatter/interfaces.*, test_fmt_cx.py, test_formatter.py
  fixtures. Check: those tests + idempotence on every new form.
- C3 [O] (after A3) LSP: go-to-impl (features_navigation.cpp:1105-1145) and "Per impl" hover (:739-754) read
  conformance_methods + assoc defs; hover / def on list items, statements, `type T.Name`; completion after `struct S impl `
  (interfaces) and `fn S.` (unmet requirements first); test_lsp fixtures (4803-5196). Check: test_lsp targeted.
- C4 [S] (after A5, A6) Drop impl_declaration (tree-sitter, Zed outline, VS Code, fmt-cx) + corpus `impl` = ERROR;
  manual ch04 "Interfaces" section (list, methods, assoc, qualified, statement, unsafe, `Holder<T>`); ch13 prose;
  IMPLEMENTATION.md; `crux capabilities` (debt :288). Check: tree-sitter test, test_manual_selftest, doc-links.

Order: A0 > A1 > A2 > A3 > {A4, C1, C2 (A1 done), C3} > A5 > A6 > C4. Lane A holds c5 slice 7 impl items (foreign
generic impls, assoc types in generic impls) until A5; their briefs are rewritten in the new syntax.

## Risks
- Generic + bounds: conformance key = template (conformance_key :990). `instance_bound_checks` wait (D478) at the same
  seam. Interface args naming struct params (`struct Holder<T> impl Conv<T>`) resolve under `TypeParameters` (pattern
  :7778); if that fails -> E0901 + debt row.
- Conditional conformance: D705 (later). `&I` dyn refs: still E0901 until R4d d1 (D594); conformance_methods = vtable
  source; R4d brief in the new syntax.
- Operators: std::ops not landed (c7, src/std_ops.cx, D118). A6 is needed for `Mul<f32>` + `Mul<Vec3>`; `2.0 * v` kept via
  D700 statement in Vec3's module.
- LSP cache: forget_root_checking (:8526) never prunes `conformances` (Interface* keys, debt :555), `associated_types`,
  or non-root `Structure::interface_methods` (root Function*) -> stale accept / dangling pointer after a root edit.
  A2/A3 prune entries whose interface, target or home module is the root (owner module stored in the value). The old
  impl text line omits interface args (latent key bug) -> `conform` lines carry them. (fix-lsp-probe e5c90c45
  already prunes root interface_methods + root conformance / assoc keys; A2/A3 extend to the new tables.)
- `Self` in a non-generic `fn T.m`: today parser-only inside impl (:981, :1412) -> A2 moves it to the checker.
- Perf: owner -> methods index per unit; matching = O(conformances x requirements).

## Verification
Per-step checks above. Phase end: G1 G8 G2 G7 G3 + editors live check (Zed + VS Code open a file with lists /
statements). first_diag_parity old vs new: differences allowed only in interface cases, listed in the commit.

## Format bump
`crux-deep-3` -> `crux-deep-4` at A2 (interface text gains `conform` / assoc lines); `crux-deep-5` at A6 slice 2 (pub qualified members print their `T.I<A>.m` key). No IR, cache-schema or JSON-schema
change. syntax_adjustment_cases.json re-pinned at A2 / A4 / A5, reason in each commit.

## Security review
Untrusted parse (A1): lists / qualifiers go through existing type() depth bounds, no new count caps
(no-arbitrary-limits), recovery always progresses (test). A2 / A3 = type-checker accepts -> full tests. Phase-end
review, high effort: parser recovery + coherence / visibility holes (statement in a module owning no part, alias targets
E0111, private methods via D569).

## Calls (D700-D719 block; user review)
- D700 (user 2026-11-22): one placement rule, no exceptions: module defines T, I or a type in I's arguments.
- D701 (user 2026-11-22): qualified `fn T.I<A>.m` + E0416 on an ambiguous call.
- D702: statement in T's own module -> E0415 (one spelling). D703: `unsafe` marker only for Share / Transfer.
- D704: superseded by D709 (`:` = c enum representation only). D705: conditional conformance later as `Holder<T: X> impl I;`.
- D706: E0701 for impl (user), E0412-E0418 kept, E0411 retired. Alt: full E0701-E0708 block (move doc-check
  E0700/E0702/E0704/E0705/E0707 elsewhere).
- D707: `fn u32.m` with no statement -> old E0003 message.
- D708 (user 2026-11-22): standalone statement spelled `T impl I<..>;` (keyword, not bare `T: I;`); `impl I for T`
  block stays E0701. Declarations: see D709.
- D709 (user 2026-11-22): declarations use the same keyword: `struct T impl I, J { }`, `enum E impl I { }`,
  `struct Foo impl unsafe Share`. `:` after a type name only for c enum representation. One spelling `X impl I`
  everywhere; bounds stay `T: Score` (requirement vs promise).
- D710 (A1 default): `pub type T.Name = X;` -> E0003 like `pub` on a statement (grammar `assoc_def` has no `pub`;
  exposure follows the conformance). A statement starts with a non-reserved word only (`u32`, `q::Sq`, `Holder<u8>`);
  tuple / reference targets (`(A, B) impl I;`) stay E0003 until a use needs them.
- D-C104 (C1 default): the editor grammars drop the legacy `struct T: I, J` list (tree-sitter `interface_list` ->
  `conformance_list` / `conformance_item`), since the compiler rejects it (E0411); `struct T: I` now shows as a
  parse ERROR in Zed. Alt: keep both until A4 migrates fixtures.
- D-C105 (C2 default): a conformance list stays on its head line (no width wrap: `struct S impl A, B, .. {`),
  like a generic parameter list; both formatters agree. Alt: wrap long lists one per line.
- D-C106 (C3 default): the E0412 quick fix inserts `fn T.m(..) {\n}` (empty body, the requirement's signature,
  bare `Self` -> T, `Self.Name` kept) right after the struct / enum holding the list. Alt: after T's last method,
  or a `todo` body.
- D-C107 (C3 default): go-to-def / references on a requirement (name or bound call) = requirement + every method
  meeting it; outline lists statements as `T impl I` (kind Interface) and assoc defs as `T.Name` (TypeParameter).
- D-C108 (C3 default): no semantic token for interface names (list items, bounds alike): the legend has no
  `interface` type and the grammars already colour them (C1). Alt: add `interface` to the legend.
- D711 (A2 default): E0411 gone -> temporary gates: statement / `fn T.I<A>.m` / `unsafe Share` = E0901 (A3 / A6 /
  atomics); `fn m::T.f` = pre-IS1 E0003 "define functions inside their module" (D707; fixes A1's E0411 there).
- D712 (A2 default): legacy `struct T: I` -> E0003 "write `struct T impl I`" (syntax error, `:` = c enum repr only).
- D713 (A2 default): syntax case `legacy_conformance_list_rejected` keeps its id (capabilities list), now the new form
  `struct Player impl Scored` -> run_success exit 7; renamed at A4 with the other cases.
- D714 (A2 default): `conformance_methods` key = (Interface*, target key, resolved interface args as display text,
  requirement name) -> (Function*, conformance module). One error per conformance (first failing requirement).
- D715 (A3 default): a statement is checked through the legacy impl machinery: the checker turns it into an
  `Implementation` (statement = true) and hands it the module's `fn T.m` / `fn q::Sq.m` / `type T.Name` naming T
  (several statements for T: the one whose interface declares the name). Keeps impl_method, interface_methods,
  link names, D569. A5 must keep this path (rename Implementation -> statement record) when it drops the block.
  Alt: statements through check_conformances + conformance_methods (rewrite of foreign-method lookup).
- D716 (A3 default): one placement rule for statements AND legacy impls (D700): a foreign struct with a local
  interface argument now qualifies too (legacy allowed only primitives). Generic instance targets
  (`Holder<u8> impl I;`) stay E0901 (debt); conditional conformance = D705.
- D717 (A4 default): syntax case `legacy_conformance_list_rejected` renamed `conformance_list_module_method`
  (case file + capabilities list in main.cpp); `multiple_compatible_interfaces` -> run_success exit 14 (one
  `fn Player.score` through both bounds), reverses D593.
- D718 (A4 default): manual E0416 example = two interfaces requiring `area` with different signatures on one
  list (an inherent method is the implementation now, so the old "name taken" example accepts); E0418 example =
  `struct Square impl Shape, Shape`; E0415 = third-module statement. Heading "Interface and conformance errors".
- D719 (A6 default): a qualified member keeps `T.m` as its Function name (Self / method type) and declares, keys
  (checker `functions`) and links as `T.I<A>.m` (written spelling). `v.m()` with exactly one qualified candidate and
  no plain `fn T.m` calls it; two -> E0416 listing each `T.I<A>.m(..)`. Bad qualifier: not an interface -> E0003,
  interface with no listed conformance (or other args) -> E0413. Alt: refuse `v.m()` whenever any member is qualified.
  D719 ends the D700-D719 block; next lane A id D720 (continues past the block).
- D720 (A6 slice 2 default): `Vec3.Mul<f32>.mul(v, x)` resolves only when its written spelling
  (`T.` + qualifier text + `.m`) equals a declared qualified key (D719); other spellings (alias,
  module path, other args) fall to the generic-call path (E0901 / E0102). Receiver = first arg
  (UFCS like `T.m(v)`). Alt: resolve the qualifier as a type and compare resolved args. Next D721.
- D721 (A6 slice 3 default): a statement-target qualified member `fn u32.Mul<f32>.mul` /
  `fn q::Sq.Shape.area` belongs to the statement of its target whose interface resolves to the
  same Interface and reads the same (qualifier text incl. args) as the qualifier; none -> E0413
  "qualifier names no conformance statement here". A plain `fn T.m` for a requirement a
  qualified member already meets in that statement -> E0416 (one method per requirement).
  Alt: compare resolved interface args (needs the statement resolved before the declare pass).
- D722 (A6 slice 3 default): `Self.Name` in a qualified member `fn T.I<A>.m` reads
  `type T.I<A>.Name` first (then the short `type T.Name`); in any other `fn T.m`, a Name that
  only qualified defs give, for two or more interfaces -> E0416 "'Self.Name' is ambiguous ...
  write the type, or define the method as a qualified member". One qualified def + plain
  method stays unresolved (E0100). Alt: accept `Self.I<A>.Name` spelling. Next D723.
- D723 (A5 default): E0701 collision resolved without moving a code: the doc check emits E0700 E0702
  E0704 E0705 E0707 and the warning W0701, never promotes W0701 -> E0701, so E0701 is free for the
  legacy block (D706 user choice); manual ch13 says so. Alt: move doc W0701 -> a free W07xx (touches
  doc / LSP / tests in lane C). Next D724.
- D724 (A5 slice 2 default): statements keep their own checker record (D715 rename, not a merge into
  ConformanceDecl): `Implementation` -> `StatementRecord` in `Module::statement_records`,
  `Function::implementation` -> `conformance_statement`, `ConformanceDecl::implementation` ->
  `statement_record`. Lists keep check_conformances; one shared path for both = the D715 Alt,
  not taken: a merged record would share `poisoned` between the decl and its later checks, so a
  recheck would read a missing-method E0412 as a failed statement and poison its methods. Next D725.
- D725 (A7 default): a statement naming one instance of a generic type (`Holder<u8> impl I;`) is
  E0102 "a conformance covers every instance: list it on the declaration: `struct Holder<T>
  impl I { .. }`" for a local template (D702), "write `q::Holder impl I;`" for a foreign one (was E0901 "not
  implemented"): spec 11 / D479 say a conformance on a generic type covers every instance, and
  instance-only conformance = specialization, not in Crux; conditional conformance stays D705.
  Compound targets (`u8*`) keep E0901. Spec 11 says so. Alt: accept instance statements with an
  instance-keyed conformance (needs specialization rules vs a list conformance). Next D726.
- D726 (A7 slice 2 default, extends D720 / D721): the written-spelling match stays first; else a
  qualified call / statement-target qualifier matches when owner and qualifier agree after
  `spelling_key` (import alias / module path -> `module::name`, type aliases chased): so
  `Vec3.Mul<F>.mul`, `m::Vec3.Mul<f32>.mul` and `fn u32.o::Mul<W>.mul` vs `u32 impl
  o::Mul<Vec3>;` resolve. The call's interface is read in the caller's module, else the
  owner's (`m::Vec3.Mul<m::Vec3>`); candidates = this module + its imports. Const value args
  match by text only. Alt: resolve every qualifier with resolve_type (needs the statement
  pass after signatures). is1-a8: the owner's reading applies only when the caller names no
  interface by the qualifier (a local `interface Mul` shadows); one owner + qualifier member in
  two modules -> E0416. Next D727.
- D727 (user 2026-11-22): ONE spelling for a generic owner's qualified members: `type
  Holder.I<A>.Name` / `fn Holder.I<A>.m`, the owner's params implicit (D476). Explicit
  `type Holder<T>.I<A>.Name` / `fn Holder<T>.I<A>.m` (also `fn Holder<T>.m`, local or foreign
  owner) stay rejected: written owner args are no specialization (D725). New code E0419
  "parameters come from `struct Holder<T>`; write `type Holder.I<A>.Name`" (non-generic owner:
  "`Sq` takes no parameters here; write .."), span = the written `<..>`; LSP quick fix "Remove
  the owner's parameters" drops it. Next D728.

## Implementation notes

### A0 (branch `is1-a0-spec`)
- Spec §11 sample / assoc types / coherence (D700) / conformance paragraph (user 2026-11-22, D390 note gone) /
  diagnostics table (E0701 + E0412-E0418) / operators (`f32 impl Mul<Vec3>;`, `fn Vec3.Mul<f32>.mul`); §12 Share item
  `struct T impl unsafe Share` + E0863 row; §14 `c enum Status: u32 impl Hash`; §20 EBNF: `conf_list`, `conf_item`,
  `iface_ref`, `conformance_stmt`, `assoc_def`, `receiver = module_path ["." iface_ref]` (covers `fn q::Sq.m`).
- IMPLEMENTATION.md item 11: spec ahead of compiler until A1-A5. Superseded lines on D390 / D391 / D566 / D570 /
  D571 / D593 (history kept).
- E0701 still shared with the doc-check block (D391 collision) until A5 moves one side (D706 alt).
- First commit: c5 slice 7 review rows: template placeholder arithmetic (`u8[N - 2]`) folds per instance
  (`fold_placeholder`, checker fold_length_value); dead Expr::Initializer enum-inference branch removed.

### A1 (branch `is1-a1-parser`)
- First commit: is1-a0 nit: `PlaceholderScope` (checker.cpp, beside `fold_placeholder`) clears + restores the flag at
  both top-level fold entries (`fold_length`, const-argument fold); no test (flag unread outside Unary / Binary).
- AST (crux.hpp): `ConformanceDecl` + `AssociatedDefinition` in `Module::conformances` / `associated_definitions`;
  `Function::receiver_path` (set for `fn q::Sq.m` and any qualified member, `q.Sq` dotted like other paths) +
  `conformance_qualifier`. Plain `fn T.m` sets neither (no change). `AssociatedDefinition` also carries
  `target_conditions` + `poisoned` (needed by `each`).
- Parser: `conformance_list` (list items via type(), `unsafe` marker per item) after struct / enum generics;
  statement branch = item starting with a non-reserved word -> type() -> `impl` -> list -> `;` (else the old
  "expected function or constant declaration" at the item start); `receiver_tail` shared by `fn` and dotted `type`;
  `qualifier_follows` = linear scan from `<` to its matching `>`, qualifier iff `.` follows (method generics
  `fn Pair.m<C>(` stay generics). Recovery: `conformance_statement_start` (word + `impl`) is a resync anchor, so a
  statement after a broken item is not eaten as a legacy `impl` block.
- Checker: declare() refuses each new node with E0411 at its span (conformance item, statement, assoc def,
  receiver-path fn) and poisons it; legacy `struct T: I` keeps E0411 at the parser (message now points at
  `struct T impl I`). No new E-code.
- c enum: the parser has no c enum yet (`c` -> E0901), so the `c enum S: u32 impl I` list waits for c enum (debt).
- Tests: test_compiler `test_interface_is1_forms_parse` (all forms + spans, method generics stay generics, `pub`
  E0003, legacy colon E0411), `test_interface_is1_parse_recovery` (broken lists / statements resync, 100k nesting
  -> E0002 via type() depth).

### C1 (branch `is1-c12-tools`)
- First commit: c-unsafe-ed nits: SAFETY scan stops at `///` / `//!` (D-C103); the from_utf8_unchecked contract
  hover needs a receiver naming StringView (import alias of `std.string.StringView`, `std::string::StringView`,
  `<string alias>::StringView`). test_lsp `test_unsafe_block_safety_hint_and_from_utf8_unchecked_hover` extended,
  failed on old code.
- tree-sitter: `conformance_list` (`impl` + `conformance_item` = optional `unsafe` + `_interface_ref`: name, scoped,
  generic) on struct / enum (after c enum `: repr`), `conformance_statement` (target = name / scoped / generic, D710),
  `associated_type_definition` (`type` `_receiver_path` `.` name `=` type `;`), function `_receiver_path` (fields
  `receiver` + `interface`). GLR conflict `[_receiver_path]` decides `fn T.m` / `fn T.I.m` / `fn T.I<A>.m` /
  `fn T.m<C>(`. `impl_declaration` kept (C4). Corpus: 4 IS1 cases in interfaces.txt, declarations.txt -> `impl` list.
- Queries: highlights (receiver path, qualifier, list items, statement target, assoc def name), tags (any receiver
  = method, statements, assoc defs); Zed highlights + outline (statements named by target, assoc defs with receiver
  context); Zed `rev` = the grammar commit (re-pin after any rebase that rewrites it).
- VS Code: `fn` rule takes `q::` paths + `.I<A>.` qualifier (capture patterns for args), new `type T[.I<A>].Name =`
  rule, `unsafe` in impl heads; scopes/interfaces.cx asserts every form.
- Checks: `tree-sitter test` 62/62 (CLI from a sibling worktree's node_modules, no install), check-grammar.mjs 0
  problems, vscode-tmgrammar-test pass, editor-grammars + editor-manifests pass.

### C2 (branch `is1-c12-tools`)
- formatter.cpp: annotation ends for conformance statements (list items share the struct's) + associated
  definitions; `conformance_head` (from `impl` to `{` / `;`) keeps list commas on the line (D-C105). lex_probe
  mirrors the ends.
- fmt-cx: layout.cx `conformance_list`, `qualifier_follows`, `receiver_tail`, struct / enum lists, statement branch
  (non-reserved word, not after `inline`), dotted `type`; writer.cx `conformance_head`.
- Tests: tests/formatter/interfaces.* (every form, golden = idempotent via `stable`), fmt-cx snippet
  `is1-conformance` (layout roles + render bytes equal C++). Parse path only (checker E0411 until A2).
### A2 (branch `is1-a2-checker`)
- First commit: is1-a1 SHOULD + nit: `conformance_statement_start` = linear lookahead `Word {:: Word} [<..>] impl`,
  shared by the statement branch and recovery -> `c fn` keeps E0901, `Vec<i32> impl I;` / `m::T impl I;` resync.
- Checker (checker.cpp): `resolve_interface` (lifted from check_implementations), `conformance_target` (lifted
  implementation_target), `signature_matches` (lifted compare + borrow `from`), member `declared` (E0418 map shared by
  impls + lists per unit). `check_conformances(Unit&)` right after check_implementations at the seam (before
  `instance_bounds_ready`): per-unit owner -> methods index; phase 1 lists (unsafe marker D703, interface, target,
  E0418, `program.conformances`); phase 2 `type T.Name` / `type T.I<A>.Name` (short form -> the one conformance whose
  interface declares Name, else E0413 / E0416); phase 3 per requirement: E0412 (related span = requirement), E0413,
  E0416 (another conformance of T requires the same name), E0417, then `Program::conformance_methods` (D714).
- `Self` in every `fn T.m`: adopt_owner_generics also rewrites non-generic local owners; `Self.Name` -> the owner's
  short-form `type T.Name` (thread-local `SelfAssociated` scope; ambiguous / unknown stay `Self.Name` -> E0100).
- LSP: forget_root_checking drops conformances / associated_types / conformance_methods naming a root interface or
  root target, or made by the root module (debt :555). interface_text gains `conform` (interface + target WITH args,
  unsafe, stmt) and `assoc` lines; prefix `crux-deep-4`.
- E0411 retired (D706): manual ch13 section + index row gone, .inc regenerated; legacy `struct T: I` -> E0003 (D712);
  temporary gates -> E0901 / E0003 (D711); syntax case re-pinned (D713).
- Tests: `test_interface_is1_list_conformance_runs` (Self / Self.Name, enum list, `Holder<T: Score> impl Score`, bound
  via list, one method / two interfaces; native O0 + O2), `test_interface_is1_list_conformance_rules` (E0412-E0418 +
  unsafe marker + related span), `test_interface_is1_later_words_keep_e0901`; `test_generic_self_in_bodies`
  non-generic owner -> accept; lsp-incremental "list removed" -> E0414; `CRUX_INTERNAL_RECHECK_INSTANCES=1` is1 +
  generic tests pass. New accepts fail on the A1 binary.

### A3 (branch `is1-a3-stmts`)
- First commit: is1-a2 SHOULD + nits. List conformances key `associated_types` by the template (conformance
  key); `project_associated` falls back to the instance's template and maps a bare template parameter
  (`type Holder.Item = T`) to the instance argument -> `pull<T: Get>(&Holder<i32>)` runs O0 + O2. Compound
  (`Pair<T>`) -> E0901 (c5 rest). SelfAssociated skipped in legacy impl methods; cascade: an unresolved
  interface silences T's unmatched `type T.Name`, a failed `type T.Name` the missing-type E0412; E0411 row out
  of syntax_adjustment_cases.json (manifest re-pinned), IMPLEMENTATION.md item 11 reworded.
- Checker: `desugar_statements` (declare pass, replaces the D711 gate) -> one `Implementation{statement}` per
  statement, idempotent via `ConformanceDecl::implementation`; methods / `type T.Name` join by name
  (`written_interface` = syntactic lookup), `AssociatedDefinition::statement` keeps them out of
  check_conformances. Statement in T's module -> E0415 (D702); generic instance / compound target -> E0901;
  unsafe marker as lists. check_implementations: one D700 rule (D716), message keeps "must be in the module
  defining" + "a primitive has no module". `claim_conformance` -> `Program::conformance_homes` (E0418 across
  modules; pruned in forget_root_checking). With acyclic imports two part-owning modules cannot both name all
  parts, so the cross-module E0418 is defensive (no reachable test).
- Parser: statement lookahead skips balanced `(..)` / `[..]` inside `<..>` (Crux has no tuple / `[T; N]` types,
  so `Holder<u8[4]>` is the live case).
- interface_text unchanged in format (statement impls emit their `impl` line + `conform .. stmt`) -> no prefix
  bump. Root statements register methods on non-root structs = root-home entries, already pruned.
- Tests: `test_interface_is1_statements_run` (5 modules: `q::Sq` / `q::Coin` / `u32` in Shape's module,
  `f32 impl o::Mul<Vec3>;` + `type f32.Output` in Vec3's module, bound via statement; O0 + O2),
  `test_interface_is1_statement_rules` (third module E0415, own module E0415, twice / with legacy impl E0418,
  E0412, E0417, D569 import, `fn q::Sq.extra` E0413, generic-instance E0901), `test_interface_is1_a2_review_fixes`;
  A1 parse / recovery expectations moved from the removed gate to the real codes; lsp-incremental "statements
  removed" -> E0414. New accepts fail on the A2 binary by construction (the gate refused every statement).

### A4 (branch `is1-a4-fixtures`)
- syntax_adjustment_cases.json: header decisions + E041x meanings + 11 cases in list form (D717), manifest re-pinned.
- Manual ch13 E0412-E0418 blocks, ch14 unsafe requirement block in the new form (D718), index rows reworded,
  diagnostic_index.inc regenerated; ch04 has no impl code block (plan :332-345 drifted) -> one word reworded.
- test_compiler.py: 26 tests migrated; `extra` / `clash` / `twice` accept (twice via an enum list: two
  statements for one type still split methods, debt row 849); composite statement target = E0003 (D710).
  Kept legacy-block cases are marked "A5 flips to E0701" (impl_rules accept, list twice-with-impl, a2 nit,
  statement + impl, generics_parse_then_refused, syntax_recovery_interface_impl).
- D715 messages: statement E0412 / E0415 read `u32 impl Shape is missing ..` (was `impl Shape for u32`);
  test asserts the wording (fails on the A3 binary).
- Not done (time box): debt rows 847 (generic instance statement), 850 (cross-module E0418), 851 (compound
  generic assoc); examples / std / tools .cx had no legacy blocks; lane C test files listed in debt.

### A6 (branch `is1-a6-qualified`, slice 1)
- First commit: is1-a4 review shoulds + nit. desugar_statements `owners_of` hands one `fn T.m` to every statement
  of T whose interface requires the name (`Function::also_implements`; check_implementations matches either);
  `written_interface` already resolves through `exact_module` like resolve_interface (import aliases; no interface
  aliases / re-exports exist). signature_matches compares the method's own type parameter count (past
  owner_generics) -> generic `fn S.get<T>` vs non-generic requirement = E0413. Statement `Pad impl Plain;` -> E0832
  before D702. Tests `test_interface_is1_a4_review_fixes` (bool + two statements native O0 + O2), each failed on old.
- Qualified members (D719): `qualified_member_name(f)` = `T.I<A>.m` from the written qualifier; declare pass lifts
  the D711 E0901 gate for local receivers (statement targets stay E0901), `functions` map + link name use it, so
  `Mul<f32>` / `Mul<Vec3>` members coexist. check_conformances: qualified index (owner, Interface*, resolved args
  text, method) taken before `fn T.m`; unused qualified -> E0413; non-interface qualifier -> E0003; a qualified
  member with the wrong signature -> E0413 (no E0416 cross-conformance message). find_method: one qualified
  candidate answers `v.m()`, two -> E0416 "call Vec3.Mul<f32>.mul(..) or Vec3.Mul<Vec3>.mul(..)".
- LSP: no interface_text format change (qualifier lives in link names / conformance_methods keys) -> prefix kept.
- Tests: `test_interface_is1_qualified_members` (two-instance accept, single qualified native O0 + O2, ambiguous
  E0416, bad qualifier E0003 / E0413, wrong signature E0413); `forms_parse` line 8 E0901 -> E0003 (gate lifted);
  CRUX_INTERNAL_RECHECK_INSTANCES=1 is1 pass. Accepts fail on the A5-era binary by construction (gate refused all).
- Not done (time box, debt rows): qualified call syntax, bound dispatch via conformance_methods, operator dispatch
  (no operator overloading in the compiler yet), statement-target qualifiers, lsp-incremental qualified recheck.
### C3 (branch `is1-c3-lsp`)
- First commit: c-debt-batch3 nits. Rename's collision check builds one `text_scan` per file per request
  (was a byte-0 rescan per comment probe: 3000 qualified sites, 105 KB -> 27-39 s, now 0.04-0.6 s, scratch
  bench Debug); its scanner copy is gone (text_scan skips char literals now, so `'"'` opens nothing, also for
  folding / selection); dtor owner-note list skips `>=` / `>>=` tokens.
- features_navigation.cpp: `conformance_site` (no SymbolReference exists for these): list item / statement
  interface -> interface (hover = requirements + `T conforms to I (declaration list|statement)`), `type
  T[.I<A>].Name` name -> interface `type Name;` (`associated_interface` = qualifier, else the one conformance of
  T whose interface declares Name), requirement name -> itself + `requirement_methods` (legacy / statement via
  Function::implementation, lists via Program::conformance_methods; deduped). `fn T.m` hover: `Satisfies
  I.m.`; projection "Per impl" adds list-form definitions (statement ones are impl types already).
  `Server::requirement_sites` feeds references (features_workspace.cpp) too (D-C107).
- Completion (features_completion.cpp): `conformance_slot` = text before the cursor (`impl |`, `impl unsafe |`,
  `impl A, |` on the head line, `fn S.|`), answered from the current analysis, no probe: local interfaces,
  whole-module imports' pub interfaces as `alias::I`, `unsafe`; `fn S.` = unmet requirements (group 0) then
  S's methods.
- Quick fix E0412 (features_actions.cpp, D-C106) parses the A2 message (`T impl I is missing method 'm';
  define `fn T.m``); outline (features_symbols.cpp) statements + assoc defs.
- No checker / parser change. Legacy impl paths untouched (A5). Tests (test_lsp): requirement def / refs /
  hover twin with list + `fn u32.m` + `fn q::Sq.m`, conformance items hover / def / projection / outline /
  root recheck, completion slots, quick fix; all fail on the pre-C3 binary.

### A6 slice 2 (branch `is1-a6b-qualified`)
- First commit (is1-a6 review): `qualified_candidate` shared by enum_method + find_method (one distinct key
  -> it + privacy, several -> E0416; poisoned / duplicate-key candidates skipped). Enum native O0 + O2.
- Bound dispatch: bound_method records `Function::bound_interface`; the call Expr carries it
  (`Expr::bound_interface`, copied by instances.cpp clone); concrete_method looks up
  `Program::conformance_methods` (interface, type name, "" args: bounds never name a generic interface,
  name) before the name-based fallback. Generic instances keep template_method (qualified member has
  `T.m` name). Statement conformances still dispatch by name (legacy impl path, no conformance_methods).
- Qualified call syntax (D720): parser already read `Vec3.Mul<f32>.mul` as Name `Vec3.Mul.mul` + args on the
  type (type_arguments_follow scan; `a < b`, `p.b < 4` tested unaffected), so no parser change.
  checker `qualified_member_call` (top of validate_qualification) rewrites the text to the key when
  `functions` holds it; `qualifier_text` shared with qualified_member_name. E0416 suggestion compiles (test).
- Cascade (debt :858): a list conformance claims its qualified members before any check -> no follow-on E0413.
- interface_text prints a pub qualified member under its key (plain -> qualified changed the link name but
  not the deep hash -> stale dependent link failure; test failed on old); prefix `crux-deep-5`.
- LSP: lsp-incremental shape `fn Tq.Tally.tally` add / remove / back (E0412 toggles, bound call).
- Tests: test_interface_is1_a6_review_fixes, _qualified_bound_dispatch, _qualified_call_syntax,
  _qualified_member_interface_hash; fixes each failed on old.
- Not done (time box, slice 3): qualified members on statement targets (`fn u32.Score.score`,
  `fn q::T.I<A>.m` keep E0901, debt :857), ambiguous short `Self.Name` -> E0416 (debt :839).
### C3b (branch `is1-c3b-fixtures`)
- Review fixes (is1-c3): conformance_site covers the interface path only (`T` in `impl Tag<T>` -> generic site);
  E0412 stub inserts after `fn` + blanks, substitutes interface params with the item's spelled args (message
  names the bare interface); truncated rename scan -> collision (refuse); assoc-def hover head as spelled;
  no interface completion inside an open `<`. One test, fails on the pre-fix binary (def + hover head).
- Fixtures migrated to `struct T impl I` / `T impl I;` / `fn T.m` / `type T.Name`: test_lsp 3 tests (4 blocks),
  test_lsp_incremental 1 (statement on lib::Held), test_fmt_cx 4 cases (associated-types, generic-impl-bound,
  annotation-ends, statement-ends -> annotated statements), test_formatter 1, tests/formatter/interfaces.* 2 blocks.
- Kept + marked: "IS1 A5/C4 flips" test_lsp requirement_definition_lists_every_impl (new-form twin exists),
  test_fmt_cx render-options (impl next-line brace); "IS1 C4 flips" 5 tree-sitter corpus cases (titles) +
  VS Code scopes/interfaces.cx impl block (impl_declaration scopes). No grammar edit.
### A6 slice 3 (branch `is1-a6c-qualified`)
- First commit (is1-a6b review): `Holder<i32>.Score.score(&h)` -> owner_args takes the owner
  before the qualifier when the text is a qualified key (old E0901); concrete_method looks up
  conformance_methods by the template key for a generic instance (still template_method for
  generic members).
- Statement targets (D721): desugar_statements hands each qualified member to the statement
  reading like its qualifier (before the plain `fn T.m` pass; claimed (statement, method)
  pairs keep a plain duplicate out -> E0416). Declared + linked by key; implementation_other's
  one-name-per-type E0416 skips qualified members; check_conformances' qualified index skips
  statement-claimed ones; unmatched -> E0413 (local and `q::T` receivers; old E0901 gate gone).
  Foreign struct: implementation_structure registers a qualified member under its key
  (`Mul<f32>.mul`) and under the plain name only while it is the sole one (no D566 clash).
- Statement bound dispatch: check_implementations fills Program::conformance_methods
  (interface, conformance_key, args text, method) for statements, so `x.score()` on
  `T: Score` reaches `fn u32.Score.score` by key; pruned with the root by module.
  impl_method (`n.mul(..)`): plain match first, else qualified_candidate (one -> it, several
  -> E0416 naming each `u32.Mul<A>.mul(..)`).
- `Self.Name` (D722): adopt_owner_generics feeds a qualified member's own `type T.I<A>.Name`;
  ambiguous Name in a plain method -> E0416 (Source passed in from the declare pass).
- LSP: no interface_text format change (qualified pub members already print their key,
  crux-deep-5 kept). lsp-incremental shape not added (lane C owns the file; debt row).
- Tests: test_interface_is1_a6b_review_fixes, _statement_qualified_members (primitive +
  two `Mul<A>` statements + multi-module foreign struct / enum / generic interface, O0 + O2),
  _qualified_self_name. CRUX_INTERNAL_RECHECK_INSTANCES=1 on is1 tests.
- Left in A6: D720 / D721 alias spellings (HX), operator dispatch (c7).

### A5 (branch `is1-a5-remove-impl`, slice 1)
- First commit (is1-a6c review): implementation_structure's plain clash check skips an alias held by a
  qualified member (plain wins either declaration order); E0416 `Self.Name` in a qualified member names
  the missing `type T.I<A>.Name`. Test test_interface_is1_a6c_review_fixes (fails on old).
- Second commit (debt :884): check_conformances resolves a list item's interface args with the
  struct / enum's own generics in scope (TypeParameters) -> `struct Wrap<T> impl Tag<T>`, `enum Opt<T>
  impl Mark<T>, Tag<T>` check + run O0 / O2. test_lsp is1_c3 review pin E0100 -> only E0412 (lane C file,
  that expectation only). Bound dispatch untestable: bounds with interface args (`X: Tag<i32>`) do not
  parse yet.
- Parser: `impl` at item start -> skip head + balanced `{..}` (iterative depth count, any nesting) or
  `;`, then E0701 "legacy implementation-block syntax; declare `struct T impl I` and define `fn T.m` at
  module scope"; recover() treats E0701 like E0003 (resumes at the next item, later errors report).
  `impl` stays reserved. No Implementation comes from the parser any more; statements still desugar
  into Implementation (D715) -> checker legacy machinery kept for slice 2.
- E0701 vs doc block: D723 (no code moves). Manual ch13 E0701 section + index row + regen; syntax case
  `legacy_impl_block_rejected` (compile_error E0701) + capabilities + manifest re-pin.
- Fixtures flipped (marked only): test_compiler 'A5 flips' (6 sites; syntax recovery test rewritten: the
  impl-member recovery cases are gone, E0701 recovery cases: broken member, 3000-deep nesting, `pub`,
  generic head, unclosed); test_lsp _lists_every_impl -> _legacy_impl_rejected (E0701 x2). test_fmt_cx
  (lane C file, fmt-cx-render needs C++ parse): `shapes` + `render-options` legacy blocks -> new form.
- Slice 2 (left): rehome desugar_statements / signature_matches / resolve_interface /
  conformance_target off Implementation (D715 statement record), then delete Implementation /
  implementations / check_implementations / implementation_* / D566 block / interface_text impl lines
  (cache prefix crux-deep-6 if the text changes) / parser Self subst (self_target, self_types,
  replace_self) / formatter.cpp impl handling; checker message `impl I for ` (checker.cpp ~8535) goes
  with it; `grep -n implementations src` = 0.

### A5 slice 2 (branch `is1-a5b-delete-impl`)
- First commit (is1-a5 review nits): a list ConformanceDecl records its declaration
  (`owner` index + `owner_enumeration`) -> check_conformances takes the owner generics without a
  name scan (index, not a copy: opaque parameter types key by the GenericParam address). Legacy
  head skip eats a stray `}`; recovery test pins one E0701 for `impl I for S }` (old binary already
  gave one: recover() skipped it, so no behavior change).
- Rehome (D724): statement record renamed + stripped of legacy-only fields (`placeholder`,
  `unnamed_failure`, `statement` - every record is a statement now); `check_implementations` ->
  `check_statements`, `implementation_target / _other / _structure` -> `statement_target /
  statement_method_type / statement_structure`; legacy branches dropped (`impl I for T` message
  spelling, `impl.statement` gates on conformance_methods, the legacy-impl `Self.Name` skip in
  adopt_owner_generics). The E0102 'generic type names the template bare' text (unreachable:
  statements with args stop at E0901, list targets carry none) now reads `Holder impl I`.
- Deleted: parser `self_target` / `self_types` / `replace_self` (never set since slice 1),
  formatter.cpp + tests/lex_probe.cpp `annotation_ends(module.implementations)`, interface_text
  `impl I for T` lines. A statement's resolved associated types moved onto its `conform .. stmt`
  line (D475 key kept) -> prefix `crux-deep-6`. The D566 blocks stay: they now serve statement
  methods (declare after inherent ones, one name per type), comments reworded.
- `grep -rn 'implementations\|Implementation\b' src` = 1: prose 'implementations' in an LSP
  comment (features_navigation.cpp ~1623, lane C region, English not the type).
- LSP: renames only (requirement_methods, satisfied_requirements, associated hover 'Per impl').
- Tests: formatter E0701 refusal case (test_formatter invalid-input list); stray-brace recovery case.
- Perf: `cruxc check` child CPU, 3000 structs `impl Shape, Tag<i32>` + 6000 methods, paired x5:
  main 2.891 s -> 2.469 s median (0.854; the owner-index nit drops the per-item type scan).

### C4 (branch `is1-c4-grammar`, grammar slice)
- First commit: lane C debt rows. SAFETY hint scan runs up to the `unsafe` block, so a block
  comment closing on the block's line (`/* SAFETY: ..\n */ unsafe {`) counts (test fails on old);
  projection hover header `Per conformance:`; comments name `X impl I` / `fn X.m`; fmt-cx layout
  snippet statement target = owner; `WorkspaceIndex::degraded` kept (D-C113); clang-tidy 0 findings.
- tree-sitter: `impl_declaration` + its `type Unit = X;` member form gone (interface bodies take
  `type Unit;` only, spec section 20); `impl` stays a keyword (lists / statements); regenerated.
  Corpus: 4 "IS1 C4 flips" cases rewritten to `fn T.m` / `T impl I;` / `type T.Name` / lists, one
  pin case `Legacy impl block is an ERROR` (ERROR head, the `fn` member parses, ERROR `}`).
  tags.scm + Zed outline entries dropped; Zed `rev` = the grammar commit (re-pin after a rebase).
- VS Code: impl head rule keeps `impl` / `unsafe` / types, drops the `for` scope; scope test drops
  the legacy blocks, keeps an unfinished conformance head stopping at `let`.
- fmt-cx: `impl_declaration` + its `declaration` branch deleted; a legacy block falls to the `fn`
  path and fails (snippet `reject-legacy-impl`: C++ E0701, Crux refuses; old fmt-cx laid it out).
- LSP: no legacy-only path left (outline / semantic tokens / folding read the new nodes only).
- Checks: tree-sitter test 66/66 (ERROR only in the pin), check-editor-grammars `--compiler` 1222
  sources 0 ERROR, 0 demoted; TextMate check 0 problems + scope tests pass; Zed pin check ok.
- Left (C4 doc slice): manual ch04 Interfaces section, ch13 prose, IMPLEMENTATION.md,
  `crux capabilities` (debt :288).

### A7 leftovers (branch `is1-a7-leftovers`, slice 1)
- First commit (is1-a5b debt rows): E0416 texts 'another impl' -> 'another conformance' (no test
  pinned them); legacy comment wording -> statement record / statement method;
  ConformanceDecl::owner states its invariant + `assert` in check_conformances (name match).
- Instance statement (D725): `Holder<u8> impl I;` -> E0102 naming `Holder impl I;`; compound
  targets keep E0901. Pins in test_generic_type_impls / _statement_rules / _parse_recovery moved
  E0901 -> E0102.
- Compound generic assoc: project_associated maps every template parameter in the definition
  (`Pair<T>`, `T*`, arrays, qualified `type Holder.Get<i32>.Item = Pair<T>`) via
  substitute_instance_type (const_cast as instances.cpp substitute); E0901 refusal removed.
  Tests in test_interface_is1_a2_review_fixes (bound pull + qualified members, O0 + O2, E0102
  mismatch). interface_text unchanged -> prefix crux-deep-6 kept.
- Foreign E0416 (debt :893): find_method collects interface_methods keys `I<A>.m` when the plain
  alias is gone -> qualified_candidate (E0416 naming each call). Same-named structs of two
  modules with one-name qualified members: already fine, now pinned
  (test_interface_is1_foreign_qualified_ambiguous, O0 + O2).
- CRUX_INTERNAL_RECHECK_INSTANCES=1 on is1|generic|interface tests: pass.
- Left (slice 2, time box): D720 / D721 alias spellings (debt :874, :891): qualified call /
  statement qualifier through an import alias or module path (`m::Vec3.Mul<f32>.mul`,
  `fn u32.o::Mul<V>.mul` vs `u32 impl Mul<V>;`) -> resolve the qualifier as an interface and
  compare resolved args instead of written text.
- User question: `type Holder<T>.I<A>.Name` (params written on the owner) is not accepted; the
  agreed spelling is `type Holder.I<A>.Name` with implicit params (D476), which now works for
  compound types. Add the explicit-params spelling, or keep one spelling?

### A7 slice 2 (branch `is1-a7b-aliases`, based on `is1-a7-leftovers` rebased onto main)
- First commit (is1-a7 review rows): D725 hint for a local template = list form
  `struct Holder<T> impl Mul<f32> { .. }` (old `Holder impl I;` led to E0415), foreign keeps
  `q::Holder impl I;`; E0415 + D725 hints print interface args (qualifier_text) and say 'type'
  for a non-generic target. find_method foreign fallback: inner E0111 skipped (outer check uses
  the chosen entry's home). project_associated projection (`type Holder.Item = T.Item`): not
  writable (parser E0003), comment narrowed + pinned. test_interface_is1_a7_review_fixes; the
  _statement_rules pin moved to the list-form hint.
- D726 alias spellings: free `spelling_key` + `unit_of`; Checker `resolved_qualified_call`
  (after the exact key, before the generic path); find_function matches a foreign qualified
  member by key (`keyed`, owner prefix = text before the qualifier); desugar_statements
  compares target / qualifier keys after the text match. interface_text unchanged ->
  crux-deep-6 kept. test_interface_is1_qualified_alias_spellings (type alias arg, statement
  alias arg, module path owner, import alias + type alias statement member; O0 + O2; failed
  on old).
- CRUX_INTERNAL_RECHECK_INSTANCES=1 on is1|interface|generic tests: 75 pass.
- Not done: `type Holder<T>.I<A>.Name` (user question above, untouched); third-module
  statement member from a caller without the interface (debt).
### C4 slice 2 (branch `is1-c4b-docs`, docs)
- Manual ch04: new "Interfaces" section (lists, `fn T.m`, `type T.Name = X;`, statements +
  coherence E0414 / E0415 / E0418, qualified `type Vec3.Mul<i32>.Output` / `fn Vec3.Mul<i32>.mul`
  (E0416), generic `struct Holder<T: Score> impl Score`, pub E0417, `unsafe` markers, E0701 legacy
  block); three `crux run` doctests (exit 12 / 20 / 10); stale "Not yet: interfaces" line gone.
  Examples use `i32` for `Mul<..>` (no float exit codes); `Mul<f32>` stays the spec's example.
- ch13: E0416 prose names the qualified-member fix (`fn Square.Land.area`, checked by hand: runs).
- IMPLEMENTATION.md: methods line + syntax amendment 11 describe the shipped IS1 forms; the
  legacy block only as removed E0701.
- `cruxc capabilities`: D-C114 (editor-r3d.md Calls); test fails on old.
- Checks: manual-doctest 130 pass / 0 fail, manual-doctest-selftest OK, doc links 0 dead.

### A8 (branch `is1-a8-spelling`, based on `is1-a7b-aliases`)
- First commit (is1-a7b review rows): resolved_qualified_call reads the qualifier in the
  owner's module only when the caller names no interface by it (`caller_interface`); hits
  collected across this module + imports, two modules -> E0416 (unreachable while imports
  stay acyclic + E0415 placement: debt row); spelling_key keeps a leaf form's name.
  test_interface_is1_qualified_call_caller_interface_shadows (failed on old: bound to vec::Mul).
- D727: Parser `skip_owner_args` (bounded lookahead, depth <= 64) after the owner of
  `fn X..` / `type X..` member heads; `Module::explicit_owner_args` records (owner as written,
  suggestion, `<..>` span). Checker `reject_explicit_owner_args` runs before
  desugar_statements and reads the owner's declaration in its module's own lists (an import's
  types are not registered yet then). LSP: one E0419 branch in features_actions.cpp.
  test_interface_is1_explicit_owner_params_one_spelling (type / fn / nested `>>>` / non-generic /
  foreign two-param owner / depth-70 -> E0003; failed on old: E0003 + E0412),
  test_lsp test_code_action_drops_explicit_owner_params. interface_text unchanged -> crux-deep-6
  kept. Seed cases: none supplied.
- Checks on tip: RECHECK_INSTANCES=1 interface|is1|generic 77 pass; full test_compiler 391 OK
  (5 skipped); lsp-incremental 300 seq 0 failures; G1 / G8 (108 files) / G2 98/98 pass
  (fuzz-replay-parser + manual-doctest-selftest inside G2).

### Phase end (branch `is1-phase-end`)
- First commit (is1-a8 review nits): E0419 owner lookup also reads generic aliases
  (`type Twin<T> = Holder<T>; fn Twin<T>.G<i32>.g` -> "parameters come from `type Twin<T>`"; old
  "takes no parameters"); `written_tokens` puts one space per source gap + after ',' (old
  `Get<&muti32>`); reject_explicit_owner_args call moved above the A3 comment.
- Security review (untrusted parse, high): legacy E0701 skip (iterative brace count), skip_owner_args
  (depth 64, stops at `; { } ( =`), qualified heads, statements, lists all bounded + progress.
  Finding (fixed): recover() asks conformance_statement_start at every skipped token and each ask
  rescanned its `<` group / `a::b` path -> O(n^2) on `a<a<..`, `a::a::..`, `; a<[ ..` (4 KB
  0.44 s vs pre-IS1 0.035 s; 1 MB hours). Fix: path ends + every `<` / `(` / `[` group outcome
  memoized per parse (explicit frame stack; an opener's outcome depends only on later tokens),
  same answers. `CRUX_INTERNAL_TYPE_SCAN=1` also prints `statement-scan N`;
  test_interface_is1_statement_head_scan_linear (4 forms, 2000 -> 8000 <= 4.4x + resync pin).
- 1 MB adversarial per form (17 forms: legacy many / deep / unclosed, owner args many / deep,
  qualified many / deep, statements many / angles / brackets, recovery angles / brackets / paths,
  member errors, list long / deep): 256 KB -> 1 MB ratio 2.1-4.1, max 5.5 s vs 4.1 s plain-fn
  baseline (`cruxc check`, best of 3).
- Fuzz: six seeds `tests/fuzz/regressions/is1-*.cx` (lists, statements, qualified, owner args,
  legacy impl, recovery); fuzz-replay lexer / parser / checker / formatter green.
- first_diag_parity old = pre-A1 main `1dbbf19e` (IS1 A0 tip) vs new, corpus = full
  test_compiler run (395 OK) + case files: 3838 fixtures, 1683 rejected by old, 267 diffs, all
  interface cases (new syntax old cannot parse: 103 E0003 -> accepted, 164 E0003 / E0411 -> IS1
  codes E0102 / E0412-E0419 / E0701 / ...); 4 without `impl` / `interface` checked by hand: deep
  qualified head, `struct X:Interface` (E0411 retired A2), `Self` in `fn P.make` (A2), receiver
  path `fn data::Counter.extra` (A1). No other difference -> no fix.
- Not reviewed here (plan named parser forms only): checker coherence / visibility holes from the
  Security review list (statement in a module owning no part, alias targets E0111, D569 private
  methods) -> debt row.
- Editors live check = user (ROADMAP "Sign-off (IS1)").
