# User annotations + compile-time field iteration (UA)

Spec: section 13 (`## 13. Reflection, compile-time work, and inlining`, `### Built-in annotations`, `### Future design:
namespaced annotations`), rule 11 (spec line 25). Prior art in repo: layout-control.md `### Built-in annotation
framework`, rhift-language-needs.md `## L-7`, r4-rhift-spec-notes.md `## R4-12` (D1040-D1043, superseded here).

## Problem
Vortex net = packet serializers per struct; hand-written per-struct code = drift, bugs, no versioning. Same need:
save files, config / JSON, editor inspectors, ECS component registration. Today:
- user `@ns::X` = E0901 at src/parser.cpp:1369-1372; built-in namespaces fixed at src/annotations.cpp:8-9.
- spec 13 line 969: target conditions "do not enable general user-defined annotations, reflection or adapter
  generation"; line 919: no generic reflection / code-generation loops "merely because queries exist".
- `reflect struct` = runtime descriptor text, pub fields, scalar get / set (stdlib/std/reflect.cx) -> runtime kind
  check + offset writes, not straight-line code; no per-field metadata.
- R4-12 `fields_of<T>()` = const data slice only, rejected `inline for` (option B) as instantiation-dependent checking.
  Data-only loop + switch on `FieldKind` != hand-written (O0 loop + switch; nested structs need type erasure) -> fails
  need 3.
- `const` statement start = E0901 at src/parser.cpp:3136-3141; lowering never folds a constant `if`
  (src/lowering/statements.cpp:545-549).

## Approach
Three pieces, each plain:
1. **Annotation = ordinary struct** marked `@meta::annotation(targets)`; attached value = struct initializer, const
   evaluated in attaching module (const_eval Machine, 1M-step budget). Typed, order-free, queried by type.
2. **`const for`** over `meta::fields<T>()`: body checked ONCE, field type = fresh type param `F` with the header's
   bounds; per instance the compiler emits one body copy per field, `F` := field type, handle data constant.
   Same check-once rule as generics (spec section 10 bounds), so no Zig-style lazy checking.
3. **Derivation = interface default body** (L7, core-ergonomics.md D648) that runs `const for` over `Self`; the
   explicit request = the conformance `struct X impl net::Encode`. No macros, no token rewriting, no hidden members.

Compared:
- Rust derive: token-level proc macros, separate crate builds, syn parse cost, opaque errors -> fails "no macros" +
  compile speed.
- C# attributes + runtime reflection: runtime metadata, string lookups, allocation -> fails (a), (d).
- C# source generators: see build-tool fallback below.
- Zig `inline for` + `@typeInfo` + `@field`: right unroll, but lazy per-instance checking + untyped decl metadata. We
  take the unroll and add check-once bounds plus typed annotations.
- Jai `#insert` + string notes: token metaprogramming, untyped -> fails (f), (g).
- Odin tags: untyped strings + runtime `type_info`.
- Swift Codable: closed compiler-derived list, no engine-specific quantization.

**Rule 11 filter, applied:**
- (a) no allocation: values are consts, names are static rodata.
- (b) compile-time only; std::meta = core layer, no runtime.
- (c) expansion = the per-field calls a C programmer writes (IR-equality gate, step 3).
- (d) `const for` at the use site says "one copy per field"; values are visible where they attach.
- (e) copies run in field order; a folded `if` drops only a branch whose condition is false in that copy.
- (f) one compile-time field iteration (`const for`; R4-12 data slice folded in), one runtime form (`reflect`), one
  metadata form, one derivation request.
- (g) 5 consumers; reuses const_eval, Instantiator, registry, interface text.

**Build-tool fallback (reflect JSON -> generated .cx): rejected** for Crux-sourced types:
- second source of truth;
- regen step in the incremental graph (struct edit -> regen -> reparse);
- stale outputs;
- LSP blind until the tool runs;
- private-field rules differ.

**Kept** only for external schemas (protobuf / flatbuffers -> .cx), as ordinary tools like bind-c / `[c-import]`
(R6a.9e); no language support needed.

