# Rhift spec notes R4-1 / R4-13 / R4-14 (user-reviewed 2026-11-22)

Decisions (user walkthrough 2026-11-22, all option A):
- **D946** R4-1: generic code calls a receiver-less requirement as `T.name(..)` (qualify `T.Iface.name(..)` on E0416); not callable through `&I`.
- **D947** R4-1: type param named like a visible module alias -> E0101.
- **D948** R4-13: explicit `ref enum` / `linear ref enum`, `ref struct` rules reused; `_` / unbound arm over a linear payload -> E0208.
- **D949** R4-14: `from a, b` = union of listed inputs' loans; never inferred.

## R4-1 Receiver-less interface functions, called through a type parameter

### 1. Need
Rhift backend contract (rhift-design.md 4.2 :161-173): a backend is an empty marker type (`struct D3d12 {}`).
Its ~120 entry points take native objects, not a backend value. Generic code holds no `B` value, so it names
the backend by type:
```c
pub interface Backend {
    type Device; type Buffer;
    fn create_buffer(dev: &Self.Device, desc: &BufferDesc, at: Placement): Self.Buffer fails GpuError;
}
fn DeviceCore.create_buffer<B: Backend>(self: &DeviceCore<B>, desc: &BufferDesc, at: Placement): Buffer fails GpuError {
    let raw = try B.create_buffer(&self.raw, desc, at);   // <- the missing call form
}
```
Today (probed, main 38ed4a36, build/cruxc.exe): a `self`-less requirement already declares fine and conformance
checks it (E0412 / E0413); concrete calls run (`S.make(7)`, `N.open(5)` with `Self.Dev` types). Missing only:
`T.make(7)` in a generic body -> `E0110 unknown module alias T` (checker reads `T.` as a module path). Same for
an owner param (`fn H.mk()` on `struct H<T: Maker>`). So: one new call form, no new declaration form.

### 2. Proposal
- In a generic body, `T.name(args)` calls requirement `name` of a bound of `T` (`T` = type param of the fn or of
  its owner type). Same spelling as a factory on a concrete type (`Player.create()`, spec 4 Methods and factories).
- Works for any requirement; `self` ones may also be called this way (`T.get(&t)` = `t.get()`).
- Two bounds declare `name` -> E0416; qualify: `T.Backend.submit(..)` (same rule as qualified members today).
- Body checked once against the requirement (Self = T, `Self.X` = `T.X`); each instance calls the concrete
  `fn D3d12.create_buffer` directly. No table, no indirection.
- Object safety: a receiver-less requirement is not callable through `&I` (no value to find the table). `&I` stays
  formable for the other methods (spec 11 Object safety says the same for generic methods). `&I` = E0901 today; R4d d1.
- A type param named like a visible module alias -> E0101 at the param (no guessing which one `x.f` means).
```c
fn build<T: Maker>(): i32 { let t = T.make(7); return t.get(); }   // ok, build<S>() == 7
fn bad<T>(): i32 { return T.make(7).get(); }                     // E0102: T has no bound declaring make
fn two<T: Maker + Factory>(): T { return T.make(1); }            // E0416: call T.Maker.make(..) or T.Factory.make(..)
```

### 3. Options
- A (default): `T.name(..)`. Reuses the concrete factory shape; zero new syntax.
- B: free form `Backend.create_buffer<B>(..)`. No `T.` path rule, but unlike every other call; longer at ~120 sites.
- C: do not add; workaround = `self: Self` on every entry + pass `B {}` around (noise on every call, fake value), or
  methods on `Self.Device` (needs methods on associated types: not in spec, bigger change).

### 4. Rule 11 + interactions
- a no alloc; b freestanding; c lowers to a direct call a C programmer writes (`d3d12_create_buffer(dev, ..)`); d static
  call, cost visible; e nothing skipped; f one way (type-path call already exists); g one resolver branch + one key.
- Borrow checker: none new; args checked like any call; returned borrows use the requirement `from` (checker.cpp:4243).
- Linear / ref params: keep their written modes. Generics: one instance per backend (3 with Null) = the measured G2
  compile-time check (rhift-design 4.2 :202-206), no per-call cost. Later L7 default bodies call `Self.name(..)` same way.

### 5. Size (slices < 1 h) + seams
1. [O] checker: `find_function` (src/checker.cpp:4051): before `qualified()` (:4061 -> E0110 at :4040), `T.name` with T a
   type param of the fn / owner -> `bound_method` (:4136; receiver flag already derived at :4189); qualified
   `T.I.name`; alias clash E0101. Check: accept + reject tests via `cruxc check`.
2. [O] lowering: bound calls pick the impl by the receiver type (`c->args[0]->type`, src/codegen/instances.cpp:647-657;
   `concrete_method` :354, `template_method` :648). Record the bound param type on the call Expr, substitute per
   instance. Check: run O0 / O2, cross-module, `CRUX_INTERNAL_RECHECK_INSTANCES=1`.
3. [S] LSP def / hover on `T.name` (bound_requirements, checker.cpp:4107), spec 11 text + object-safety line, manual.
   Check: lsp test, doc check.

### 6. Tests
- accept: `T.make` returning Self; `Self.Dev` param + result (Rhift shape); owner param in `fn H.mk`; bound forwarded
  through 2 generic fns; cross-module interface + impl; enum and `u32 impl I` implementors.
- run O0 + O2: 3 implementors in one program, each instance reaches its own fn (distinct exit codes).
- reject: no bound (E0102); two bounds (E0416) + qualified ok; bad arg type (E0102); param named like alias (E0101).
- old-code proof: every accept test fails on main with E0110.

### R4-1 slice 1
Landed (branch `r4-1-static-iface`): seams 1 + 2 of §5 together (lowering was ~20 lines, so the call runs).
- Checker: `static_bound_param` (src/checker.cpp, before `find_function`) -> `T.name` / `T.I.name` with T a
  non-const type param of `current_function` (owner params included), no local `T` -> `bound_method(.., qualified,
  static_call)`. Qualified key `I.name` filters bounds by interface name (unknown bound -> E0102). Two bounds,
  static form -> E0416 naming both qualified calls; value form `x.m()` keeps its E0101 (pinned test).
- Call site stores T in `Expr::cast_type` (unused on Calls; no new field, no padding change).
- Lowering: `src/codegen/instances.cpp` clone -> bound Call with `cast_type.form == Parameter` probes
  `template_method` / `concrete_method` with the substituted T and the bare member name -> direct call.
- Already true before (probed): declaration, conformance (E0412 / E0413), concrete `S.make(..)`, `&I` E0421,
  value call E0102 ("type-qualified call").
- Tests: test_compiler.py `test_static_interface_*` (run O0 + O2 + RECHECK_INSTANCES, Rhift backend shape with
  `Self.Device` / `fails`, O0 IR direct call + O2 no `crux_vt$` / indirect call, 8-row reject table).
- Docs: manual ch04 `### Interface functions without self`, ch13 E0416 row + text, spec 11 paragraph.

Calls:
- **D-C244** D947 (type param named like an import alias -> E0101 at the param) not built: module paths use
  `::` now, so `T.x` is never a module path; such a name gets the parser's E0003 "module access uses '::'"
  migration error at the use. Left for slice 2 as a clearer param-site error, or drop D947.

Left (slices 2-3):
- 2: cross-module interface + impl test; E0101 at the param per D947 (or drop, D-C244); value-form two-bound
  call E0101 -> E0416 with qualified `x.I.m()` (one rule for both forms).
- 3: LSP def / hover on `T.name` (bound_requirements entry exists, no test yet); spec 11 Object safety line
  naming `T.m(..)`.

### R4-1 slices 2-3
Landed (branch `r4-1b-static-iface`); closes R4-1.
- Value form: `bound_method` raises E0416 for two bounds declaring the name in both forms (`static_call` flag
  gone); message names `T.A.m(..)` / `T.B.m(..)`, receiver passed as the arg (`T.Maker.get(x)` runs).
- D947 built at the param: `declare_generics` takes the unit's `imports`; a fn type param (own or adopted owner
  param) named like a module alias -> E0101 "named like the module alias". Struct / interface params unchecked.
- LSP: `index_call` links a static bound call on its last path segment (`make` of `T.make` / `T.Maker.make`)
  to the requirement; the LSP adds the impls -> hover + go-to-def work.
- Tests: test_compiler.py `test_static_interface_across_modules` (geo / shapes / gen, O0 + O2),
  `test_static_interface_two_bounds_value_form`, `test_type_param_named_like_module_alias`, generic_fn row
  E0101 -> E0416; test_lsp.py `test_static_interface_call_hover_and_definition`.
- Docs: spec 11 Object safety names `T.m(..)`; manual ch13 E0416 value form.

