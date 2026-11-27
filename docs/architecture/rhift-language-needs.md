# Rhift language needs (RF2.e: L-6, L-3, L-7)

Rhift needs not gated at G1 (`C:/repos/rhift/docs/architecture/rhift-design.md` section 7). One section per need:
problem, approach, files, verify. Calls at the end (lane A D-numbers).

## L-6 Native flag sets

**Problem.** Every Rhift desc carries flag fields (`BufferUsage = .vertex | .copy_dst`). Spec section 14 has open
`c enum`s with `|` for C flags, but a native closed enum has no set type: callers OR raw integers.

**Approach (v1).** Library type plus one checker rule, no new syntax.
- `std::flags::Flags<E>` (`stdlib/std/flags.cx`): `{ pub bits: u32 }`, bit `i` = variant `i` of `E` in
  declaration order. Methods `empty`, `from_bits`, `raw`, `is_empty`, `contains`, `intersects`, `insert`,
  `remove`, `set`; `ops::BitOr` / `BitAnd` / `BitXor` / `Eq` conformances (c7 operators).
- Checker (`flags_element`, `flag_literal`, `operator_call` in `src/checker.cpp`): where a `Flags<E>` is expected,
  a variant literal `.v` or `E.v` of `E` becomes the initializer `{ bits: 1 << index }` (a constant). A binary
  operator whose left operand is such a literal and whose expected type is `Flags<E>` dispatches to the set's
  operator, so `.a | .b`, `E.a | .b`, `f.contains(.a)` and `takes(.a)` all read like C flags.
- `E` must be fieldless (E0102 names the payload variant) and have at most 32 variants (E0102).
- C ABI: one `u32` field, so the layout is `uint32_t`. A bind-c C flag enum stays a `c enum` (open, `|` built
  in); crossing over is `Flags<E>.from_bits(c.raw() as u32)` / `f.raw()`.

**Verify.** `test_native_flag_sets` (test_compiler.py): debug + release run of literals, operators, methods,
struct field, argument; E0102 for a payload enum and for a runtime `E` value where a set is expected.

**Gotcha.** `|` binds looser than `==` / `!=` (as in C): write `a != (b | c)` or bind the set first.

## L-3 Test skip with reason

**Problem.** GPU tests must not pass on a machine without an adapter (C3 gate rule: skip != pass); the runner had
pass / fail / expected panic only (D637-D640).

**Approach.** `std::test::skip(reason): never` (`stdlib/std/test.cx`) prints `crux-test-skip <reason>` and exits 77.
The runner (`run_unit_tests`, `src/project_main.cpp`) treats a test whose process printed that line and exited 77
as `skipped`: message = reason, human line `test m::x ... skipped: reason`, summary `N passed; F failed; S skipped;
X filtered out`, JSON `"status": "skipped"` + `test_summary.skipped`. The binary restarts at the next test, as after
a panic. A skip never fails the run; an expected-panic test that skips is skipped.

**Verify.** `test_unit_test_skip` (test_project.py): two skips + one pass, reasons, counts, exit 0, marker hidden.

## L-7 `const fn` v1 + `reflect` runtime descriptors (design; build = slices below)