## Syntax (spec-facing, exact)
```
annotation_decl := "@meta::annotation" "(" target { "," target } ")" struct_decl
target          := "\"struct\"" | "\"enum\"" | "\"field\"" | "\"variant\"" | "\"fn\""
annotation_use  := "@" module_path "::" TypeName [ "{" field_init { "," field_init } [ "," ".." ] "}" ]
const_for       := "const" "for" [ "<" Name [ ":" bound { "+" bound } ] ">" ]
                   "(" name "in" meta_path "::" ( "fields" | "variants" ) "<" type ">" "(" ")" ")" block
```
```c
// module vortex::net
import std::meta;
@meta::annotation("field") pub struct Bits { pub bits: u8; }
@meta::annotation("field") pub struct Quant { pub bits: u8; pub min: f32; pub max: f32; }
@meta::annotation("field") pub struct Skip {}
@meta::annotation("field", "struct") pub struct Since { pub version: u16; }

pub fn write<T: meta::Record>(w: &mut BitWriter, v: &T, version: u16) {
    const for <F: Encode>(f in meta::fields<T>()) {
        if (f.has<Skip>()) { continue; }
        if let s = f.annotation<Since>() { if (version < s.version) { continue; } }
        if let q = f.annotation<Quant>() {
            if let x = f.get_if<f32>(v) { w.quantized(*x, q.bits, q.min, q.max); continue; }
        }
        if let b = f.annotation<Bits>() {
            if let x = f.get_if<u32>(v) { w.bits(*x, b.bits); continue; }
        }
        f.get(v).encode(w);
    }
}
// game module
import vortex::net;
pub struct PlayerState impl net::Encode {        // derivation request (step 4); write<T> needs none
    pub id: u32;
    @net::Bits { bits: 5 } pub team: u32;
    @net::Quant { bits: 12, min: -512.0, max: 512.0 } pub x: f32;
    @net::Skip pub cached_path: u32;
    @net::Since { version: 3 } pub stamina: u16;
}
```

## Semantics
- Declaration: any non-generic struct with `@meta::annotation(..)`.
  - Field types must be Copy and const-representable: bool, integers, floats, char, StringView literal,
    payload-free enum, sized arrays, nested such structs.
  - Otherwise E0807; a generic struct = E0901.
  - Field defaults allowed: `@net::Skip` = all defaults.
- Use: `@` + module path / alias + struct name.
  - Resolved by ordinary imports + visibility (E0110 / E0111).
  - A reserved namespace (`target build link codegen layout runtime meta`) always means the built-in. An alias
    spelled like one = E0801 + note "alias the import".
  - A single-segment `@Name` = E0801.
- Checks:
  - unknown / non-annotation struct / wrong target = E0801;
  - initializer type error or non-const = E0802;
  - repeat on one site = E0803.
  - No diagnostic for "never queried": metadata is allowed to be unused.
- `meta::Record`: compiler marker. A struct / c struct qualifies; c union, opaque, distinct and enums do not (E0102,
  like `Copy`).
- `meta::fields<T>()` needs `T: meta::Record`. It is valid only as a `const for` iterable (else E0805). It lists the
  fields visible where the `const for` is written: pub fields, plus fields the defining module registers (step 6).
  `meta::has_hidden<T>(): bool` is a constant.
- Handle `f: meta::Field<T, F>`:
  - constants: `f.name(): StringView`, `f.index(): usize`, `f.offset(): usize`, `f.annotation<A>(): A?`,
    `f.has<A>(): bool`, `f.is<X>(): bool`;
  - places: `f.get(v: &T): &F`, `f.get_mut(v: &mut T): &mut F`, `f.get_if<X>(v: &T): &X?` (+ `get_mut_if`).
  - Place calls lower to the field GEP. In the check-once body a loan covers all of `v` (per-field precision later).
- Bound failure: a field type that misses a header bound = E0806, naming the field, `T` and the loop.
  - Checked eagerly at the call when `T` is concrete in the checker (editor squiggle).
  - Otherwise checked in the instance clone with the instantiation chain (D1074 precedent).