Calls:
- **D-C245** D-C244 left "param-site error or drop"; built it (plan order: build first): cheap, param-site
  message beats the use-site E0003 '::' migration error. Only fn generics (struct params: HX debt).

## R4-13 `ref enum`: tagged unions whose payloads borrow

### 1. Need
rhift-design.md 4.5 :373-378 and 4.9 :674-696:
```c
pub ref enum Placement { committed, dedicated, pool { pool: &GpuPool }, placed { heap: &Heap, offset: u64 } }
pub ref enum Acquired<B: Backend> {   // FrameImage = linear ref struct: borrows the swapchain, must be presented
    ready { image: FrameImage<B> }, suboptimal { image: FrameImage<B> }, out_of_date, occluded,
}
match try swap.acquire(&dev.graphics) {
    .ready { image } => { draw_into(&mut cl, &image, scene); discard try q.submit_present(move cl, move image); },
    .suboptimal { image } => { try q.skip(move image); try swap.resize(window.size()); },
    .out_of_date => try swap.resize(window.size()),
    .occluded => {},
}
```
Today: spec 6 :360 allows borrowed fields only in `ref struct`. `enum E { v { r: &i32 } }` -> E0204 "borrowed
references cannot be stored in enum payloads" (src/checker.cpp:9917). Not built yet: `ref struct` (R4b b6 / b7) and
`linear struct` (R4b b5); both parse-fail E0003 on main. R4-13 sits on top of b5-b7.

### 2. Proposal
- `ref enum` / `linear ref enum`: payload fields may hold `&T`, `&mut T`, `Slice`, `SliceMut`, `StringView`, a `ref
  struct` or another `ref enum`. Marker explicit, like `ref struct`.
- All `ref struct` rules (spec 6 :360-365) apply unchanged: one loan scope; storage = locals, params, returns, fields
  of `ref struct`, payloads of `ref enum`, local fixed arrays; never `new`, owned containers, globals, plain fields /
  payloads; copyable only if every payload is copyable and none holds `&mut`; destructor runs before loans end.
- Linear: an enum with a linear payload is linear (spec 9 :509 aggregate rule, already true for plain enums).
- Match by value on a linear enum consumes it; each arm must consume its linear bindings; an arm that drops a linear
  payload unbound (`_`, `.ready { .. }`) -> E0208. `match &a` only borrows; `a` still must be consumed later.
- `var` reassigned to another variant adds the new loans (as ref struct field assignment).
- Generic enum with a `ref T` payload must be `ref enum` (generics-borrowing.md D122, struct rule extended).
```c
ref enum Pick { none, one { r: &i32 } }
fn first(x: &i32): Pick { return .one { r: x }; }                 // ok: result depends on x
enum Bad { one { r: &i32 } }                                      // E0204: payload borrows; declare ref enum
struct Holder { p: Pick; }                                        // E0204: ref enum in a plain struct
match move acq { .ready { image } => keep(move image), _ => {} }  // E0208: `_` drops linear suboptimal.image
```

### 3. Options
- A (default): `ref enum` marker, ref struct rules reused word for word.
- B: infer ref-ness from payloads. One keyword less, but editing a payload silently changes where the type may be
  stored (API break); spec 6 :360 already rejects inferred ref-ness for structs.
- C: do not add; workaround (rhift 4.5 :383, 4.9 :698): `ref struct` + kind tag + optional fields
  (`Placement { kind, pool: &GpuPool?, heap: &Heap?, offset }`, `linear ref struct Acquired { status, image: FrameImage? }`).
  Needs only b6; costs runtime kind checks, no exhaustive match, and a linear `image?` must be consumed on every path.

### 4. Rule 11 + interactions
- a-e: no alloc, no runtime, same tagged-union layout as `enum` (C: `struct { tag; union {..} }`), cost visible, nothing
  skipped. f: `ref` prefix means the same on struct and enum. g: new = marker; linear-payload match rules are needed for
  plain linear enums anyway. Simplicity review :254 flags it as data-type growth: one prefix combo, no new concept.
- Borrow checker: variant literal = struct literal for loans; by-value binding moves the loans into the binding.
- Generics: monomorph unchanged (`Acquired<B>` per backend). Layout / codegen: nothing new.

### 5. Size (slices < 1 h, after b5-b7) + seams
1. [S] parser `ref` / `linear ref` before `enum` (src/parser.cpp:2270, b6 prefix code), flag on `Enumeration`
   (src/crux.hpp:1110), formatter, tree-sitter (editors/tree-sitter-crux). Check: parse + fmt round trip, grammar test.
2. [O] checker: lift E0204 for ref enum payloads (checker.cpp:9917); b6 storage checks for enum sites; plain struct /
   enum holding a ref enum rejected. Check: one reject test per storage site.
3. [O] borrow: variant literal loans, match-by-value loan move + per-arm linear consumption, reassignment. Check:
   borrow model cases (tests/borrow_model/seeds.py), run O0 / O2.
4. [O] generic `ref T` payload + Rhift acquire example end to end (with R4-7). Check: run O0 / O2, instance recheck.

### 6. Tests
- accept: Placement shape (shared refs, copyable); Acquired shape (linear payload consumed in each arm); `from` result;
  `match &p`; generic `Acquired<B>` over 2 marker types.
- reject: plain enum borrowed payload (E0204); ref enum in plain struct / `new` / global / container (E0204 / b6 storage
  code); unbound linear payload arm and `_` over it (E0208); source mutated while enum live (E0202); copy of one
  holding `&mut` (move-only error).
- trace: destructor before loan end; error exit with live linear payload cleans up (spec 9 :508).

### 7. Landed (branch `r4-13a`, slices 1-4 in one pass)
b5-b7 landed before (DF.4a), so the 4 slices went in together. Spec 6 bullet "Borrowed enums", spec 9 linear
enum line, manual ch6 "Borrowed enums" (doctested).
- Parser: `ref enum`, `linear enum`, `linear ref enum` set `Enumeration::ref_enum` / `linear`. Both fmt engines
  keep the prefixes (fmt-cx `declaration` eats `linear` / `ref` before `enum`; it refused `linear struct` with
  FMT0003 before, fixed too). Hover shows the prefixes. Tree-sitter: CLI not on host -> debt row.
- Checker: enum traits `borrows` = `ref_enum` (so `Type::ref_struct()` and every b6 storage check cover ref enums
  unchanged), `linear_root` / `linear` = `linear`, `copyable` false for linear; generic instances copy both
  flags. Plain enum payload holding `&T` / `ref T` / a ref struct -> E0204 / E0207 with a "declare `ref enum`"
  hint; ref enum payloads skip those rules.
- Borrow engine: `borrow_paths` / `reference_type` / `available` gained enum branches keyed by the {variant,
  field} projection Result already uses, so variant literal loans, by-value match bindings, reassignment,
  destructor loan hold and linear per-arm consumption reuse the struct machinery.
- Fix found on the way: the sparse crosscheck's static defs (`MayDefs::slot_members`) missed the parameter local
  when a write went through a reborrow of a borrowing parameter's referent (field reborrow, `&mut` match payload)
  -> E9000 (debt row: `test_linear_through_parameter`); a write through an unreached pointer (`*c_call() = 0`,
  class -1) read out of range (silent exit 3). Both fixed; `test_static_defs_parameter_reborrow` fails on old code.
- Tests: `test_ref_enum_runs` (Placement / Guard drop / generic `Acquired<B>` over a linear ref struct /
  `Binding<ref T>`, O0 + release, RECHECK + sparse crosscheck), `test_ref_enum_rules` (26 rejects over E0204 /
  E0207 / E0202 / E0205 / E0208 + accepts), `test_ref_enum_error_exit_cleanup` (trace), K20 dropck ref enum row.
  borrow-diff fast: 0 hard, 0 soft. Borrow model seeds (slice 3 check) not added: debt row.

Calls:
- **D-C326** `linear enum` (no `ref`) is accepted too, symmetric with `linear struct`; the aggregate rule still
  makes any enum with a linear payload linear.
- **D-C327** A linear enum with a destructor cannot be consumed yet: match by value on a destructor enum stays
  E0206. Follow-up (debt row): defining-module match-consume that skips the destructor, like D-C324.
- **D-C328** Storage errors for a ref enum reuse the ref struct wording ("a ref struct cannot ...") instead of a
  new message per kind; debt row to name the kind.

## R4-14 Multi-source returned borrows: `from a, b`