**Problem.** Rhift wants `pub const VERTEX: VertexLayout = VertexLayout.of<Vertex>(&[..])` (const fn over struct
literals, calls, `offset_of` / `size_of`) and editor property panels over `reflect struct Params` (runtime field
list, read + checked write). Today both are E0901: the parser refuses `reflect` (src/parser.cpp "declaration
feature"), and `const` initializers fold only integer expressions, `Atomic.new` and a few compiler-known
initializers (spec section 12 Atomics, section 13). std::dylib's `load_table` / `resolve_table` read their table
shape through the private `link_table<T>()` builtin (D-C69) that `reflect` should replace (user 2026-11-25).

### `reflect` descriptors v1 (first: user pull-forward)
- Syntax: `reflect struct T { .. }` (keyword already reserved, spec section 13; grammar `struct` rule has it).
  Allowed on plain and `c struct`s, not generic templates in v1 (E0901 "reflect of a generic struct"), not enums.
- Query: `std::reflect::fields<T>(): Fields` and `std::reflect::info<T>(): StructInfo` (`name`, `size`, `align`,
  `fields()`). T must be a `reflect struct` (E0102 "T is not a reflect struct; declare `reflect struct`") or a
  type parameter (checked per instance, like `link_table`).
- Data: the compiler emits one static read-only descriptor per reflected type, only when a query names it (rule 11
  "no runtime metadata unless a program asks"): per `pub` field `name`, `offset`, `size`, `kind` (closed
  `FieldKind`: bool, i8..i64, u8..u64, f32, f64, struct, enum, array, pointer, other) and, for `struct` fields of a
  reflect type, a link to its descriptor. Private fields are absent (spec 13: explicit registration later).
- Representation v1: the `link_table` pattern (PointerMethod lowering returns a static `StringView`; std walks it
  with no allocation). Later the same text becomes a typed constant slice once const aggregates land (const fn
  slice 4) without changing the std API.
- Access: `FieldInfo.get<V>(self, value: &T): V?` / `set<V>(self, value: &mut T, v: V): bool` check `kind` against
  `V` at run time (null / false on mismatch) and go through one `unsafe` offset read / write inside std, so user
  code needs no `unsafe`, the loan is the caller's `&` / `&mut` (spec 13: checked mutation takes a loan).
- dylib: `load_table<T>` / `resolve_table<T>` require `T` = `reflect c struct` of pointer fields and read names
  from the descriptor; `link_table` and `@runtime::builtin` go away (E0872 text kept for non-pointer fields).

### `const fn` v1
- `const fn f(..): R { .. }`: body = ordinary checked code limited to: locals (`let` / `var`), integer / float /
  bool arithmetic and comparisons, `if` / `while` / `return`, struct and array literals, field reads and writes on
  locals, calls to other `const fn`s, `size_of` / `align_of` / `offset_of`. Anything else in the body = E0901
  naming the construct (pointer ops, `unsafe`, heap, I/O, extern calls, closures, interfaces).
- Evaluation: an interpreter over checked Expr trees in the checker (new file next to the const folder at the
  lane C seam `src/checker.cpp` const eval ~16255; PF1.c composite consts land there first, keep both), values =
  integers / floats / bools / aggregates. Budget: 1M steps + call depth 256 per top-level constant (E0835-style
  actionable diagnostic naming the constant, never a hang); results cached per (fn, args) within a check.
- Contexts: `const` initializers, array lengths (spec section 5: becomes valid), `static_assert`, field defaults,
  associated consts. A `const fn` stays callable at run time (same body, ordinary codegen).
- Interface hash: a `pub const fn` body is part of the module interface (cross-module callers fold it), so its
  body hash keys dependents (spec 13 "body hash becomes a build-cache dependency").
- R4-12 `fields_of<T>()` (D1040-D1043, r4-rhift-spec-notes.md `## R4-12`) folds in naturally after slice 4: it
  returns the same descriptor data as a const slice; parked until then (D1043 stands).

### Slices (each < 1 h, in order)
1. reflect parse + flag + `info` / `fields` builtin (descriptor text) + std::reflect walker + get / set; tests:
   field list of a reflect struct, private field absent, E0102 on a plain struct, checked set kind mismatch.
2. dylib onto reflect: `load_table` / `resolve_table` read the descriptor; drop `link_table`; dylib tests unchanged.
3. const fn interpreter: scalars, locals, `if` / `while`, calls, budget diagnostic; array length + `static_assert`.
4. const fn aggregates: struct / array literals, field writes, `offset_of` / `size_of`; `VertexLayout.of` shape test.
5. cross-module: `pub const fn` body in the interface hash; cache test (body edit rebuilds the caller).

## Calls

- D1045 (L-6): `Flags<E>` is a std library struct plus one checker coercion (variant literal -> one-bit set where
  a set is expected), not a `flags enum` declaration form (spec 14: no flag-specific second enum syntax).
- D1046 (L-6): v1 coerces variant literals only (`.v`, `E.v`); a runtime `E` value needs `Flags<E>.from_bits(..)`
  until an enum-index query (spec section 13 variant queries) lands; E0102 otherwise.
- D1047 (L-6): storage is `u32` (VkFlags, D3D12 flag enums are 32-bit); more than 32 variants is E0102. A
  64-bit set (`VkFlags64`) is a later `Flags64<E>`.
- D1048 (L-6): `bits` is public so C values map in and out and unknown bits survive a round trip (as an open
  `c enum`); the set has no invariant to protect.
- D1049 (L-3): skip = print a marker line + exit 77 (no unwinding exists, spec section 8), not a runtime hook in
  the test harness; the runner needs both the marker and status 77, so a test printing the marker text and then
  panicking still fails.
- D1050 (L-3): skipped is its own status and count; skips never fail `crux test` (CI reads `test_summary.skipped`;
  a `--fail-on-skip` flag can come later).
- D1051 (L-3): `skip` outside `crux test` exits 77 (the automake skip status) after printing the same line.
- D1052 (L-7): reflect descriptors are emitted only for types a query names (not every `reflect struct`), so an
  unused `reflect` costs nothing (rule 11 (a) / (d)).
- D1053 (L-7): v1 descriptor = static text walked by std (the `link_table` pattern), a typed const slice later;
  the std API (`StructInfo`, `FieldInfo`, `FieldKind`) does not change between them.
- D1054 (L-7): checked access = run-time kind check returning null / false, no panic, no `unsafe` in user code.
- D1055 (L-7): `const fn` evaluation budget 1M steps + depth 256 per constant, fixed (no flag in v1).
- D1056 (L-7): reflect before const fn (user 2026-11-25 pull-forward); R4-12 stays parked behind const fn slice 4.
- D1065 (L-7 s1): `reflect` is a contextual word (only before `struct` / `c struct`), not reserved, so the
  std module is `std::reflect` as designed; `reflect fn` / `reflect enum` keep E0901.
- D1066 (L-7 s1): v1 `get` / `set` accept only the field's exact scalar kind (bool, i8..u64, f32, f64; same
  size); struct / enum / array / pointer fields answer null / false until a type-identity check lands
  (a kind match alone could reinterpret a struct holding owners).