- `break` / `continue` act on the whole loop / the next copy; labels work as on `for`. Nested `const for` over
  `meta::fields<F>()` needs `F: meta::Record` in the header.
- Folding: an `if` / `if let` whose condition is constant in the instance (handle queries, consts) lowers only the
  taken arm at every opt level. Both arms are always checked.
- Cache / early cutoff:
  - `interface_text` prints each user annotation as ` @@<defining module>.<Struct>=<canonical value>`. Values use
    the `constant_value_text` form, texts length-prefixed as in checker.cpp:23612.
  - Printed at the struct (23660), field (23675, all fields, as directives now), variant (23627-23632) and pub fn
    (23818) sites.
  - The dotted name makes `interface_surface_hash` fold the annotation's defining unit (checker.cpp:24040 rule).
  - `@meta::annotation(..)` rides the existing `directives` lambda (23606).
  - `layout_text` (src/build_cache.cpp:119-132) prints the same, for struct, field, enum and variant. So the instance
    CGU of `write<PlayerState>` rekeys when an annotation value changes.

## File map
- src/annotations.{hpp,cpp}: `Target::Enum` / `Variant` bits (hpp:15-33), namespace `meta` (cpp:8-9), rows
  `meta::annotation` (new `Argument::TargetList`, texts as FeatureList) and `meta::fields` (step 6).
- src/crux.hpp:
  - `UserAnnotation { path, Expr init, Span }` next to BuiltinAnnotation (345);
  - vectors on Function (1381), Field (1618), Structure (1674), Variant (1724), Enumeration (1790);
  - `Stmt::ConstFor` near 1259.
- src/parser.cpp: user path + optional initializer at 1369; stack hand-off via `attach_builtins` (1269) /
  `field_builtins` (1346); `const for` at 3136-3141, reusing `range_for` (3084).
- src/checker.cpp:
  - resolve + validate pass after signatures;
  - sealed-by-path meta queries beside `memory::size_of` recognition (1274-1284; `reflect_query` pattern,
    crux.hpp:1426);
  - `const for` check next to range-for (16526);
  - interface_text sites above; tags `crux-deep-14` (24027), `crux-iface-4` (24164).
- src/const_eval.{hpp,cpp}: initializer values (Value -> constant tree, PF1.c path); `const for` in Machine (step 6).
- src/codegen/instances.cpp: Instantiator (190) clones the body per field (`clone` 673 / 1038). The size asserts at
  26-31 trip on new fields: update them.
- src/lowering/statements.cpp:525-549: constant-condition fold.
- src/build_cache.cpp: layout_text 119-132; `crux-cgu-7` (293).
- src/summary.hpp: `summary_plain_function` excludes a fn holding `const for`.
- stdlib/std/meta.cx (new): Record, Field, Variant, has_hidden.
- examples/net_codec/ (new): BitWriter / Reader, Encode, Bits / Quant / Skip / Delta / Since.
- src/resolution.cpp, src/lsp/features_{completion,navigation,hints,rename}.cpp, src/formatter.cpp,
  editors/tree-sitter-crux.
- tests/test_compiler.py, tests/fuzz (incremental overlay), scripts/ir_snapshot.py corpus.
- docs: spec 13, manual chapter, diagnostic index.

## Steps (P-slice = 1-3 -> Vortex net-usable; lead adds a ROADMAP `### Vortex go` row)
1. [x] Declarations + attachment + validation + cache surfaces + go-to-def / hover on `@m::X` (`a6145a00`).
   - Check: test_compiler accept / reject rows E0801-E0803 / E0807.
   - Check: rekey tests: an annotation value edit rekeys an importer and the instance CGU; a private-field
     annotation edit rekeys the CGU.
   - Check: fail-on-old for both rekey tests.
   - Format bumps: iface-5, deep-15, cgu-8. **Security review here**: injective cache spelling, length-prefixed
     texts, the const budget bounds value size.