### 1. Need
rhift-design.md 4.5 :413-423 (user call U9 / R-G30). Mapped memory must reach the device (flush / invalidate) and
the buffer, so the returned view borrows both:
```c
pub fn DeviceCore.map<B: Backend>(self: &DeviceCore<B>, buf: &mut Buffer): Mapping<B> from self, buf;
var m = core.map(buf);                     // m holds a shared loan on core + an exclusive loan on buf
m.write<Light>(0, n).copy_from(lights);   // device-id check once, in map
```
Today: spec 6 :335 "Initially reject returned borrows requiring several independent input dependencies". `from` takes
one name (src/parser.cpp:2669-2674); `from a, b` -> E0003 on main (probed). One index `Function::borrow_source`
(src/crux.hpp:971). Call site: result loans = the one source arg loans (src/borrowing.cpp:4444, :4480-4499). Body:
every returned loan must root at that param (borrowing.cpp:2438-2456). Values already carry many loans (a ref struct
literal with 2 borrowed fields), so multi-source = a union, not a new analysis. `Mapping` itself is a `ref struct`
(R4b b6, not built); plain `&T` results need nothing else.

### 2. Proposal
- `from a, b[, c ..]` names 1+ borrowed inputs (params; after b7 also field paths like `self.text`). Order free;
  a duplicate or non-borrowed name -> E0204.
- Callee body: every returned loan roots at one listed input, else E0204 naming the list.
- Caller: the result depends on the loans of every listed arg; all stay live while the result is live (one scope,
  same as a ref struct literal). Exclusive inputs stay exclusive.
- A `&mut` in the result needs a listed exclusive input (existing rule checker.cpp:10153, now "any listed").
- Never inferred: 2+ borrowed inputs and no `from` stay E0204 (checker.cpp:10138-10146). No silent union.
- Interface requirement and impl must list the same set (order ignored), else E0413.
```c
fn pick(a: &Item, b: &Item, first: bool): &Item from a, b { if first { return a; } return b; }   // ok
let r = pick(&x, &y, true); y.n = 1; use(r);            // E0202: y is still borrowed by r
fn bad(a: &Item, b: &Item, c: &Item): &Item from a, b { return c; }   // E0204: must borrow from a or b
```

### 3. Options
- A (default, U9 chose it): `from a, b` = union of loans. Smallest step from the one-name `from`.
- B: per-field sources (`from core: self, buf: buf`), each result field tied to one input; frees inputs separately.
  New notation; simplicity review :253 says stop adding borrow notations after A.
- C: do not add; workaround = caller-built literal `Mapping { core: core, buf: buf }` (rhift 4.5 :396-406, after b6).
  Fields must be pub, device-id check moves to every write, every caller repeats the shape.

### 4. Rule 11 + interactions
- a-e: compile-time only, no run-time code, nothing hidden or skipped. f: extends the one `from`. g: parser list +
  index set; the borrow engine already unions loans.
- Conservative by design: all listed loans live as long as the result (split the value when too strict); same limit as
  ref struct (spec 6 :365).
- Generics: inputs fixed once on the generic signature (generics-borrowing.md D123); `ref` params count; substitution
  never adds an input. Linear / ref struct results (FrameImage-like) work unchanged. Tuples (simplicity X22) fall out.
- Text: hover / signature `from a, b` (src/resolution.cpp:137); capability name (src/main.cpp:133). No cache or file
  format change (cache keys hash source).

### 5. Size (slices < 1 h) + seams
1. [S] parser list (parser.cpp:2669); `borrow_from` -> name list, `borrow_source` -> index set (crux.hpp:970-971,
   :847 on Expr); signature checks (checker.cpp:10116-10158), conformance match (:10750-10764), bound method copy
   (:4243), instance copy (src/codegen/instances.cpp:286). Check: accept / reject unit tests.
2. [O] borrow: call-site union over each source (borrowing.cpp:4444, :4480-4499), `verify_return` over the set
   (:2438-2456), sparse + dense paths. Check: borrow model seeds + `borrow_diff` oracle + short borrowdiff fuzz run.
3. [S] LSP hints (src/lsp/features_hints.cpp:229), display, spec 6 :335 sentence replaced, manual, capability.
   Check: lsp test, doc check. Mapping run test lands with b6.

### 6. Tests
- accept: pick of two `&T`; `&` + `&mut` sources -> result holding `&mut`; method `from self, buf`; generic `ref T`;
  requirement + impl with the same set in other order; after b6: Mapping run test O0 / O2.
- reject: return from unlisted input, duplicate, non-borrowed name (E0204); mutate either source while result live
  (E0202); impl set differs from requirement (E0413); `&mut` result with only shared sources (E0204).
- model: borrow_model seeds holding both sources to last use. Old-code proof: accept tests fail on main (E0003).


### R4-14 slice 1
Landed (branch `r4-14-multi-from`): roadmap slices 1 + 2 core (parse, check, call-site union, body verify).
- Parser: `from a[.f..], b, c` -> `Function::borrow_from` (first) + `borrow_from_more` (rest); a field path with
  2+ sources -> E0204 "requires a single source" (slice limit).
- Checker (signature pass): `borrow_sources_more` (shared_ptr index list, also on `Expr` for calls); unknown /
  non-borrowed -> E0204 "must name a borrowed input"; duplicate -> E0204 "more than once"; `&mut` result needs
  any listed exclusive input. Conformance: listed index sets compared order-free (E0413). Bound-method /
  instance / write-call copies carry the list. Display (`resolution.cpp`) prints `from a, b`.
- Borrow (`borrowing.cpp`): call site merges each further listed argument's loans into the returned input
  (certainty off when the union has 2+ loans); `verify_return` + the sparse escape summary (`foreign`) accept
  a root at any listed input (`more_source_root`); message lists `'a', 'b'`.
- fmt: C++ `formatter.cpp` keeps a signature's `from a, b` commas on the head line (`borrow_sources`, guards
  `from:` fields / `let from` / calls); fmt-cx `layout.cx` parses `.f` paths + `, b`. tree-sitter
  `from_clause` takes `.field` + `, source` (parser.c regenerated; Zed pin left to the lead).
- Tests: test_compiler.py `test_multi_source_returned_borrow_runs` (pick, `Core.map(&mut buf)` `&mut` result
  from `&` + `&mut`, interface impl set reordered; O0 + O2), `test_multi_source_returned_borrow_rules` (11 rows,
  E0202 x3 / E0204 x7 / E0413); formatter fixture `borrow_sources`; tree-sitter corpus case.
- Docs: spec 6 :335 sentence replaced; manual ch6 `from a, b` + run example; ch13 E0204 row.

Calls:
- **D-C246** Storage = first source unchanged (`borrow_from` / `borrow_source`) + a `*_more` list, not a full
  index-set rewrite: all one-source paths (b7 field path, fresh loan, LSP hint) untouched. A `&mut` result
  position takes only exclusive listed loans (existing per-kind rule): a shared-only input listed beside it
  is not kept loaned by a plain `&mut T` result (sound: a `&` input cannot reach a `&mut` place); ref struct
  results (Mapping) keep it through their shared fields.

Left (slices 2-3):
- 2: borrow_model seeds + `borrow_diff` oracle case + short borrowdiff fuzz run for the union; generic `ref T`
  source + method `from self, buf` with a ref struct result (after b6 Mapping).
- 3: LSP inlay hint for multi `from` (features_hints.cpp:229 skips explicit `from`, fine) + signature help
  check; capability name `returned_borrow_from` list form (main.cpp:133); field paths in a multi list.

### R4-14 slice 2
Landed (branch `r4-14b-multi-from`): model / oracle / fuzz coverage for the union, ref struct + generic results,
s1 review nit. No surface change (spec / manual untouched).
- Borrow model (`tests/borrow_model`): `Func.ret_from` may be a tuple; a `g` call with `from p, q` returns the
  union of both arguments' locations + loans (a `&mut` result skips a shared argument, D-C246); `check_return`
  allows a root at any listed parameter. Seeds U1-U8 (`seeds.py`, recorded in `RECORDED`): either source written
  / read under the live result (E0202), last use (accept), shared beside `&mut` (accept), local escape (E0204),
  if-join (E0202). Generator: half of callee programs get `from p, q` (D-C247).
- Results: fast tier unchanged (3 imprecise, 0 over-strict), 57/300 union programs; slow tier unsound 0,
  imprecise 51, over_strict 48 -> 50 (seeds 3348 / 18625: `g` now valid exposes existing `f`-body
  over-strictness, same verdict with `g` deleted; per-seed union-vs-single delta script found no union-caused
  change). `borrow_diff --oracle --only seeds,model`: 352 programs, 2166 bodies, hard 0 / soft 0. borrowdiff
  libFuzzer 200000 runs (16 jobs, WSL ext4 copy, U seeds added) clean.
- Ref struct / generic (b6 landed): `Core.map(self: &Core, buf: &mut Buf): Mapping from self, buf` returning
  `ref struct Mapping { core: &Core; buf: &mut Buf; }`, generic `pick<T>(..): &T from a, b`, generic
  `Both<T>` ref struct result all work with no compiler change. test_compiler.py
  `test_multi_source_ref_struct_result_runs` (O0 + O2), `test_multi_source_ref_struct_result_rules` (6 rows,
  E0202 x4 / E0204 x2).