- D1067 (L-7 s1): `StructInfo<T>`, `Fields<T>`, `FieldInfo<T>` carry `T` (phantom), so `get(&value)` is typed
  to the reflected struct and a descriptor cannot be applied to another type; `FieldKind` names `structure`
  / `enumeration` (`struct` / `enum` are reserved) and `isize` / `usize` map to the pointer-width kind.
- D1068 (RF2.d.2 s2, Ptah P-011): a block arm of a value-producing `match` must leave (`return` / `never`
  call); blocks keep yielding no value (explicit-return rule), a falling-through block arm is E0102. v1 takes
  straight-line statements ending in the exit only; `break` / `continue` / nested control flow there stay
  E0901 (the borrow checker walks the arm inside the expression, like `try`'s early exit).
- D1069 (RF2.d.3, F-037): `memory::replace` / `swap` are `<linear ref T>`; bodies move by `copy` + `write`
  (no `forget`, which refuses linear, D584). Values only change places, so no obligation is lost.
- D1070 (RF2.d.3, F-037): a generic call whose result is a bare `T`, checked against an expected `X?`, keeps
  the whole optional when an argument already shows `T` is optional (`replace(&mut s.item, null)` on a
  `Token?` field); otherwise the result is still wrapped (`replace(&mut map_v, move v)` into `V?`).
- D1071 (RF2.d.3, F-037): `struct ArrayList<linear T>`: a list of linear elements is linear (D869), never
  dropped implicitly (E0208); `pop` / `swap_remove` / `remove` move elements out, `destroy_empty(self)` ends it
  (panics if non-empty: static emptiness is not tracked). A bare re-spell `fn Owner<T>.m` on an owner with a
  `linear` param narrows the member to non-linear args (E0102): `clear`, `truncate`, `as_slice`,
  `as_mut_slice`; any other owner keeps E0419 (D727). `index` / `index_mut` borrow through the pointer
  (views of linear elements are staged), so their out-of-range panic is now an assert (P0009, same text).
  Std `Store<T>` does not exist yet (R5): its handle tables get the same rule when it lands.
- D1075 (L-7 s3): const fn v1 runs integer / bool scalars only (params, result, locals); a float, struct /
  array literal, pointer op, `unsafe`, `defer`, labeled jump or non-const call in the body is E0901 naming
  the construct (floats + aggregates = slice 4). The fn still compiles and runs as a plain fn.
- D1076 (L-7 s3): a const item calling a const fn checks in the body pass, after its unit's const fn bodies
  and before other bodies; so struct-field / signature array lengths cannot call a const fn yet (E0901),
  body-local array lengths, block / module `static_assert` and const items can.
- D1077 (L-7 s3): evaluation follows run-time semantics: `+ - * / %` and integer `as` out of range,
  division by zero and bad shift counts are E0835 (the trap, at compile time); `+% -% *%` wrap.

- D1078 (L-7 s4a): const fn floats follow run-time IEEE semantics: f64 ops in double, f32 rounds to
  float after each op (exact for `+ - * /`), float `%` = fmod; float -> integer `as` truncates then
  E0835 on NaN / infinity / out of range (spec section 5 trap). Aggregates stay E0901 until slice 4b.
- D1079 (L-7 s5): every const fn body enters its module's interface text, private ones too (a
  `pub const fn` calls them and importers run them), spelled from the checked tree with locals
  by first-use order. Editing any const fn rekeys importers; tighter (reachable-from-pub only)
  = later if rebuilds show up.