2. [x] std::meta + `const for` (generic + concrete bodies) + E0805 / E0806 + constant-`if` fold (`d0410040`).
   - Check: unit rows (check-once errors without an instance, E0806 eager + chain), ctest runtime twins, recheck mode
     `CRUX_INTERNAL_RECHECK_INSTANCES=1` green.
3. [x] Codegen gate + examples/net_codec (`a955c761`).
   - Check: harness pairs `write<PlayerState>` vs the hand-written twin. O2 IR equal after name normalization, plus
     `llvm-objdump -d` equal modulo symbols. O0: no back-edge, switch or table load, same call list with same
     constant args.
   - Check: corpus added to G5 ir-snapshot; round trip + 10k seeded decode fuzz (bounds, NaN, out-of-range quant).
4. [x] Derivation: L7 default bodies (build the D648 minimal slice if L7 is not landed) (`a6e4f3ca`). Default body with `const for`
   over `Self`, instantiated per conformance; E0806 / Record errors land at `impl net::Encode`.
   - Check: nested-struct round trip with zero per-struct code; error-at-conformance row.
5. [x] Enums: `meta::variants<E>()` (`592d8824`); `v: meta::Variant<E>` (`name()`, `tag()`, `annotation<A>()`, `is(&e)`, nested
   `const for` over `v.fields()` with `f.get_in(&e): &F?`); variant annotations.
   - Check: tagged-packet dispatch round trip; IR gate row.