- Fix: `requirement_borrow_sources` falls back only to a borrowed receiver / first borrowed input; a requirement
  with none (`fn mk(): &Item;`) leaves the source unset -> E0902 at the call (was a silent accept).
  `test_requirement_without_borrowed_input_has_no_source` (accepted on the pre-fix build).

Calls:
- **D-C247** Generator union choice comes from a side stream (`random.Random("side:<seed>")`), not the main
  rng: every non-union seed's program stays byte-identical, so baseline drift is attributable to the union only.

Left (slice 3): LSP inlay hint / signature help for multi `from`; capability `returned_borrow_from` list form
(main.cpp:133); field paths in a multi list (`from self.text, buf`, today E0204); requirement `from` name
validation (debt row).

### R4-14 slice 3
Landed (branch `r4-14c-multi-from`): closes R4-14.
- LSP: hover + signature help already print `from a, b` (`display_function`, resolution.cpp); an explicit list gets
  no borrow-source inlay hint (features_hints.cpp skips explicit `from`, as for one source). test_lsp.py
  `test_multi_source_from_hover_signature_and_hints`.
- Capability: `returned_borrow_from_list` added beside `returned_borrow_from` (main.cpp, additive).
- Requirement `from` validation: `requirement_from` (checker.cpp, beside `requirement_type`) checks each name of
  an interface requirement's `from a[, b]` is a distinct borrowed parameter (E0204, module-fn messages).
  `test_requirement_from_names_are_validated` (fails on the slice 2 build: unknown name accepted).
- Field paths in a list stay E0204 "a 'from' field path requires a single source" (D-C248); spec 6 + manual
  ch6 / ch13 state the rule.

Calls:
- **D-C248** `from p.f, q` stays an error (language rule, not a slice limit): per-source field paths need a
  path per listed index through parser, checker, call-site loans (borrowing.cpp b7 path), `verify_return`,
  conformance, instance copies, fmt + tree-sitter; no Rhift use (Mapping takes whole inputs). Revisit on a
  real need.

Left: none for R4-14. Debt: requirement `from p.field` through generic-bound / `&I` calls still conservative
(hardening-debt.md `R4-14 fix` row).

## R4-12 Compile-time field iteration: `fields_of<T>()` (superseded by UA)

**Superseded by UA (`docs/architecture/user-annotations.md`, D-GX.82 / D-GX.84): `const for` + `std::meta::fields<T>()` replaces this data-only `fields_of<T>()` proposal and its `inline for` rejection; checked once via header bounds, unrolled per specialization, and usable in `const fn` and interface default bodies.**

### 1. Need
rhift-design.md 4.6 :509 alternative (a), 7 :973 R4-12, 11 R-G7 :1283. Derive vertex input / binding-group layouts
from a hand-written Crux struct instead of a generated module:
```c
struct Vertex { pub pos: Vec3; pub uv: Vec2; pub color: u32; }
const VERTEX_LAYOUT: VertexLayout = vertex_layout<Vertex>();   // const fn walks Vertex's fields
```
Rhift default (R-G7) needs none of this: the shader tool reads Slang reflection and writes typed Crux modules, plus
the untyped dynamic level. So R4-12 = a proposal; nothing is built until a consumer picks it. Today: spec 13 :904
allows field-name / field-type queries in principle, :919 says "generic reflection/code-generation loops are not
introduced merely because queries exist"; the only queries built are `memory::size_of` / `align_of` /
`offset_of<T>(.path)` (spec 13 "Static assertions and layout queries", src/checker.cpp:1239-1272, D669 / D671).
`const fn` itself does not exist yet (spec 10 :568, ROADMAP L-7 `const fn` v1).

### 2. Proposal (after L-7)
- `std::memory::fields_of<T>(): Slice<FieldInfo>` (explicit import, like `size_of`). T = a sized struct (or a type
  param bound at instantiation). Result = a compile-time constant slice, one entry per field in declaration order.
- `FieldInfo` = plain std struct: `name: StringView`, `offset: usize`, `size: usize`, `align: usize`,
  `kind: FieldKind` (closed enum: integer / float / bool / pointer / array / struct / enum / other),
  `scalar_bits: u32` + `signed: bool` for numbers, `count: usize` for arrays (element info one level down via
  `element: FieldKind` + `element_bits`), `type: TypeId` for struct / enum fields.
- `TypeId` = an opaque compile-time constant, comparable with `==` only (`memory::type_id<Vec3>()`); no runtime
  meaning, not a durable format (spec 13 :921).
- Data, not code (D1040): the loop in `vertex_layout` is an ordinary `for f in fields_of<T>()` over constant data
  inside a `const fn`. A field's type is a value (`FieldInfo`), never a type: no `f.Type` in a type position, no
  per-field instantiation, no unrolled `inline for`. Nested structs: the const fn calls `fields_of` on a type it
  names (`if f.type == type_id<Vec3>()`), it cannot recurse on an unnamed field type.
- Const contexts only (D1041): `fields_of` outside a const fn body / const initializer / associated const (R4-11) /
  array length / `static_assert` -> E0901 "fields_of is compile-time only; use `reflect` for runtime descriptors".
  Nothing is emitted unless the program stores the result in a runtime constant it reads (then rodata, like any
  const array).
- Visibility (D1042): same rule as `offset_of`. Outside the defining module the slice lists the `pub` fields only
  and carries `has_hidden: bool`; `size_of<T>()` stays the whole struct. A layout derivation that needs every byte
  checks `!has_hidden` with `static_assert`.
```c
import std::memory;
const fn vertex_layout<T>(): VertexLayout {
    var out = VertexLayout { stride: memory::size_of<T>(), count: 0, attrs: [VertexAttr.empty(); 16] };
    for f in memory::fields_of<T>() {
        out.attrs[out.count] = VertexAttr { offset: f.offset, format: format_of(f) };   // format_of: const fn
        out.count = out.count + 1;
    }
    return out;
}
let l = memory::fields_of<Vertex>();            // E0901 outside a const context
const BAD: Slice<FieldInfo> = memory::fields_of<&Vertex>();   // E0834: not a struct
```

### 3. Options
- A (default, D1040-D1042): constant descriptor data + ordinary const fn loops. One new query beside `offset_of`;
  meets spec 13 :919 literally (the query adds data, not a code-generation loop).
- B: Zig-style `inline for` / type-valued fields (`f.Type`) -> per-field code generation in generic bodies. Strongest
  (derive serializers, hash), but it is the "generic reflection loop" spec 13 excludes, makes checking depend on
  instantiation and fails rule 11 (f) next to generics. Rejected.
- C: compiler-supported derives (`derive(VertexLayout)` style, spec 13 :921 "after M4"). Closed list, no user code;
  each layout kind = a compiler feature. Worse fit for an engine-specific shape.
- D: keep the default only (shader tool + dynamic level, R-G7). Zero language work; costs a generator step and a
  second source of truth when the struct is hand-written.
- Call D1043: park A behind L-7. Build only when a consumer (Rhift R-G7 option 3, Ptah, std serialization) asks; D
  until then.

### 4. Rule 11 + interactions
- a: no allocation (constant data). b: freestanding (compile-time only). c: result = constant tables a C programmer
  writes by hand (`offsetof` per field). d: cost visible: `const` at the use site. e: evaluated where written. f: one
  way for compile-time field data; runtime data = `reflect` (same `FieldInfo` shape so code ports between them).
  g: one query + one std struct + `TypeId`; the loop machinery is L-7's.
- `reflect` (L-7 pulled forward 2026-11-25): runtime descriptors reuse `FieldInfo`; `fields_of<T>()` on a
  `reflect` type equals its descriptor table read at compile time. The `reflect` design doc owns the struct layout;
  R4-12 must not fork it.
- Generics: `fields_of<T>()` in a generic const fn is evaluated per instantiation (types are concrete there); the
  generic body type-checks once against `Slice<FieldInfo>`, so no instantiation-time errors beyond budget / E0834.
- Borrowed fields: `FieldInfo` holds `StringView` names with static lifetime (RF1.c); `Slice<FieldInfo>` = slice of a
  borrowed-element struct, legal since PF1.b (D1036).
- Caches: the result depends on T's field layout. Inside the module: body hash. Across modules: pub field names /
  types / offsets are already in the interface hash (offset_of, D669); hidden fields change `size` + offsets, so the
  interface hash must cover the struct layout whenever `fields_of` / `offset_of` is used on it (seam check, slice 2).
- Enums / unions / tuples: not in v1 (E0834); enum variants = a separate `variants_of<E>()` later if asked.

### 5. Size (slices < 1 h, after L-7) + seams
1. [S] std: `FieldInfo`, `FieldKind`, `TypeId` in std::memory; checker query beside `offset_of`
   (src/checker.cpp:1239-1272 builtin recognition, :1634 / :11356 constant folding) producing a constant slice.
   Check: accept / reject unit tests, static_assert on offsets.