### L-7 slice 6 implementation notes (l7-s6)
- s4b review shoulds: the Machine charges every scalar cell an array repeat builds before
  allocating (nested repeats multiply) and every aggregate copy (local / place / `op=` reads);
  call arguments and returns move. One 1M-step budget bounds work and memory (E0835).
- Generic const fn: `const fn VertexLayout.of<T>()` runs per call. `const_eval::Generics`
  (checker hooks) substitutes the call's `instance_call` args (nested generic calls inside a
  generic body substitute through the running instance) and lays out unfolded
  `memory::size_of<T>()` / `align_of<T>()`. `const_callee` keys a generic call by its template's
  link name. Subset: a layout PointerMethod is runnable; a T-typed value is not (E0901).
- Constants reading a call constant's parts (`[K.f]`, `K.g[0] + 1`, `= K`) are call constants
  too (fixed point over the unit's constants, any order); dotted names depend on their first
  segment in `holds_const_call` / `const_order`.
- Left: `offset_of<T>` over a type parameter (E0834), R4-12 `fields_of`, per-(fn, args) cache,
  struct-field / signature array lengths calling a const fn (D1076).

### L-7 slice 5 implementation notes (l7-s4b)
- `interface_text` (src/checker.cpp) adds `const fn <link> <tree>` per const fn via
  `ConstFnSpeller` (kind, text, type, folded values, link names, field indices, local order).
  Test `test_const_fn_body_rekeys_importer`: editing a private helper a pub const fn calls
  changes the importer's constant (shown [3, 3] without the line).
- Left after L-7: generic const fn (`VertexLayout.of<T>()`), R4-12 `fields_of`, per-(fn, args)
  cache, struct-field / signature array lengths calling a const fn (D1076).

### L-7 slice 4b implementation notes (l7-s4b)
- s4a review BUG: the Subset returns early on a folded float constant too (a float const item
  read in a body ran into the non-local name refusal).
- `const_eval::Value` = `bits` + `parts` (struct parts by field index, array elements). The
  Machine runs Initializer / ArrayLiteral / ArrayRepeat (each repeat element ticks the budget),
  Member / Index reads (in place on a local chain, else on the evaluated base, Temporary / Move
  pass through), writes through `x.f[i].g` chains rooted at a local, index bounds -> E0835.
  Subset: params / results / names / literals of `runnable` types (scalars, sized arrays, named
  structs); operators keep scalar operands.
- Checker `constant()`: a struct / array const item calling a const fn runs it and stores
  `constant_tree(Value, type)` (ArrayLiteral / Initializer over folded leaves) as its expr, then
  binds it as a PF1.c composite (uses copy it, importers read it as interface text). A part no
  literal holds (an enum, a short value) is E0901 at the constant.
- `VertexLayout.of()` shape test = the non-generic static method form; generic const fn
  (`VertexLayout.of<T>()`) stays E0901 (hardening-debt `## L-7 slice 3` rows).

### L-7 slice 4a implementation notes (l7-s4)
- Review BUG fix: checker `const_order` places const fn bodies and call constants by dependency
  (body after the call constants it names by spelling, constant after every const fn its calls
  reach); a cycle keeps fns-first. The Subset refuses a non-constant, non-local name (a `static`).
- Floats: Machine values stay `Wide`; a float is its f64 bit pattern (`encode` / `float_value`);
  `run_const_calls` sets `floating_constant` for a float-typed result. `size_of` / `align_of` /
  `offset_of` in a body fold during the body check, so the Machine sees constants (no new code).
- Left: slice 4b aggregates (struct / array values in the Machine, field writes, result -> composite
  constant tree for PF1.c lowering, `VertexLayout.of` shape test), slice 5 interface hash.

### L-7 slice 3 implementation notes
- `src/const_eval.{hpp,cpp}`: `Machine` walks checked trees (locals by symbol, `x op= v` via the empty
  `PlaceValue` the checker inserts), `Subset` = the v1 check. Program::const_functions maps link name ->
  fn; `const_ready` set after the body checks and passes the subset (checker `const_fn_subset`).
- Checker `run()`: const fns first, then `call_constants` (`holds_const_call`), then other bodies.
  `run_const_calls` runs a non-folded tree holding a const fn call (const items, `static_assert`);
  array lengths go through `ready_const_fn` + `const_eval::call` in `fold_length_value`.
- No per-(fn, args) cache yet (doc above): each constant context re-runs (budget bounds it).

- D1072 (L-7 s2): a dylib table is a `reflect c struct` whose fields are all `pub` (E0872 names a private
  one): std::reflect lists only pub fields, and a field std skips would stay uninitialized. Tables
  written before this slice add `reflect` + `pub` (no compat path, early stage).
- D1073 (L-7 s2): the descriptor grows two entries per field, `optional` (1 for an `X?` field) and the
  `@link::name` text (empty without one); std::reflect exposes them as `FieldInfo.is_optional()`,
  `link_name()` and `link_name_c()` (the bytes plus their NUL, a C string), all public: a serializer or
  binder may want the C name too.
- D1074 (L-7 s2): with `link_table` gone, a loader called from a generic body checks its table type
  per instance (src/codegen/instances.cpp clone, E0872 at the call), like D665; `@layout::..`
  directives now attach to `reflect struct` / `reflect c struct` (they were E0801).

### Implementation notes (L-7 slice 1, `l7-r9`)
- Parser: `reflect struct` / `reflect c struct` set `Structure::reflect` (src/parser.cpp); a generic one is
  E0901. Checker: std::reflect's `@runtime::builtin` `reflect_descriptor<T>()` (static StringView, the
  `link_table` pattern) and `reflect_kind<V>()` (u32); `info<T>` / `fields<T>` are sealed by path
  (`Function::reflect_query`) so a concrete non-reflect T is E0102 at the call. Text built by
  `crux::reflect_descriptor` (src/checker.cpp, laid_out + field_offset); lowering answers per instance.

### Implementation notes (L-7 slice 2, `l7-s2`)
- `crux::symbol_table_shape` (src/checker.cpp, was `link_table_descriptor`) only checks the shape now
  (reflect + c struct + pub + one pointer word per field); the `link_table` builtin, its checker query
  and its PointerMethod lowering are gone. `Function::foreign_table` calls check a concrete T in the
  checker and a generic-body T in the instance clone (D1074).
- stdlib/std/dylib.cx `load_table` / `resolve_table` walk `reflect::fields<T>()` and write each found
  address at `FieldInfo.offset` (no word-index arithmetic); the symbol is `link_name_c()`.
- Tests: test_compiler `test_std_dylib` (tables `reflect c struct` + pub; new rows: plain `c struct`,
  private field, generic wrapper accept / E0872 per instance); ctest `std-dylib` twins (tables gained
  `reflect` + `pub`, behaviour unchanged); manual ch. 17 example.