6. [x] Rest of the surface (`f613f48a`):
   - `const for` in const fn (Machine unrolls; R4-12 `vertex_layout<T>` example as test);
   - `meta::of<T>().annotation<A>()` (type target) and `meta::annotation<A>(path::f)` (fn target, for ECS / editor
     registration);
   - private registration `@meta::fields("all")` on a struct, defining module only (spec 13 "explicit
     registration").
   - runtime annotations on `reflect` descriptors (UA-11): `FieldInfo.annotation<A>()`, type / variant / fn
     equivalents;
   - Check: rows + an ECS registration example + an inspector example (runtime walk, edit a field by name) + a
     cross-module cache test.
7. [x] Tooling (`c17835dd`):
   - completion after `@m::` filtered by target, hover with the folded value, rename through `@` uses, inlay
     "x N fields" on concrete `const for`;
   - tree-sitter nodes; formatter (initializer like a struct literal, one annotation per line in stacks);
   - incremental fuzzer overlay editing annotations.
   - Check: LSP tests, grammar corpus (85/85), fmt idempotence (39/39), fuzz Release 500 seq / 1295 ops / 0 fail (956 s).
8. [x] Phase end:
   - spec 13 rewrite: replaced `### Future design` with `### User annotations` + `### Field iteration`; dropped the old
     query-loop/E0901 placeholder sentences; added `E0805-E0807` to the table;
   - manual chapter `docs/manual/27-annotations.md` + `src/diagnostic_index.inc`; R4-12 marked superseded;
   - `phase_bench.py` (`benchmarks/performance/2026-11-28/windows-phase-record.json`, 0 scenarios >= 2x vs `2026-11-27`,
     100k O0 cold 872.3ms x0.58, 10k O0 cold 199.4ms x0.85) + 200 types x 50 annotated fields stress test
     (unused check `plain=41.9ms annotated=105.2ms`; instance `--emit-obj`: `50t=164.4ms`, `100t=287.7ms` 1.75x,
     `200t=525.3ms` 1.83x, `3.20x` vs `4.00x` linear);
   - security review sign-off: `docs/audits/2026-11-28-ua-security.md`.

## Custom serialization (user 2026-11-27: chunks)
Some types must not serialize field by field; a voxel chunk is reorganized (palette + bit-packed indices, RLE /
sections, optional compression) into a wire form. Three escape hatches, all ordinary code, no new syntax:
1. **Hand impl wins over derivation:** `Chunk impl net::Encode` with its own `encode` / `decode` body overrides the
   interface default body (step 4). Generic `write<T>` callers dispatch through `Encode`, so a chunk field inside a
   packet uses the hand impl automatically.
2. **Wire-form conversion:** the hand impl builds a wire struct (`ChunkWire { palette: .., bits: u8, words: .. }`) and
   calls the derived encode on it; only the conversion is hand-written.
3. **Per-field codec:** `@net::With { codec: ChunkCodec.id }` is not possible (annotation values are consts, not types);
   instead wrap the field in a newtype (`pub blocks: PackedBlocks`) whose `Encode` impl is custom. Zero cost.
Gates: step 3 example net_codec includes a chunk-like type (palette + bit-pack + RLE) via hatch 1 + 2, round trip +
fuzz; step 4 adds a row "hand impl overrides default body, nested in a derived packet". Bulk paths need fast bit
ops / SIMD / compression: covered by std (bit ops, `Simd`) + gap audit (compression).

## Verification
- Per step: the targeted rows above, then the fast tier per commit and full Debug on the tip (test-tiers).
- Regression guards are shown to fail on old code.
- Codegen claim = the step 3 harness (O0 + O2), kept in G5.
- Cache claims = rekey tests + incremental fuzz overlay.
- Perf: step 8 bench vs cached baseline (paired A/B, CPU time).
- User-visible: Vortex writes its net layer on the P-slice (play-test there).

## Format-bump plan
- Step 1: `crux-iface-4` -> `-5`, `crux-deep-14` -> `-15`, `crux-cgu-7` -> `-8`.
- `crux-summary-2` unchanged: `const for` fns are not summarized, grammar untouched.
- Reflect descriptor text unchanged (UA-11).
- Steps 2-8: no bump. `@meta::fields("all")` rides the existing directive spelling.

## Open calls (default taken, user may overrule)
Numbers renumbered from UA-1..UA-15 to D-GX.79..D-GX.93 on gaps (lead may map to final D-numbers at merge).
- D-GX.79 (UA-1): declaration = plain struct + `@meta::annotation("..")`, not an `annotation struct` keyword (spec 13: new
  directives use a built-in namespace). `meta` = 7th built-in namespace.
- D-GX.80 (UA-2): values only as initializer `@m::X { f: v }` / bare `@m::X`. No positional `( )` args (L6 cut named args;
  one way).
- D-GX.81 (UA-3): user annotations PascalCase (they are types), built-ins lowercase. Always qualified, at least 2 segments.
- D-GX.82 (UA-4): `const for`, not `inline for` (spec 13: `inline` is only a hint). Overturns R4-12 option B rejection: check
  once via header bounds removes its reason.
- D-GX.83 (UA-5): field-bound failures eager at a concrete call, else at the instance clone (E0806 + chain).
- D-GX.84 (UA-6): `meta::fields<T>` only as a `const for` iterable; R4-12 `fields_of` data slice superseded (D1040-D1043).
- D-GX.85 (UA-7): visibility = pub fields + `has_hidden`; private fields via `@meta::fields("all")` in the defining module
  (step 6).
- D-GX.86 (UA-8): decode v1 in place (`&mut T`; delta decode needs a baseline anyway); a constructing form comes later.
- D-GX.87 (UA-9): conflicts between user annotations = consumer `static_assert` in the `const for` body; no
  declaration-side `excludes` in v1.
- D-GX.88 (UA-10): one annotation of a struct per site (E0803); a repeatable flag later if asked.
- D-GX.89 (UA-11): general reflection, not only serialization (user 2026-11-27). Compile-time path = `const for` (all
  consumers). Runtime path: step 6 also lets `reflect struct` descriptors carry user annotations (typed accessor
  `FieldInfo.annotation<A>(): A?` reading a const table, no string parsing) for editors / inspectors / scripting that
  look types up at runtime; pay for what you use: only `reflect` types emit the table.
- D-GX.90 (UA-12): build-tool codegen rejected for Crux types; external-schema generators stay ordinary tools.
- D-GX.91 (UA-13): constant-condition `if` fold applies to every constant condition, not just inside `const for` (invisible
  under rule (e)).
- D-GX.92 (UA-14): `f.get` loan = whole value in the check-once body.
- D-GX.93 (UA-15): default bodies (step 4) instantiate per using conformance; meta errors land at the conformance.