2. [O] const-eval: slice constant + `for` over it inside the L-7 evaluator (lane C const-eval seam,
   src/checker.cpp ~16255); interface-hash coverage of layout for cross-module use. Check: cross-module cache test
   (hidden field change rebuilds the user).
3. [S] docs: spec 13 query list + D1040-D1042, manual, diagnostic text. Check: doc checks.

### 6. Tests
- accept: `vertex_layout<Vertex>()` offsets / stride equal `offset_of` / `size_of` (static_assert); nested struct by
  `type_id` compare; generic const fn on 2 types; array field `count`; pub-only view from another module with
  `has_hidden`.
- reject: runtime use (E0901); non-struct / reference / pointer T (E0834); `f.type` used as a type (E0003 parse or
  E0102); budget overflow on a huge struct loop -> actionable const-eval diagnostic.
- old-code proof: every accept case fails on main (`fields_of` unknown).

## R4-3 Phantom / unused type parameters (G1 gate)

Need (rhift-design.md 4.7 / 4.8): `Pipeline<Bind, Push, Vert> { key: Key; }`, `Draws<B, G, P, V>`,
`VertexRange<V>` tag GPU objects with their interface at zero cost.

Landed (branch `r4-34`): no compiler change needed; the generic engine already treats a parameter no field uses
as a plain parameter. Pinned by test_compiler.py `test_phantom_type_parameters` (O0 + O2: methods with
receiver-less calls on the phantom (`Bind.slots()`), a `ref struct` result `from self` carrying the phantoms,
signature / hint / explicit args, `size_of` = field size, phantom enum; rejects: distinct instances E0102,
mixed `VertexRange<V>` E0102, no field inference E0102, borrowed arg E0204). Spec 11 bullet "Phantom type
parameters"; manual ch4 `### Phantom type parameters` (doctested).

Calls:
- **D-C318** Phantom parameters get no special rules: allowed silently (no unused-parameter warning; Rust's
  E0392 / `PhantomData` exists for variance, which Crux types do not carry), size from fields only, never
  inferred from fields, and the plain-`T` admission rules stay (borrowed arg needs `<ref T>`, `<linear T>`
  phantom makes the instance linear). Alternative: a `phantom T` marker or exempting phantoms from E0204;
  rejected (rule 11: no new concept for a case the general rule covers).

## R4-4 Destructure-consume of a linear value (G1 gate)

Landed (branch `df-4a`, after DF.4a `linear struct` in the same branch). Spec 9 bullet "Destructuring", grammar
`binding`, manual ch5 `## Destructuring a struct` (doctested).
- Parser (`destructure`): `let T {` / `let a::T {` / `let T<A> {` -> hidden `let $dN = v;` carrying
  `Stmt::Destructure` (written type, fields, names, `..`), then `let a = move $dN.a; ..` (`destructure_part`)
  and an end marker (`Discard` of `$dN`, `destructure_end`); block() splices them in (`spliced`). For-init /
  increment heads refuse it (E0003). Both fmt engines lay it out from tokens (no change).
- Checker (`check_destructure`): struct value, written name (and args when written) match, every field listed
  unless `..`, no unknown / repeated field, `..` hides no linear (E0208) / result (E0301) field, linear or
  destructor struct only in its module (E0208 with consumer hint / E0206). Privacy: the `move $dN.f` bindings
  (E0111).
- Borrow engine: `destructured` symbols may move fields out past a destructor (move_field); the end marker clears
  every pending obligation of `$dN` (root included) and marks it moved.
- Lowering (`destructured_drop`): at the marker, the unmoved fields drop field by field (D110 flags skip the moved
  ones); the struct destructor never runs; the live flag clears so scope end does nothing.
- Tests: `test_destructure_let_runs` (O0 + release: plain, rename, `var`, generic + explicit args, linear,
  consumer destructuring `self`), `test_destructure_let_skips_destructor` (trace), `test_destructure_let_rejections`
  (12 rows + cross-module linear / destructor / private / `..` private ok); RECHECK + sparse crosscheck green.

Calls:
- **D-C323** `..` rest fields drop at the end of the destructuring statement (Rust drops them with the
  temporary too), not at scope end.
- **D-C324** A struct with a destructor may be destructured only in its defining module (E0206 elsewhere):
  destructuring skips the destructor, which only the type's own code may decide (Rust forbids destructuring
  Drop types entirely, E0509). Same rule as linear structs.
- **D-C325** Destructuring is a `let` / `var` statement form only (no nested patterns, no `if let T {..}`, no
  for-init); a field binds a name, never a sub-pattern.

## R4-5 Containers of `ref` values in an arena: `ArenaList<ref T>` (G2 gate, frame graph)

Status: slice 1 done (branch `r4-5`), slice 2 done (branch `r4-5b`, `### 8`); slice 3 designed (`### 9`), not built.

### 1. Problem
Rhift frame graph (rhift-design.md L755-780): `Graph.pass(.., fn(p, r) { draw_scene(p, scene); })` keeps N
borrowing closures (each its own anonymous `ref struct` type) until `execute`. Today: D120 = plain `T` holds no
loans (`ArrayList<&mut FnMut(..)>` = E0204 at the instance); D122 `<ref T>` storage only in ref-struct sites;
SA.12 store plans track only exact `d: &mut T` dests, so `push(self: &mut L<T>, v: T)` on a borrowed `v` =
E0204 "only `T`, `&T` and `&mut T` arguments are tracked" (verified on main 399086bc). Only `own Fn` heap-stores.

### 2. Rule (D1018)
- `std::memory::arena::ArenaList<ref T>` = `ref struct { arena: &Arena; ptr; start; count; room }`. `new(arena: &Arena):
  Self from arena` -> the list holds a shared loan on the arena: reset / move / drop of the arena while the list
  is live = E0202 (existing loan rules), and the list cannot leave the arena's scope (returned-borrow rules).
- `push(self: &mut Self, value: T)` = second entry of the sealed audited list (spec 6, same mechanism as D958
  `Arena.create`: std-only, by path, no user annotation). Call on a list that is a whole caller local (loan path
  = local root, no fields): every loan `value` carries joins the list's value at its root (weak update, SA.12
  rule 2 `store_into_local`). So each stored borrow must outlive every later use of the list; a write to a
  borrowed place while the list is live = E0202.
- Anything else (list behind a parameter's `&mut`, a field of another value, a reborrow `m.push(..)`) = E0204
  with an `ArenaList.push` message (no same-loan store attempt): conservative.
- `pop_front(self: &mut Self): T? from self` moves the oldest element out (push order); the result holds the
  list's loans (existing `from self` rule), so it cannot outlive what the list borrowed.
- Why root, not positions: the list is opaque (fields private to `std.memory.arena`), the caller can reach a stored
  value only through `pop_front`, whose result takes all list loans. Root placement is never projected away by
  a caller field read. A user struct with fields would leak loans through `projection` -> rule stays sealed.
- "Loans join the arena's scope" (ROADMAP wording) = they join the list's, and the list is bounded by the arena;
  a stored loan may be shorter than the arena as long as it outlives the list (sound: the list is the only way
  to reach it). Slots are `T?`, written / read with `copy_nonoverlapping` (no raw read of a borrowed pointee,
  D665); growth takes a 2x block from the arena, the old block stays to the arena.

### 3. Checker / std changes (file map)
- `src/crux.hpp` `StoreInto::whole`; `src/checker.cpp` (after `store_plan`): sealed override for
  `std.memory.arena` `ArenaList.push` (one `Value` source, `whole`); `src/borrowing.cpp` `store_call`: `whole` branch
  (loans re-rooted, local -> `store_into_local`, else E0204).
- `stdlib/std/arena.cx` `ArenaList` (new / len / push / pop_front); `docs/std-index.md` regenerated.
- Spec 6 audited-APIs paragraph; manual ch6 `borrowing::arena_list` (runs, exit 34).

### 4. Tests (`tests/test_compiler.py` `test_arena_list_ref`)
Accept (sparse crosscheck, O0 + frame graph O2 = 42): frame-graph shape (2 passes, closures borrow `scene`,
stored as `&mut FnMut(&mut Pass)`, `pop_front` loop runs them in push order, 34); 12 `&u32` pushes over growth;
plain `u32` list. Refused: stored loan dangles (E0204), popped value outlives its source (E0204), write while
stored (E0202), push through a reborrow (E0204), arena reset with live list (E0202), arena moved under list
(E0202), escape via return of a list holding a local's loan (E0204), push through a parameter (E0204), push into
a field (E0204).

### 5. Calls (lane A, user may overrule)
- **D1018** [L] Sealed by path (second audited entry), not a signature rule. Alt: general rule for opaque generic
  `ref struct` dests (fields not nameable by the caller) = more surface, later if a user container needs it.
- **D1019** Elements left in the list are never dropped (as D959 `Arena.create`); no check that `T` has no
  destructor (leak, safe). Alt: E0102 on a `T` with a destructor, as `create`.
- **D1020** API = `new` / `len` / `push` / `pop_front` (FIFO take, frame-graph execute order); no `&T` indexing:
  `&T from self` with a `ref T` element = E0902 ("returning a reference to a ref struct is not supported yet").
- **D1021** Closures live as caller locals (`var c = fn..; list.push(&mut c)`), not in the arena:
  `Arena.create<T>` is plain `T` (a borrowing closure env = E0204). Rhift's inline `g.pass(.., fn ..)` needs
  slice 3.

### 6. Left (slices)
- Slice 2 (done, `### 8`): push through `&mut self` of a user `ref struct` (`Graph.pass<ref F>(self:
  &mut Graph, name, f: &mut F)` storing into `self.passes`), D1023-D1025.
- Slice 3: `Arena.create<ref T>` (closure envs that borrow, created in the arena: fresh place + carried loans),
  so `g.pass(.., fn ..)` needs no named local; `&T` / `&mut T` element access (lift E0902) + iteration.
  Tried on `r4-5b` (not kept): `create<ref T>` + `SlotPtr<ref T>` + E0902 exemption for the sealed
  create + fresh place permits / parents / `borrowed_carried` = the value's loans. Findings: (1)
  unsound as is: `keep = arena.create(fn .. s ..)` in a block, `s` dead after = accepted (the result
  value holds only the fresh loan; escape needs the value's loans in the result's references, with
  deref provenance that skips them); (2) `**r` of `create(&a)` = E0902 "dereference provenance";
  (3) `g.pass(arena.create(fn ..))` = E0202 vs the graph's shared arena loan; (4) a `&mut F` local
  (closure type) is not callable (`f(&mut p)` E0102: coerce to `&mut FnMut` first); (5) a generic
  body cannot `create(move f)` of a non-Copy type parameter (D959 E0102 "may have a destructor"),
  so `Graph.pass` takes `&mut F` and the caller creates. Needs its own design pass (lane A).

### 7. Slice-1 review calls
- **D1022** `pop_front(self: &mut Self): T? from self` kept: the result holds the list's exclusive
  reborrow, so one popped element is live at a time (second `pop_front` while the first result is
  live = E0202). Enough for a frame graph (`execute` runs one pass, then takes the next). Alt: a
  `T? from self` on a shared `&Self` take (interior state) or a by-value `drain` = later, if a user
  needs two popped elements at once. Tests: `two popped live` E0202; a place stored exclusively
  (`push(&mut c)`) cannot be called (`c(1)`) or have its captured `&mut n` written while the list
  is live (E0202).

### 8. Slice 2: container store through `&mut self` (D1023-D1025)
Problem: `Graph.pass(self: &mut Graph, ..)` storing into `self.passes` = E0204 (list behind a
parameter, D1018), and `fn Bag.put(self: &mut Bag<T>, v: T)` callers = E0204 (SA.12 non-exact shape,
D-C315). Rule = SA.12 signature rule widened, plus the D-C316 callee relaxation scoped to it:
- **Container store (D1023).** A function with a `ref` type parameter `T` (an `Fn`-family bound
  implies `ref`) and a parameter `d: &mut R`, `R` borrow-carrying and not `T` itself: every other
  by-value parameter that mentions `T` (`v: T`, `f: &mut F`, `T?`) is a `whole` source of `d` (no
  position map; `StoreInto::whole`). Signature only, any body (safe or unsafe). `R` must be able
  to hold a value built from `T`: it mentions `T` (`Bag<T>`, `Box<T>`) or has a reference position
  `T`'s sources coerce into (an `&mut FnMut` / `&Fn` view for an `Fn` bound, an interface view for
  another bound; `holds_view` walks fields + instance args, `Graph.passes`). A borrow-carrying `R`
  that cannot (`Tokens{text: &i32}.each<F: FnMut(i32)>`) is no store (fix round 1).
- **Caller (D1024).** `*d` a whole caller local: the source's loans are added at every borrow
  position of `R` (`borrow_paths`), so a later field read / move of a field keeps them (root
  placement would be dropped by `projection`); weak update. The sealed `ArenaList.push` (`opaque`,
  fields private) keeps root placement. Any other dest (field of a local, a reborrow): E0204; a
  plain parameter's referent: same-loan store (D758).
- **Callee relaxation (D1025).** Inside a function whose own plan makes parameter `p` a `whole`
  dest, a `whole` call or a field assignment storing into `*p` directly (no reference field, owner
  or call-origin step in the path) accepts the parameter's own entry loans of a source (moved
  values, `value_loan_parameter`). A reborrow / split of a source (`push(f)` that keeps `f` usable,
  `&mut c` of a callee local) is not covered -> same-loan / E0204. For the opaque list, a loan the
  list already holds at any position is also accepted.
- Why sound: the callee can put into `*p` only what its plan names (checked bodies) or the caller
  assumes it did anyway (unsafe bodies, every position); the caller places those loans everywhere
  in its local, which then must not outlive them.
- Seams: `checker.cpp` `store_plan` (`container`), sealed push sets `opaque`; `borrowing.cpp`
  `whole_store_call`, `direct_parameter`, `relaxed_store`, `same_loan_store` relaxed branch.
- Tests `test_container_store`: accept (O0 + frame O2 = 42, sparse crosscheck) frame graph `Graph`
  (`pass(name, &mut c)` x2 + `execute`; also with `Graph` in its own module `graph`, plus a
  dangling-scene E0204 there), `Bag.put` then move out a field, `Box.set` field assign.
  Refused: captured write while stored (E0202), callee keeps an alias (`push(f)` then `f(..)`,
  E0204), callee local stored (E0204), stored loan dangles, field moved out dangles, escape via
  return, field store dangles (E0204), reset with live loans (E0202), plain param (E0204), through
  shared `&Self` (E0104). Old compiler: all three accepts E0204.
- **Calls:** D1023 [L] implicit by signature (no `stores` clause), as SA.12; alt: an explicit
  `stores v into self` clause = new syntax. D1024 every-position placement (imprecise: a later
  read of any field holds every stored loan). D1025 only entry loans (no splits / reborrows);
  a fn ref of a container-store fn carries no plan -> refused E0902 (`function_pointer_of`, fix
  round 1: D-C369 fn refs with type args landed on main); interface dispatch stays a debt row.

### 9. Slice 3 design: arena-created borrowing values (D1031-D1034, lane A)
Status: built (r4-5c, slices 3a-3d; implementation notes at the end of this section).
- **Root cause of findings (1) + (2).** A reference value has one kind of reference: the loans its
  `*r` reaches. A `&mut T` result whose referent T carries loans (`create(fn .. s ..)`) has no place
  for T's loans: they ride only as permits / parents of the fresh loan, which keeps nothing live
  (finding 1: `s` may die while `keep` lives) and `*r` reads an untracked arena path (finding 2: E0902).
- **D1031 carried position.** A reference value's `Reference.at` gains a reserved first element
  `carried_loans` (the D745 marker, reused): `at = {}` = the pointer's own loan (what `*r` names),
  `at = {carried_loans, p..}` = a loan the referent carries at its position `p`. Rules: Dereference
  place paths take only `at = {}` references; the value read of `*r` (and a `&*r` reborrow) is the
  carried set with the marker stripped (then the ordinary `projection`); liveness, scope-end, escape
  (verify_return) and store checks see carried references like any other (they are references of the
  value), so a dead `s` under a live `keep` = E0204 / E0202 by the existing rules. A `&t` of a ref
  struct local (D745 `borrowed_carried`) keeps its side table; the marker is only for values whose
  referent is not a tracked place (fresh arena places, sealed results).
- **D1032 `Arena.create<ref T>`.** The sealed create (D838) accepts a `ref` T: the fresh loan as
  today plus every loan of the moved `value` at `{carried_loans, at..}`. `T` must still have no
  destructor (D959). Generic bodies keep E0102 on a non-Copy parameter (finding 5): callers create.
- **D1033 fresh places do not conflict.** A fresh arena place is new memory: its exclusive output loan
  is checked against loans on the fresh path only, not against a shared loan another value holds on
  the arena (finding 3: `g.pass(arena.create(fn ..))` with `g` holding `&Arena`). Reset / move of the
  arena still conflicts with every live loan below it.
- **D1034 element access (D1020 lift).** `ArenaList.get(self: &Self, i: usize): &T? from self` and
  `iter` (shared): the result's `at = {}` loan is the list's shared reborrow, its carried set is the
  list's stored loans (root placement, D1018) -> a stored closure runs through `&mut FnMut` views only
  while the list (and so every captured loan) is live. `&mut T` access stays `pop_front` (D1022).
- **Calls through `&mut F` (finding 4).** `f(&mut p)` on `f: &mut F` of a closure type auto-derefs
  like `&mut FnMut` (checker call path), no coercion needed.
- **Slices.** 3a D1031 + D1032 (RED on old: finding-1 block escape accepted; `**r` E0902 -> accept);
  3b D1033 + finding 4; 3c D1034 `get` / `iter`; 3d frame-graph test (`Graph.pass(.., arena.create(fn
  ..))` x2, `execute` via `iter`, O0 + O2, sparse crosscheck) + manual ch6 + tick R4-5.
- **Seams.** `borrowing.cpp` Dereference (`place_paths`, value read), Call fresh-loan branch
  (~`fresh_origin`), `borrow()` conflict scan (fresh flag), verify_return / projection untouched;
  `checker.cpp` sealed create (D959 check), call through `&mut` closure; `stdlib/std/memory/arena.cx`
  `ArenaList.get` / `iter`.
- **Tests (`test_arena_create_ref`).** Accept: closure env in the arena called via `&mut FnMut`;
  `**r` of `create(&a)`; frame graph. Refused: finding-1 block escape (E0204), write to a captured
  place while the arena value is live (E0202), arena reset while live (E0202), returned create result
  holding a local's loan (E0204), `get` result outliving the list (E0204).
- **Implementation notes (r4-5c, 3a-3d).** Built as designed, with these changes:
  - 3a: `fresh_carried` = the moved value's references; placed at `{result at, carried_loans,
    value at..}`. `place_paths` records `deref_carried` (place, carried set) for the value read and
    `&*r` / `&mut *r` reborrows (`recorded_carried`); the reborrow keeps the carried set at
    `{carried_loans, ..}`. The E0902 "reference to a ref struct" result rule is waived for the sealed
    carriers. New E0901: a closure type as a type argument (`let f: &mut FnMut = arena.create(fn ..)`
    inferred `T = FnMut`, E9000 in lowering) -> bind the result first, then convert it.
  - 3b: `overlaps` returns false at the first differing field when either side is a fresh origin
    (D1033). `r(x)` on `&mut C` / `&C` of a closure struct derefs like an owned closure.
  - 3c: `get` is sealed (`carried_view`, the D838 audit list): its carried set comes from the
    receiver borrow's D745 record (the list local may already be pruned), else
    `carried_references`; every-position placement over the element's borrow positions (the list is
    opaque, as D1024). The mutable-result rule is waived (the view is shared; inner `&mut` loans
    are carried). Stored closures are `&Fn` views (a `&mut FnMut` cannot be called through `&`).
  - 3d: `test_arena_frame_graph`: the graph in `render::graph`, `g.pass(&*arena.create(fn ..))` x2
    (a generic `&F` parameter takes no `&mut` -> `&` coercion), `execute` loops `get(i)` / `len()`,
    two frames, O0 + O2, sparse crosscheck; refused: pass dangles (E0204), captured write (E0202),
    reset before execute (E0202).
  - **Calls:** D1035 [L] `iter` deferred: an iterator value would hold only the list's shared loan,
    not its stored loans (needs D1031 carried sets on a by-value ref struct result); `execute` uses
    `get(i)` + `len()`. Debt rows: `iter`, flattened `get` placement, reborrow-root certainty.

## PF1.b Arrays and slices of borrowed elements (Ptah P-009, lane A)

Status: built (branch `pf1-b`, one commit).
- **Problem.** `Slice<StringView>` params and `StringView[N]` literals (Ptah `src/input/router.cx`
  context stacks) were E0901 "arrays of borrowed elements" (`checker.cpp` resolve_type): the borrow
  checker had no loan positions for an array (`borrow_paths` threw on it). Workaround = owned
  `ArrayList<String>` copies.
- **D1036 transparent array level.** A fixed array `T[N]` has no loan position of its own: every
  element's loans sit at the element's positions (`borrow_paths`, `reference_type`, `type_at`,
  `available` skip the array level). The array's region = the join of its elements' (same idea as
  R4-5 D1018 root placement, without a marker: the index is unknown, so any element may hold any
  of them). Array literal = `unite` of the element values; `[v; n]` = v's value.
- **Element reads.** An `a[i]` place path is the array's path (unchanged), so a borrowed element
  read goes through the Member / Dereference place branch: a local's `projection`, or the carried
  loans of a `&R` / `Slice<R>` referent (D745 `carried_references`, the R4-5 carried machinery).
  `&a` / `a[i..j]` of an array local record the array's loans as the reference's carried set
  (D745 `borrowed_carried`, already keyed on `contains_borrow`), so `first(&a)` / `xs[0]` results
  live no longer than the array's sources. Non-place bases (`f()[0]`): the base value's loans.
- **D1037 element writes = weak update.** `a[i] = v` on a local adds v's loans to the array's
  (old ones stay: other elements), and drops the variant facts below it (optional elements). A
  store through a reference (`SliceMut<StringView>`, `*(&mut a[i]) = v`) is the existing indexed
  same-loan store refusal (E0204): conservative. `memory::replace(&mut a[i], v)` = SA.12 store
  into the local (weak), accepted.
- **D1038 index before base.** `borrow_cfg` visits a borrowed element read's index first, then
  the base, so the base local stays live until the engine reads its loans after the index ran.
  Without it the lift accepted `let b = a[0]; keep = b;` past the source (RED on the naive lift).
- **Kept refused.** `(&R)[N]` of a ref struct `R` (a reference to a ref struct below the top level,
  E0902, spec 6); writes through a shared slice (E0104).
- **Tests.** `test_borrowed_element_arrays`: accepts (O0, sparse crosscheck + RECHECK; Ptah shape
  also O2) slice param, owned views + weak store, loop stores, `(&i32)[2]`, nested, ref struct
  field, `(StringView?)[2]`, returned array, by-value array, `memory::replace`. Refused (dense +
  sparse): element / slice result / subslice / field element / element reference escapes,
  shorter-lived store, loop store, replace dangles, returned local views (E0204), shared slice
  write (E0104), `SliceMut` store (E0204), source write / reference element write while live
  (E0202). Old compiler: every case E0901.
- **Calls:** D1036 [L] transparent join (imprecise: a read of `a[0]` holds every element's loans;
  per-index regions would need constant-index tracking). D1037 stores through `SliceMut` /
  `&mut a[i]` stay E0204 (debt row). D1038 cfg order only for borrowed element types.
  D1039 generic `T[N]` with a `ref T` (spec 6 said E0901) is admitted by the same rule (the
  instance re-check covers it); spec 6 + manual ch4 updated.

## RF1 Rhift G1 friction (lane A)

Rows of ROADMAP `RF1` (frictions in the Rhift repo friction log, docs/crux-friction.md there). One subsection per row.

### RF1.a F-004 struct field defaults
- Spec section 9 (field defaults): `name: T = const_expr;`; the parser adds a hidden module constant
  `$default$S$f` (not `pub`; `$` keeps it out of user names, LSP symbols / completion skip it) checked
  by the ordinary constant pass in the struct's module. An initializer (body or static) missing a
  defaulted field appends a Name of that constant (`field_default`, checker.cpp).
- **Calls:** D1026 [L] `..` in a literal is optional (marks omitted defaults, `{ width: 1280, .. }`);
  plain omission stays valid (D-C200 example `draw(&s, { scale: 2.0 })`); alt: `..` required to omit.

### RF1.d F-011 generic transmute
- `transmute<U>(v)` / `bitcast<U>(v)` with a side naming a type parameter: the checker defers the size
  check; the generic clone pass (`finish_clone`, codegen/instances.cpp) calls `byte_cast_instance_error`
  per instance (E0831 sizes, E0832 non-Plain bitcast). Supersedes D674 (generic side = E0831).
- **Calls:** D1027 [S] per-instance error at build only (`crux check` does not instantiate), as D665 /
  D667 raw-read instance checks; alt: require a `size_of` bound on F.

### RF1.j F-013 / F-015 / F-016 / F-017 checker nits
- F-013: `validate_qualification` (runs from `hint` and `expression`) rewrites a Call `E.v.m(..)` /
  `q::E.v.m(..)` into a MethodCall on the Name `E.v` when `E.v` is a payload-less active variant of a
  non-generic enum or a `c enum` member and no fn has that name (`payloadless_variant_receiver`);
  `module_segments` moves to the receiver (also for `vk::Bits.B.raw()` / constant receivers). `|` on
  `c enum` already worked; regression only.
- F-015: `err(_)` already worked on main for every tried form (enum / struct / wrapping error, `void`
  ok, generic, test block, `if let`); regression only. Block-arm values + expression `unsafe` rejected
  (explicit-return rule).
- F-016: `Slice<T>.from_raw_parts(..)` (type args written on the type, lane C's D-C369 scan) is a raw
  view whose T must equal the pointer's element (E0102 otherwise); the type arg is then dropped.
- F-017: `&(*p).f` / `&(*self.ptr).f` (a receiver auto-borrow) with a raw pointer place `p` borrows the
  pointer place once (borrowing.cpp `raw_deref_pointer`, before any other read). Old code read the
  place twice; the second read of `self` came after its last use (references pruned) -> E0902.
- **Calls:** D1028 [S] an unanchored view of a pointer-method chain (`p.cast<u8>()`, `p.add(n)`) borrows
  the chain's root place `p` (a local / parameter or a field path of one; `raw_view_pointer_root`) as if
  bound to a local first; a chain with no root place stays E0902 (D574); alt: keep E0902.

### RF1.c F-007 static-lifetime borrows
- Static view constants: `constant()` (checker) accepts a constant whose initializer is one text /
  bytes literal (`static_view_literal`, crux.hpp) of exactly the constant's type; no global is
  emitted (lowering `declare_constants` skips it); every use (scope Binding `view`, qualified /
  item import, field default) becomes the literal (`view_constant_use`): a static-text loan in the
  borrow checker, the per-module text global in lowering. The interface hash takes the bytes' FNV
  pair + size. `q::C.m(..)` on a qualified constant now splits like `C.m(..)` (validate_qualification).
- Results: `static_text_result` (D776) also admits a shared reference whose referent holds no loans
  (`Slice<u8>`, `&T`, optional / Result of one); verify_return still admits only static-text loans.
  A call with a borrowed result and no borrow source carries a shared static-text loan (borrowing.cpp
  Call), so a bound `Slice<u8>` result is live; requirement `fn mk(): &Item;` follows (every impl body
  is static-only), superseding its old E0902.
- **Calls:** D1029 [S] "static" = text literals, `@build::embed` / `embed_text` bytes, c / w literals and
  constants of them; `static` items stay out (interior-mutable, a `&G` result of a no-input fn stays
  E0204); alt: admit shared borrows of `static` items too. `&mut` results with no input stay E0204.

### RF1.b F-005 module-level target conditions
- Parser: `target_annotations()` before `module` -> `Module::target_conditions` (other `@` = E0801).
  select_target: false -> the module becomes an empty `inactive` Module (name, doc, conditions kept;
  whole source an inactive span; no imports opened, no embeds read). Formatter breaks after the
  conditions; module doc comments attach across them.
- `crux test` keeps loading every root-package module (L3, unimported modules' tests run); a gated-off
  one is empty, so nothing of it is checked. No reachability filter: it would drop L3 tests.
- **Calls:** D1030 [S] whole-module gating = empty module, not a missing one: an active import of it
  loads fine and only names used through it fail (E0100); alt: E0112-style error at the import.

## RF2.d.6 Rhift adoption round 2 (lane C, `rf2e2`)

### F-044 linear values in locks and slot tables
- `Mutex<linear T>`, `InteriorMut<linear T>`, `AtomicShared<linear T>` (+ `AtomicBlock` /
  `AtomicWeak`): an instance over a linear T is linear (D869); `Mutex.into_inner`,
  `AtomicShared.into_inner(self): T?` (last strong reference gets the value, others `null`, as
  Rust `Arc::into_inner`) and `AtomicWeak.release(self)` end them. `forget` refuses a linear T,
  so `into_inner` husks end in a never-dropped `Uninit` slot (as `JoinHandle.join`).
- **Calls:** D1092 [S] a struct with a `drop fn` is not linear through an optional field holding
  a linear value (`CmdSlot { cmd: Cmd? }`): the drop fn can end it (`memory::replace(&mut
  self.cmd, null)`); the drop glue checks each such field after the drop fn and stops with
  `P0009: linear field 'CmdSlot.cmd' still set after its drop fn` (at the drop fn). Non-optional
  linear fields keep the struct linear (`&mut self` cannot consume them). Such a struct (and any
  type holding one) sets `TypeTraits::released_linear`, which `memory::forget` and a safe
  `Uninit.write` refuse (E0102 / E0830) like a linear value: only drop glue ends the field.
  Alt: static proof that
  the drop fn empties every field (flow analysis over `&mut self`), or a `linear` slot primitive.
- **Calls:** D1093 [S] a `ref struct` / `ref enum` declared `<linear T>` is not made linear by its
  argument alone (it borrows, D869 is an ownership claim): `MutexGuard<T>` over a linear T is a
  plain guard; a by-value linear field still makes it linear.

### F-043 panic gate in project builds
- Calls D1094-D1096 in `docs/architecture/library-output.md` Decisions (gate drops P0008,
  source-spelled names in project builds, `crux check --release`, masked-cast fold).

### Quirks
- **Calls:** D1097 [S] the `///` invariant above `impl unsafe Share` / `Transfer` may sit above a
  declaration's `@` annotations or between them and its head (`@layout::align(8)` / `/// ..` /
  `struct X impl unsafe Share`); a blank or plain-comment line still breaks it (E0863).
- **Calls:** D1098 [S] const fn v1 runs enum values: `Enum.v`, `.v { f: x }` payloads, enum params,
  results and fields, `match` (statement + expression; enum and integer arms, payload bindings,
  guards). A const item of enum type (or struct / array holding one) folds from a const fn result.
  Enum `==` still needs `ops::Eq` (no auto-derive); a whole-value wildcard binding is refused.
- **Calls:** D1099 [S] `static_assert` folds reads of composite constants (`P.x == 1`,
  `ARR[1] == 6`) through the interpreter; an unfoldable condition stays E0835. Only a condition
  that reads a literal aggregate's field / element runs the interpreter (`096c4767`).
- **Calls:** D1101 [I] an instance requested with no use site (a generic body spelling its own
  `Uninit<InteriorMut<T>>`) belongs to the unit being visited, not the root: the F-044 husks
  had made every LSP root recheck fall back to full ("shape", lsp-1 focused probe) (`f8a1b1e1`).
- **Calls:** D1100 [S] `if let _ = opt` stays an error: spec 7 / D-C221 desugar it to
  `match opt { _ => A, _ => B }`, which matches always, so accepting it would hide a presence bug.
  E0102 now says so and names `if (value != null)` / `if let x = value`. Alt: presence test (no
  binding), rejected: contradicts the `_` catch-all meaning.

## RF2.d.7 Rhift adoption round 3 (`fric-assoc`)

### F-048 bounded generic alias over a struct with a projection field
- Module aliases resolve in `Phases::signatures()` right after template bounds (was the end of
  `constants()`), so `type PassFn<B: I> = &Fn(&mut Pass<B>);` sees `Pass`'s `B: I` and its
  `raw: B.Item` projects. An alias target naming an unbounded `struct Pass<B>` with `B.Item` stays
  E0100.

### F-047 arrays and slices of associated types in interface requirements
- `Slice<Self.Item>`, `SliceMut<Self.Item>`, `Self.Item[N]`: checked against the impl (element +
  length, `N` folded once in the interface's unit) and called through a bound.
- **Calls:** D1102 [S] an array / slice whose element spells a bare `Self` (`Slice<Self>`,
  `Self[2]`) stays E0901 (unsupported): parity with the Crux frontend (`declare.cx`
  `requirement_type`, pinned by test_frontend_cx). Carry: the Crux frontend still refuses every
  Self-mentioning array (incl. `Slice<Self.Item>`); lift it with P3.4b (no corpus file uses one,
  frontend_diff 0).

### F-049 marker bounds on associated types
- `type Device: Copy + Share + Transfer;` (and `Plain`): the projection `B.Device` carries the
  markers (copy reads of `self.raw`, `B.Device` meets `T: Copy + Share + Transfer`); unbounded
  `type Device;` keeps moving (E0205 on a field read).
- **Calls:** D1103 [S] every binding meets the markers, E0414 "associated type 'Device' of Backend
  is `X`, which is not Copy (its bound in the interface): <failing part>". A concrete binding is
  checked at the start of bodies (traits are final then: a `drop fn` clears Copy in the traits
  phase); a generic one (`type W.Device = T;`) per instance that uses it (D1014 clone pass).
  `type Dev: Linear;` stays E0102 (linear admission is a prefix, D-C216). Carry: a struct instance used only by value in
  concrete code (`C<W<Owned>>` literal, no generic method / drop fn instantiated) is not checked,
  as for interface bounds (D1014); no generic code relies on the marker there, so it stays sound.

### Veyl: non-capturing literal over a type param
- `fn(p: &mut Pass<B>) {..}` in `fn run<B: I>()` (generic over the fn's params, D755) named
  no instance, so as a value it was E0901. It now takes the fn's own params as instance args
  (`$closure<N><B..>`, D-C369 path): `&Fn`, `fn(..)` pointer, field. A literal over a
  `const N` param keeps the E0901. Crux frontend: no change (no corpus closure hits it).