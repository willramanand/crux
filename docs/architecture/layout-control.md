# H3 Layout control

Status: H3.0 design (lane C, 2026-11-21). Spec: `docs/Crux_Language_Spec.md` §13 "Built-in annotations" + "Static
assertions and layout queries", §14 "C structs, unions, arrays, and incomplete types", §15 "Layout control" (rules
1-7), §5 type list (`distinct`, line 169). Roadmap: `ROADMAP.md` `## H3`. Builds on H2.3a layout queries
(`docs/architecture/raw-memory.md` Steps). Consumers: Rhift G0 needs H3-1..H3-4
(`C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md` §7 `### H3`) + R-G7 / U7 (§10, §11: generated `size_of` /
`offset_of` asserts vs Slang reflection), R6a C interop M3 (by-value records), H4.3 statics, H7 `Simd` / `f16`.

## Problem

Crux has one annotation family (`@target::os/arch/family`, `src/parser.cpp:573` `target_annotations()`, E0120-E0122,
anything else E0901). `distinct` and `c` declarations are refused (`src/parser.cpp:1890` "later" set -> E0901).
Struct layout is whatever lowering emits; no alignment, packing, bitfields or GPU checks. Vulkan / D3D12 bindings,
page tables, GPU constant buffers and C records need exact, verified layout; a silent mismatch is GPU data corruption
or a C ABI break.

## Approach

### Built-in annotation framework (spec §13 Built-in annotations)
- One registry `src/annotations.{hpp,cpp}`: entry = namespace, name, attachment set, argument schema (none |
  const int | const string from a closed set | optional int). Parser keeps parsing `@ns::name(args)` generically
  (replaces the `target` special case at `src/parser.cpp:573`); the checker validates against the registry.
- Namespaces fixed: `target`, `build`, `link`, `codegen`, `layout`, `runtime`. Only `target` + `layout` entries exist
  after H3; H5 / H6 / H8 add rows, no new parsing.
- Codes: unknown name in a built-in namespace or wrong attachment -> E0801; bad argument -> E0802; repeat / conflict
  -> E0803; other namespaces stay E0901. `@target` keeps E0120-E0122 (D-C51).
- Arguments are section 5 constant expressions (folded by the existing const evaluator), not just literals, so
  `@layout::align(PAGE)` works.
- `cruxc capabilities` (`src/main.cpp:526`) lists every registry row (`"builtin_annotations":[...]`).
- Layout / ABI directives enter the module interface hash in the same step that makes them change a record:
  H3.1a folds every built-in annotation (namespace, name, folded const args) on every struct / `c struct` / `c union`
  / field / `distinct` decl into the hash, private ones too (matches `interface_text`, `src/checker.cpp` ~5861: a
  private field's layout feeds a pub aggregate's size), H3.1b proves it with the L30 cache test (private field in
  a pub struct) -> dependents rebuild; P1c CGU cache key follows (H3.0 review: hashing
  only in H3.5 left H3.1b-H3.4 with silent ABI mismatch on incremental builds).

Attachment table (D-C52 [L]):

| Directive | Attaches to | Args |
|---|---|---|
| `@layout::align(N)` | struct, `c struct`, `c union`, field of those, `static` | N const power of two |
| `@layout::packed` / `(N)` | struct, `c struct` | N const power of two |
| `@layout::bits(W)` | field (integer, `bool`, `c enum`) of struct / `c struct` | W const 1..bit width |
| `@layout::gpu("...")` | `c struct` | `std140` \| `std430` \| `scalar` \| `hlsl_cbuffer` |
| `@layout::vec` | field of a `@layout::gpu` `c struct`, type scalar `T[2..4]` (D-C60) | none |
| `@layout::cb_element` | `c struct` of one scalar + padding to 16 B (`hlsl_cbuffer` array element, D-C79) | none |

### One layout engine (D-C53)
- `src/layout.{hpp,cpp}`: `RecordLayout { size, align, fields[{byte_offset, bit_offset, bit_width, align}] }`,
  computed once per type (memoized next to `type_facts`, `src/crux.hpp:1107`). Only source for: H2.3a
  `size_of` / `align_of` / `offset_of`, lowering, C ABI classification (`src/lowering/abi.cpp`), generated C
  headers, ABI manifest, `@layout::gpu` check, LSP hover ("size 32, align 16").
- Algorithms: native = current order + natural alignment (implementation-defined, spec §5); `c struct` = target C
  rule (Itanium for linux / macos, MSVC for windows; differences only in bitfields + `#pragma pack` corner cases);
  `c union` = max size / max align.
- Lowering of a `c struct`, `c union` or any annotated record: LLVM packed literal struct `<{ ... }>` with explicit
  `[N x i8]` padding members at the engine's offsets + `align` on every load / store / alloca / global. LLVM's
  DataLayout never re-derives offsets, so engine == IR by construction. Unannotated native structs keep today's
  lowering (no IR churn, no snapshot re-record).
- Over-alignment: alloca / global `align N`; heap `own T` with `align > 16` passes the alignment to the allocator
  hook (R5 API takes `align` already) — until R5, `own` / `new` of an over-aligned type -> E0843 "type alignment N
  exceeds the allocator's 16 (aligned allocation lands in R5)" (D-C55; new spec row added by H3.1b; E0802 stays
  argument-only).

### Packed (rule 2)
- Field align = min(natural, cap). By-value field read / write emits `load` / `store ... align <eff>`.
- E0833 on `&` / `&mut` / implicit receiver borrow of a field whose natural align > effective align; fix text:
  "copy the field out (`let v = s.f;`) or use `&raw`" (`&raw` gives `T*` with no alignment promise; `p.read()`
  then needs `read_unaligned`, H2 P0008 catches the aligned one in dev).
- Packed fields must be cleanup-free (E0833). Nested: a struct field inside a packed record inherits the cap for
  its own `&` (its address may be misaligned).
- `c struct` packed = `__attribute__((packed))`, `packed(N)` = `#pragma pack(N)`; field `@layout::align` inside a
  packed record raises again (clang / GCC rule; MSVC `pack` + `__declspec(align)` = clang-cl rule) — engine follows
  clang on each profile.

### Bitfields (rule 3)
- `c struct`: Itanium (pack into the current unit of the declared type while it fits; types may share a unit) vs
  MSVC (a new unit when the declared type size changes; never straddle). Engine implements both, oracle = clang.
- Native struct: same algorithm as the target's C rule (D-C58 [L]); still implementation-defined per spec.
- Read = load unit, shift, mask, zero- / sign-extend by field type. Write = range check (P0004 at run time, E0842 for
  a constant) then read-modify-write of the unit. `bool` W must be 1.
- No `&` / `&mut` / `&raw` (E0833), `offset_of(.bitfield)` -> E0834 (D-C59 [L]); W = 0 or W > width -> E0842.
- `c enum` bitfields: MSVC treats the enum as signed `int`, Itanium as the enum's underlying type; reads follow the
  target (catalogue L15).

### GPU check (rule 6; Rhift H3-1, H3-2)
- `@layout::gpu(rule)` only checks (never pads). Inputs: the engine's CPU `RecordLayout` + a GPU type mapping per
  field. Checks per field: (1) offset is a multiple of the GPU base alignment, (2) CPU size == GPU size, (3) array
  stride == GPU stride, (4) no improper straddle (std140 / std430 vectors; `hlsl_cbuffer` 16-byte registers), (5)
  struct size rounding per rule. These are the Vulkan "Offset and Stride Assignment" validity rules (explicit
  offsets), so any layout the shader compiler can reflect passes; R-G7 asserts then pin the exact offsets.
- GPU type mapping (D-C60 [L]):

| Crux field type | GPU type | GPU size / base align (std430; std140 differs only in arrays + structs) |
|---|---|---|
| `i32` `u32` `f32` | int / uint / float | 4 / 4 |
| `f64` `i64` `u64` | double / int64 / uint64 | 8 / 8 |
| `f16` `bf16` `i16` `u16` | half / bfloat16 / int16 / uint16 | 2 / 2 (needs 16-bit storage features; not checked) |
| `@layout::vec` scalar `T[N]`, N = 2..4 | vecN of T | N*s / (N == 3 ? 4s : N*s); scalar layout: s |
| `Simd<T, N>`, N = 2, 4 | vecN of T | as above (CPU == GPU) |
| `Simd<T, 3>` | vec3 | E0841: CPU size 4s (16) != GPU 3s (12); fix `@layout::vec T[3]` |
| any `T[N]` without `@layout::vec` | array | stride: std140 round up to 16; std430 / scalar element size; hlsl each element 16-aligned, last unpadded |
| nested `c struct` | struct | std140 / hlsl align 16; std430 max member; scalar max scalar |
| `bool` | — | E0841: Crux `bool` is 1 byte, GLSL / HLSL bool 4; fix `u32` |
| pointer / ref / enum / native struct | — | E0841 (not GPU-representable) |

- E0841 text names the field, actual offset / size / stride, required one, and the fix (padding field or
  `@layout::align`), per spec.
- `hlsl_cbuffer` = legacy cbuffer packing: 16-byte registers, a field may not cross a register boundary, arrays and
  structs start a new register, array elements 16-aligned, last element not padded (`float a[3]` = 36 bytes).
  HLSL cbuffers carry no explicit offsets, so this rule checks equality with the rule-packed offset. CPU twin of
  `float a[3]`: `a: CbF32[3]` with `c struct CbF32 { v: f32, _pad: u32[3] }` (stride 16 == HLSL); only records
  marked `@layout::cb_element` (std `CbF32` / `CbI32` / `CbU32` carry it) count as padded array elements (D-C79;
  no shape heuristic, so a real 16-byte struct array is a plain struct array, no false E0841); for those the last element's 12-byte
  tail is register padding: a following field HLSL packs at 36 -> E0841 "HLSL packs `b` at 36 (array tail), CPU at
  48: move `b` before the array or start it at a register"; plain `a: f32[3]` -> E0841 stride 4 vs 16 with the
  `CbF32` fix.

### `distinct` (rule 5; Rhift H3-4)
- `distinct D: T;` lowers to T's LLVM type in every position (param, result, field, array element, global); never a
  one-field struct wrapper (a wrapper changes ABI on i386-style returns and in HFA classification). Size / align /
  call ABI = T on all 6 profiles.
- `distinct VkBuffer: u64;` is exact on all 6 profiles: 64-bit Vulkan defines non-dispatchable handles as pointers,
  which are one 8-byte INTEGER-class value like `u64` (sysv64, win64, aapcs64). Dispatchable handles:
  `distinct VkDevice: VkDevice_T*;` over a `c opaque` pointer.
- Conversions + traits (D-C63 [L]): `D.from_repr(t)` / `d.repr()` explicit, const-evaluable; D is Copy / Plain iff
  T is; `==` / `!=` iff T has them; no arithmetic, no implicit conversion either way. Methods / impls on D follow
  normal module rules. `distinct` decl itself lands in H3.1c (D-C64).

### R-G7 / H2.3a alignment (no duplicate)
- H2.3a owns `size_of` / `align_of` / `offset_of` + `static_assert` (E0834 / E0835) and their clang twins. H3 adds no
  query; it makes the queries read the D-C53 engine, so packed / aligned / bitfield records answer correctly.
- Rhift's generated modules (`@layout::gpu` + `static_assert(memory::offset_of<..>(.f) == N)` per field, §4.6) need
  H2.3a + H3.4 only. H3.4 test = a Rhift-shaped generated module (Params std140, Vertex scalar, Push) that compiles;
  one edited offset -> E0835, one `Simd<f32, 3>` field -> E0841. Two independent nets: E0841 (rule validity) and
  E0835 (Slang = source of truth).

### Rhift H3 needs (G0 §7) — each met or answered

| Need | Answer |
|---|---|
| H3-1 `@layout::gpu` 4 rules + generated `static_assert(offset_of ..)`; DXC + spirv-reflect oracles | met: H3.4a/b. Oracles = fixtures generated offline with VulkanSDK `slangc` + `spirv-reflect` (std140 / std430 / scalar) and `dxc` (`hlsl_cbuffer`), committed JSON (D-C61); asserts via H2.3a |
| H3-2 GPU layout of `Simd` / `f16` / `bf16` | met by D-C60 mapping: `Simd<T,3>` -> E0841 with fix, `Simd<T,2/4>` + `f16` / `bf16` accepted with GPU sizes. Rule rows land in H3.4b; their tests flip on when H7 lands `Simd` / `f16` (D-C62). Math lib GPU-facing `Vec3` = `c struct { x, y, z: f32 }` (Rhift side, no workaround: language rule). Rhift §4.6 `f32[4]` / `f32[3]` vector fields spell `@layout::vec` (D-C60 rewrite); plain `T[N]` = array |
| H3-3 bitfields in Vulkan / D3D12 structs | met: H3.3; fixture `VkAccelerationStructureInstanceKHR` (`f32[12]` + u32 24/8/24/8, size 64) on 6 profiles + Win / Linux run |
| H3-4 `distinct` handles exact C ABI | met: H3.1c; `distinct VkBuffer: u64` + `distinct VkDevice: VkDevice_T*` twins (param, result, field, struct-of-handles by value) |

## Adversarial catalogue (clang / Vulkan spec / rustc `repr` issues -> Crux)
Each row: case — expected — test (step).

- L1 `align(3)`, `align(0)`, non-const N — E0802 (H3.1b)
- L2 `align(1)` on a u64 field — no-op, never lowers (size / offset unchanged) (H3.1b)
- L3 struct `{ u8 }` + `align(16)` — size 16 (rounds up); array stride 16 (H3.1b)
- L4 `align` on a `static` over 8192 on windows profiles — E0802 (COFF section align cap); ELF ok (H4.3 row)
- L5 over-aligned local (`align(64)`) on Windows — alloca align 64, stack realign in IR (H3.1b)
- L6 `own T` with align 32 before R5 — E0843 (D-C55) (H3.1b)
- L7 two `@layout::align` on one item / `packed` + `packed(2)` — E0803 (H3.1a)
- L8 `@layout::gpu` on native struct, `@layout::bits` on `f32` — E0801 / E0842 (H3.1a, H3.3a)
- L9 `&s.f` with `f: u32` in packed — E0833; `let v = s.f;` ok; `s.f.method()` (implicit `&self`) — E0833 (H3.2a)
- L10 `&s.b` with `b: u8` in packed — ok (natural align 1) (H3.2a)
- L11 packed record with `own T` / `String` field — E0833 (H3.2a)
- L12 nested struct in packed record: `&s.inner` — E0833 when inner align > 1 (H3.2a)
- L13 `packed(2)` + field `align(8)` in `c struct` — clang offset per profile (H3.2b)
- L14 packed `c struct` by value to C on sysv64 (unaligned -> MEMORY class) / win64 (> 8 bytes -> by ref) — C twin
  round trip (H3.2b, after `extern C`, D-C57)
- L15 `c enum` bitfield with a negative enumerator, MSVC vs Itanium read — matches clang per profile (H3.3a)
- L16 `u8 a:4; u32 b:4;` — Itanium one unit, MSVC two (size 1+pad+4 = 8) (H3.3a)
- L17 `u32 a:30; u32 b:4;` — b starts a new unit on both (H3.3a)
- L18 `i8 bits(3)` write -4 ok, write 4 — P0004; constant 4 — E0842; read sign-extends (H3.3a)
- L19 `&s.flags` / `&raw s.flags` / `offset_of(.flags)` on a bitfield — E0833 / E0833 / E0834 (H3.3a)
- L20 `bool bits(2)`, `bits(0)`, `u8 bits(9)` — E0842 (H3.3a)
- L21 bitfield write does not clobber neighbours (read-modify-write) — C twin both directions (H3.3b)
- L22 std430 `@layout::vec f32[3]` (vec3) then `f32` — offset 12 ok; std140 same — ok (vec3 + scalar share 16)
  (H3.4a)
- L23 std140 `f32[8]` array — E0841 stride 4 vs 16 (H3.4a)
- L23b std140 `f32[4]` without `@layout::vec` — array: E0841 stride 4 vs 16, fix names `@layout::vec` / `Simd`;
  std430 `f32[2]` at offset 4 — array, ok (the H3.0 review case) (H3.4a)
- L23c `@layout::vec` on `f32[5]` / `bool[2]` — E0802; on a non-gpu struct field — E0801 (H3.4a)
- L24 std140 nested struct at offset 4 — E0841 (struct base align 16) (H3.4a)
- L25 `bool` field in gpu struct — E0841 fix `u32` (H3.4a)
- L26 scalar layout `@layout::vec f32[3]` at offset 4 — ok; std430 — E0841 (needs 16) (H3.4a)
- L27 `hlsl_cbuffer` `@layout::vec f32[3]` (float3) at 0 then `@layout::vec f32[2]` at 12 — E0841 straddle; at 16
  ok (H3.4b)
- L28 `hlsl_cbuffer` array `f32[5]` — E0841 element stride 16 vs CPU 4, fix `CbF32[5]` (H3.4b)
- L28b `hlsl_cbuffer` `a: CbF32[3]` then `b: f32` — E0841 (HLSL 36, CPU 48); `b` first then `a` — ok (H3.4b)
- L29 `Simd<f32, 3>` in gpu struct — E0841 with `@layout::vec f32[3]` fix (H3.4b; test after H7)
- L30 changing `@layout::align` on a pub struct, and on a private field of a pub struct — dependents rebuild
  (interface hash) (H3.1b)
- L31 `distinct H: f32` by value — SSE class, xmm (sysv) / xmm (win64) like f32; HFA of `{H, H}` on aapcs64 (H3.1c)
- L32 `distinct H: u64` inside `c struct` by value — same IR as `u64` field (IR diff test) (H3.1c)

## Steps (each < 1 h; ROADMAP ids kept, sub-letters = slices)
- H3.1a annotation registry + generic `@ns::name(args)` parse, `@target` ported onto it (E0120-E0122 kept), E0801 /
  E0802 / E0803, const-expr args, `capabilities` rows, built-in annotations (ns + name + folded args) of every
  struct / `c struct` / `c union` / field / `distinct` decl, private too, fold into the module interface hash. Tests: E0801-E0803 per row, existing target tests unchanged.
- H3.1b layout engine `src/layout.*` (native + `c struct` / `c union` natural C layout; D-C57: lands the `c struct`
  / `c union` decls if R6a M3 has not), H2.3a queries read it, `@layout::align` struct / field (statics: attachment
  only, test in H4.3), lowering `<{..}>` + pads + `align`. Tests: clang `_Static_assert` twin on 6 profiles (D-C54),
  L1-L3, L5, L6 (+ spec row E0843), L30 interface-change cache test (edit `@layout::align` on a pub struct ->
  dependent module rebuilds, offsets follow), Win / Linux run.
- H3.1c `distinct D: T` decl + D-C63 conversions + ABI = T. Tests: C twin param / result / field / aggregate Win +
  Linux (after `extern C`; before: IR diff vs T, L31, L32), Rhift `VkBuffer` / `VkDevice` shapes.
- [x] H3.2a `@layout::packed[(N)]` native: engine cap, unaligned load / store, E0833 (borrow, receiver, cleanup,
  nested). Tests: L9-L12, O0 + O2 run. (`h3-2a-packed`, `### H3.2a`, D708-D709)
- [x] H3.2b packed / `pack(N)` `c struct`: clang rule incl. L13; by-value C round trip L14 (after `extern C`). Tests:
  `_Static_assert` twins 6 profiles; Win + Linux run. (`h3-2b-cpacked`, `### H3.2b`; L14 = debt row)
- [x] H3.3a `@layout::bits(W)` engine Itanium + MSVC, read / write lowering, P0004 / E0842 / E0833 / E0834. Tests:
  L15-L20; `-fdump-record-layouts` oracle parse (D-C54) on 6 profiles. Slice 1 done (`h3-3a-bits`,
  `### H3.3a slice 1`, D810-D812: engine, queries, E0842 / E0834, oracle); slice 2 done (`h3-3a2-bits`,
  `### H3.3a slice 2`, D813: read / write lowering, initializers, E0833, P0004, L18, L19). L15 -> H3.3b
  (`c enum` not in tree).
- [x] H3.3b native bitfields (D-C58) + `VkAccelerationStructureInstanceKHR` + x86-64 `PageEntry` (spec example) twins,
  C read / write both directions Win + Linux (L21). Done (`h3-3b-native-bits`, `### H3.3b`, D814: native + packed
  bitfields, twins 6 profiles + host byte image). L21 C round trip + L15 `c enum` + Linux run = debt rows (no
  `extern C` / `c enum` in tree).
- [x] H3.4a `@layout::gpu` std140 / std430 / scalar checker + `@layout::vec` registry row + E0841 text; `scripts/gen_gpu_layout_fixtures.py`
  (offline, VulkanSDK slangc + spirv-reflect) -> `tests/fixtures/gpu_layout/*.json`. Tests: L22-L26 + fixtures.
  Done (`h3-4a-gpu`, `### H3.4a`, D815: `_` padding fields, glslang oracle).
- H3.4b `hlsl_cbuffer` (dxc reflection fixtures) + mapping rows `Simd` / `f16` / `bf16` (D-C60, tests gated on H7,
  D-C62) + Rhift-shaped generated module (R-G7). Tests: L27-L29, generated module, E0835 + E0841 flips.
- H3.5 [S] polish only: formatter + tree-sitter / VS Code / Zed grammars + LSP hover size / align (lane C); manual
  chapter "Layout" + ch. 13 rows E0801-E0803, E0833, E0841-E0843. Tests: manual-doctest. (Interface hash moved to
  H3.1a/b, L30 to H3.1b.)
- H3.6 phase end: reviewer high (ABI) + gates G1 G8 G2 G7 G3 + G4 Linux.

## File map
- `src/annotations.{hpp,cpp}` (new) — registry, attachment / arg validation, capabilities rows
- `src/parser.cpp` — generic `@ns::name(args)` (replaces `target_annotations` special case `:573`), `distinct`,
  `c struct` / `c union` decls (out of the E0901 "later" set `:1890`), annotations on fields
- `src/crux.hpp` — annotation list on decls / fields, `Type::Form` distinct, record kind (native / c / c union)
- `src/layout.{hpp,cpp}` (new) — engine (native, Itanium, MSVC, packed, bits), GPU checker
- `src/checker.cpp` — E0833 borrow sites (one helper at place-borrow), E0842, E0841, distinct conversions, memo
- `src/lowering/types.cpp`, `expressions.cpp`, `abi.cpp` — `<{..}>` records + pads, aligned / unaligned access,
  bitfield RMW + P0004, distinct = T
- `src/interface_hash*` / `src/project.cpp` — directives in the interface hash (H3.1a; L30 test H3.1b)
- `src/main.cpp` — `capabilities` `builtin_annotations`
- `tests/test_compiler.py` (+ fixtures), `tests/layout_twins/` (new: generated C twins, oracle runner),
  `tests/fixtures/gpu_layout/` (committed JSON), `scripts/gen_gpu_layout_fixtures.py` (offline)
- `editors/` grammars, `src/lsp*` hover, `docs/manual/` chapter "Layout" + ch. 13 (lane C, H3.5)

## Verification plan
- Per step: tests named in Steps; FAST MODE examples, but ABI layout rows keep full twins (ABI = correctness).
- Layout oracle (D-C54): per test record, the compiler dumps its engine result (`--emit-layout` JSON, internal
  flag); the runner writes a C twin with `_Static_assert(sizeof / _Alignof / offsetof == N)` and runs
  `clang -fsyntax-only --target=<triple>` for all 6 TARGETS.md profiles on the Windows host (no SDK headers).
  Bitfields: `clang -Xclang -fdump-record-layouts` output parsed for bit offsets.
- Run twins (Win + Linux WSL mirror): read / write / pass by value, O0 + O2.
- GPU: committed reflection fixtures (no shader tool in ctest; regenerate offline when rules change), Vulkan spec
  offset / stride examples, DXC cbuffer cases.
- IR checks via `--emit-llvm` grep: `<{` records, `align 1` on packed loads, no struct wrapper for distinct.
- Phase end H3.6: reviewer high (ABI), G1 G8 G2 G7 G3 + G4.

## Calls (lane C D-C51-D-C64; user review = language-shaping marked [L])
- D-C51 `@target` keeps E0120-E0122 (existing tests + manual); new namespaces use E0801-E0803; unknown namespace
  stays E0901 (spec). One registry for both.
- D-C52 [L] Attachment table above: `align` also on `c union` + statics; `packed` not on `c union` (no effect);
  `gpu` only on `c struct` (spec rule 6); `bits` on struct fields only (not union members); `vec` only on scalar
  `T[2..4]` fields of a gpu struct (D-C60; spec §15 rule 6 gains the directive when H3.4a lands).
- D-C53 One engine is the only layout source; annotated / C records lower to packed literal structs with explicit
  pads, so IR offsets equal engine offsets by construction. Unannotated native structs keep today's lowering.
- D-C54 Oracle = `_Static_assert` C twins checked by `clang -fsyntax-only --target` (all 6 profiles from one host)
  + `-fdump-record-layouts` for bitfields; run twins Win + Linux only.
- D-C55 [L] Align range: power of two up to LLVM's max alignment (representation limit, no other cap); COFF statics
  capped at 8192 (format limit, E0802 on windows profiles); `own T` / `new` over-aligned (> 16) -> E0843 until
  R5's allocator hook takes `align` (H3.0 review: E0802 means a bad annotation argument; the refusal is an
  allocation limit at the `own` / `new` site, so it gets its own code, retired when R5 lands).
- D-C56 `@layout::align` on a struct raises its call-ABI alignment like C `_Alignas` (clang decides
  classification); no Crux-specific ABI rule.
- D-C57 If R6a M3 has not landed `c struct` / `c union` when H3.1b starts, H3.1b lands the decls + natural C layout
  (no `extern C` needed); by-value C call rows (L14, H3.1c twins) wait for `extern C` (like H2 D578), layout rows do
  not.
- D-C58 [L] Native-struct bitfields use the target's C allocation rule (one code path), still documented
  implementation-defined (spec §5), so a future native packing change stays allowed.
- D-C59 [L] `offset_of` on a bitfield -> E0834; no `bit_offset_of` in H3 (Slang reflection has no bitfields, Rhift
  asserts use byte fields). Revisit when a need appears.
- D-C60 [L] (rewritten h9-0-doc, H3.0 review) GPU mapping table above: `T[N]` is always a GPU array; a vector is
  `Simd<T, 2|4>` or a scalar `T[2..4]` field marked `@layout::vec` (explicit per-field opt-in). `Simd<T, 3>` ->
  E0841 (CPU 16 vs GPU 12; fix `@layout::vec T[3]`), `bool` -> E0841, `f16` / `bf16` 2 / 2. Old rule (every
  scalar `T[2..4]` = vecN) made a real short array unwritable (std430 `float a[2]` at offset 4 -> E0841; a wrapping
  struct did not help, the inner field stayed vecN; HLSL `float a[3]` had no spelling). Picked opt-in over "`Simd`
  only = vector" because it is the simpler rule set: one default with no exceptions (no marker -> array), one
  visible marker at the field, works before H7 lands `Simd`, and keeps vec3 expressible (`Simd`-only cannot: CPU
  `Simd<T,3>` is 16 bytes). Cost: Rhift §4.6 vector fields add `@layout::vec`; forgetting it on std140 `f32[4]` is a
  loud E0841 (stride), never a silent layout.
- D-C61 GPU oracles: fixtures generated offline (`scripts/gen_gpu_layout_fixtures.py`) with the host's VulkanSDK
  `slangc` + `spirv-reflect` (std140 / std430 / scalar) and `dxc` (`hlsl_cbuffer`), committed as JSON; ctest never
  runs shader tools (no install on CI / WSL; host-tools rule).
- D-C62 `Simd` / `f16` / `bf16` mapping rows land in H3.4b as data; their tests run when H7 lands the types (H7
  step owning `Simd` adds them to its Check).
- D-C63 [L] `distinct` conversions `D.from_repr(t)` / `d.repr()` (explicit, const-evaluable, greppable, no new call
  syntax); Copy / Plain / `==` inherited from T, nothing else; spec §5 says only "explicit checked conversion".
- D-C64 `distinct` decl lands in H3.1c (no earlier owner in ROADMAP); later phases may add derive-like opt-ins.
- D-C79 (s1-fmt-4, H9.0 review) `hlsl_cbuffer` padded array elements = explicit `@layout::cb_element` marker on the
  record (std `CbF32` / `CbI32` / `CbU32`), not a 16-byte-scalar-first shape guess. Alternative: generic
  `CbScalar<T>` once generic `c struct` exists.
- D692 (H3.1a, lane B) Slice a validates directives in the parser against the registry, with literal arguments
  only (unsuffixed integer, string); a named constant / expression argument -> E0802 "named constants are not
  supported yet". Const-expr args (`@layout::align(PAGE)`) + the checker-side fold move to H3.1b, where the
  engine first reads them. Fix-up (D695): a valid directive whose engine has not landed is refused (E0901
  naming the step), so nothing is silently ignored.
- D693 (H3.1a) The interface-hash fold of directives moves from slice a to H3.1b together with its L30 cache test:
  with no layout effect a directive edit cannot change a dependent, so no stale-ABI window opens; the cache prefix
  is unchanged in slice a.
- D694 (H3.1a) `@layout::bits(W)` checks 1 <= W <= 128 at parse (widest integer); the per-field width bound
  (W <= the field type's bits) lands with the bitfield engine (H3.3a). `@target` on a struct field -> E0122 (top
  level only, like an expression), unattached directives (e.g. on `fn`, `import`, `const`) -> E0801 naming the
  allowed attachments.
- D695 (H3.1a fix) Registry rows carry `effective` + `lands`; a validly attached directive of a row that is not
  effective -> E0901 "'@layout::packed' parsed but has no layout effect yet (H3.2)" (spec: E0901 = feature
  absent; E0801 stays unknown / wrong attachment). All layout rows not effective: align flips in H3.1b, packed
  H3.2, bits H3.3a, gpu / vec / cb_element H3.4. `capabilities` rows gain `"effective"`. Before: valid
  `@layout::align(16)` accepted with align 4 = silent wrong ABI.
- D696 (H3.1b, lane B) H3.1b split: slice 1 = engine + struct `@layout::align` + queries + lowering + E0843 +
  interface hash (L30); slice b2 = field align, `c struct` / `c union` decls (D-C57) + natural C layout +
  twins, const-expr directive args (D692 leftover), `--emit-layout`. Field align stays E0901 "(H3.1b2)", static
  align E0901 "(H4.3)" (registry `effective` = target bit set, `annotations::pending()`). Builder-made scope cut
  vs the step brief (brief listed c struct / c union decls + field align + const-expr args in H3.1b): lead
  2026-11-22 routes them to b2 as listed; user may overrule.
- D697 (H3.1b) Over-alignment lowers as a trailing zero-byte member `[0 x <N x i8>]` (vector lanes: LLVM aligns
  an unlisted vector naturally on every target.cpp datalayout), not `<{..}>` + pads: LLVM's DataLayout then
  gives size / align / offsets equal to the engine, alloca / global / load alignment follow the type, field
  indices never shift (no GEP remap), optionals / arrays / enums of the record stay correct. Packed literal
  `<{..}>` + explicit pads arrive with packed (H3.2), where natural offsets no longer hold.
- D698 (H3.1b2, lane B) Field `@layout::align(N)` above the field's natural alignment lowers as the same
  zero-byte marker placed right before the field (`{i8, [0 x <16 x i8>], i8, i8}`), so LLVM's DataLayout
  places it (engine == IR, like D697). This does shift member indices, unlike D697's trailing marker: source
  field numbers stay the checker's, `IrTypes::physical` maps them past the markers in `FunctionBuilder::field`
  + `field_offset`; leaf paths (`leaves()`, ABI) are member indices already and skip zero-length arrays.
  Alternative (`<{..}>` + explicit pads) waits for packed (H3.2).
- D699 (H3.1b2) `c struct` rules: fields = fixed-width numbers, raw pointers, sized arrays of those, other
  `c struct`s; else E0609 (spec "Native type cannot be exposed in the requested C ABI"), also for a generic
  `c struct` and a `drop fn` on one. `T*?` is refused for now: Crux lays it out `{flag, pointer}` (16 bytes),
  not C's null pointer; it joins the allowed list when optional raw pointers get the null niche. `bool` stays
  out (spec: native bool needs a wrapper). Natural C layout = native order + natural alignment, so the engine
  needs no second algorithm until packed / bits (H3.2 / H3.3).
- D700 (H3.1b2) Time-box split (FAST MODE): slice b2 = field align + `c struct` + twins + L30 private field;
  `c union` (decl, max size / align, unsafe member access E0612, one-member init), const-expr directive args
  (D692 leftover) and `--emit-layout` move to slice b3 before H3.1c.
- D701 (H3.1b3, lane B) `c union`: spec form `c union N { members }` (spec section 15 C unions); members
  C-compatible like a `c struct` (D699, E0609; also non-generic, no destructor, >= 1 member). Initializer
  names exactly one member and is safe (E0103 otherwise); every member read / write / borrow outside
  `unsafe { }` -> E0612, also in an `unsafe fn` body (actual unsafe ops stay marked). A member borrow is a
  borrow of the whole union (members overlap; `&mut u.a` + `&u.b` -> E0202). Not Plain. Lowering body
  `{iA, [S - A x i8]}` (A = align <= 16, marker above): integer head, so a by-value copy moves every byte;
  members via `IrTypeNode::union_members` at the union's address.
- D702 (H3.1b3) Const directive args = a const item name (`PAGE`, `m::PAGE`), folded by the checker before
  struct fields resolve, same range rules as a literal, E0802 for unknown / private / non-integer /
  negative / out of range; arithmetic expressions wait (debt, HX). Re-folded on every check.
- D703 (H3.1b3) `--emit-layout PATH.json` (check + build, disables the no-op build): engine layout of
  every non-generic struct / c struct / c union of the non-std modules, sorted by name, fields with
  offset / size / align (union offsets 0). Text format = JSON (doc: oracle input), not a C header.
- D704 (H3.1b3) The 2 pure-Crux c union seed cases of `docs/c_interop_cases.json` run against their
  expected outcome (exit 7 / E0612); `supported_c_interop_seed_cases` stays empty (no mixed-language run).
- D705 (H3.1c, lane B) `distinct D: T` = a `Structure` with `distinct` set and one hidden field `repr: T`
  (reuses struct indexes, imports, interface text, layout engine); lowering maps D to T's IR type
  everywhere. Field access / initializer on D = E0102 "has no fields" (points at the conversions).
- D706 (H3.1c) Slice 1 needs a Copy T (handles, ids, scalars, Copy arrays): non-Copy T and `drop fn D` =
  E0901 until moves through `from_repr` / `repr` and drop glue land. Directives on `distinct` = E0801.
- D707 (H3.1c) Mismatch / operator codes reuse E0102 (no new code); debug info = D's own name as a
  one-member record (`repr` at 0), not a DWARF typedef.
- D708 (H3.2a, lane B) Packed lowering = an ordinary LLVM struct body, not the `<{..}>` literal of "One
  layout engine": a field above the cap becomes a `[S x i8]` stand-in after a `[0 x <cap x i8>]` marker
  (cap > 1); `IrTypes::set_packed` keeps each field's shape + place alignment, `Addr::align` puts
  `align N` on its loads / stores. The body's alignment stays min(N, max natural), so a `packed(N)`
  record nested in a native struct lands at the engine's offset with no outer rewrite; field numbers
  never move (markers remapped by `physical`).
- D709 (H3.2a) Packed records pass through memory (Passing::Indirect, counted as array-holding) in
  Crux calls. E0833 sites: explicit `&` / `&mut`, a method's implicit `&self` / `&mut self`, and any
  place inside a packed place (nested struct field, array element) whose type needs more alignment;
  `&raw` and copy-out stay legal. Cleanup-free = no `own T`, no field type with cleanup, no `drop fn`
  on the packed struct (E0833); `String` is not a type yet (E0901), so L11 uses a drop struct.
- D810 (H3.3a, lane B) Slice split: slice 1 = engine + queries + E0842 / E0834 + by-value storage;
  field reads / writes, initializers, E0833 bitfield borrow, P0004 / constant E0842 writes = slice 2
  (until then E0901 "H3.3a slice 2" on any member access / initializer of a bitfield record).
  Slice 1 lowers a bitfield record as opaque engine bytes `{iA, [S-A x i8]}` (A = align <= 16).
- D811 (H3.3a) A bitfield record is `Plain` iff its fields cover every bit (sum of widths + whole
  field bytes = size); else E0832 "N padding bits (bitfield record)". Lets `bitcast` round-trip.
- D812 (H3.3a) `@layout::bits` in a packed `c struct` -> E0901 "(H3.3b)"; zero-width bitfields have
  no Crux spelling (fields are named; W = 0 -> E0842, L20), so C `int : 0` is not modelled.
- D813 (H3.3a slice 2, lane B) A bitfield access touches only the bytes covering the field
  (`ceil((bit_offset + W) / 8)` bytes, align 1), not clang's whole declared-type unit: never reads
  past the record, same bits. Initializers zero the record first (padding bits = 0, matches the
  memset C twin). Overflow check on every run-time store, P0004 (same code as conversions, debug +
  release). Bitfield records pass `Indirect` (byte-tail body has no leaves; C ABI = debt row).
- D814 (H3.3b, lane B) `@layout::bits` in a packed record (bare `packed` or `packed(N)`, native or
  `c struct`): Itanium never pads before a bitfield under any pack (clang probe: `a:4; b:30` puts b
  at bit 4 for both `__attribute__((packed))` and `pragma pack(2)`), so fields straddle units;
  MSVC keeps its unit rule at the capped alignment. D812's E0901 removed.
- D815 (H3.4a, lane B) [L] a `@layout::gpu` field whose name starts with `_` and whose type is an unsigned
  integer or an array of them (`_pad: u32[3]`, `_a: u32`) is CPU-only (a `_w: f32[4]` is a real member and is
  checked; fix round 1). Nested c struct fields also need CPU size == GPU size (E0841). Padding: it takes bytes, the GPU check skips it (no shader member, no stride / alignment check), so the
  E0841 fix "insert padding" works in std140 (`u32[3]` would otherwise be a stride-4 array). Oracle tool
  (D-C61 deviation): `glslangValidator -V` (GLSL reference compiler, same SDK) + `spirv-reflect -y`
  instead of `slangc`; same SPIR-V offsets, GLSL is the spec's notation. `@layout::vec` only on fields of
  a `@layout::gpu` record (parser target `GpuField`), so a nested record holding vectors carries
  `@layout::gpu` too; a nested record is checked under the outer rule.

## Implementation notes

### H3.1a
- `src/annotations.{hpp,cpp}`: registry table (namespace, name, attachment bit set, argument kind, choices,
  attachment text) for `target::os/arch/family` + `layout::align/packed/bits/gpu/vec/cb_element`; reserved
  namespaces `target build link codegen layout runtime`; `capabilities_json()` feeds `crux capabilities`
  `"builtin_annotations"` (now objects `{name, argument, attaches[, choices]}`, was a string list).
- `src/parser.cpp`: `target_annotations()` routes non-`target` reserved namespaces to `builtin_annotation()` (one
  literal argument at most, `,` -> E0802, repeat -> E0803), into member `builtins`; `attach_builtins()` at
  `struct` (Struct), module `let` / `var` (Static) and struct fields (`field_builtins()`, Field); any other
  declaration leaves them for `refuse_unattached()` at the next loop turn / module end (E0801); `recover()`
  clears the stack. `@target` path and E0120-E0122 untouched.
- AST: `BuiltinAnnotation {space, name, number?, text?, span}` on `Structure`, `Field`, `GlobalDeclaration`.
- Bounds: every schema takes <= 1 argument and the parser takes one token, so no argument nesting; distinct
  directives per stack <= registry rows (repeat = E0803); `@target` stacks stay uncapped (existing test).
- `c struct` / `c union` / gpu-field rows exist but no such decl yet -> `gpu`, `vec`, `cb_element` are E0801
  everywhere until H3.1b / H3.4a.
- Fix round (D695): `Entry::effective` / `lands`; `attach_builtins()` refuses non-effective rows after the
  attachment check (E0901); E0803 span = `@` .. name; literals have no `0X` / `0o` prefix
  (`let x = 0X10;` = E0003), so `@layout::align(0X10)` stays E0802 (pinned); E0803 span pinned (30, 44).
- Tests: `test_builtin_layout_annotations_registry` (5 not-yet rows E0901 + message, align_of probe refused,
  target-only accept, `0X10` pin, 25 reject rows (was 23; + vec / cb_element) E0801-E0803 / E0122 / E0901, capabilities rows +
  `effective`); existing target tests unchanged. Manual ch. 13 index rows E0801-E0803.

### H3.1b (slice 1, branch `h3-1b-engine`)
- `src/layout.{hpp,cpp}`: `record_alignment(annotations)` (the struct's `@layout::align` N, 0 = none) +
  `aligned(StorageLayout, N)` (align = max, size rounded up; saturated size kept). Checker `measure_layout`
  applies it per struct (storage limit, debug info, ABI passing); generic instances copy the directive.
- Lowering `named_body` (`src/lowering/types.cpp`): N above the body's natural alignment appends
  `IrTypes::align_marker(N)` = `[0 x <N x i8>]` (`IrTypeNode::Vector`, i16 lanes for 2^32; LLVM C API
  `LLVMVectorType` appended to `llvm_api.def`); `leaves()` skips zero-length arrays (Direct passing). The
  checker's folds walk the same body (D668), so engine == IR by construction (D697).
- `new` of a type with alignment > 16 -> E0843 (spec row added; L6); R5 passes the alignment instead.
- Interface hash: `interface_text` folds every struct + field directive (`@ns::name(arg)`), private too;
  CGU unit key prefix `crux-cgu-unit-2`.
- Parser nits: declaration start = first token of the `@` stack; E0801 for a stack before a kind that takes
  none fires before the declaration parses (`directive_attachable()`).
- Tests: `test_layout_queries_vs_clang` + 7 size / align twins and 3 offset twins (`_Alignas` C, 6 profiles,
  O0 + O2 run, GEP stride); `test_layout_align_records` (L5 64-aligned local at 10 frame depths O0 + O2 + IR
  marker, L2 no marker, L6 E0843 / 16 ok); `test_layout_align_interface_cache` (L30: align 16 -> 32 changes
  the fingerprint, rebuilds, offset 16 -> 32); registry test updated (align effective, field H3.1b2, static
  H4.3, stack span start 12). L1 rows (align(3), align(0), named N) stay in the registry test (E0802).

### H3.1b slice 2 (branch `h3-1b2-cstruct`)
- Field align: registry `effective` = struct | c struct | field (`lands` H3.1b3 = c union; static H4.3).
  `layout::field_aligned` (align = max, size kept, C `_Alignas` on a member) in checker `measure_layout` +
  debug-info member offsets; `named_body` puts `align_marker(N)` before an over-aligned field (D698);
  `IrTypeNode::field_markers` flags such bodies so `IrTypes::physical` is O(1) for every other struct.
  Generic instances copy field directives.
- `c struct`: parser `c` + `struct` -> `Structure::c_layout`, directives attach as `CStruct`;
  `directive_attachable()` takes `c struct` / `c union`. Checker `c_compatible()` + E0609 rows (D699);
  interface text gains `c=`. `c union` / `c enum` stay E0901 "declaration feature 'c'".
- Tests: `test_layout_queries_vs_clang` + 11 size / align twins (Fa Fl Fn Fg<u16> Fs Fa[2], Ch Cm Cn Ca Cm[2])
  and 16 offset twins (6 profiles, O0 + O2); `test_layout_align_records` field case (reads / writes /
  literals / by-value / arrays / generic / `&raw` offset 64, O0 + O2, IR body pin); `test_c_struct_decls`
  (spec `Vec2` + aligned field run O0 + O2, 10 reject rows); L30 private field in
  `test_layout_align_interface_cache` (24 -> 96 after align 8 -> 32, fingerprint changes, cache hit when
  unchanged); registry: field align accepted. fmt-cx reject snippet `c struct` -> `c union`.

### H3.1b slice 3 (branch `h3-1b3-cunion`)
- `c union`: parser `c union` -> `Structure::c_layout` + `c_union`, directives attach as `CUnion` (align
  effective there); `layout::union_of` (max size rounded to max align); checker `measure_layout` union
  branch, E0609 rows say `c union`, E0612 in `Expr::Member` (`Expr::union_member` -> borrowing keeps the
  union's path), one-member initializer, not Plain, `offset_path` adds 0 at a union step; interface text
  `u=`. Lowering `union_body` (types.cpp) + `IrTypes::set_union` / `union_members`, `FunctionBuilder::field`
  returns the base address; debug info member offsets 0 (D701).
- Const args: `BuiltinAnnotation::constant` (+ span) from the parser, `fold_directive_constants` pass
  before field resolution (D702). `--emit-layout`: `layout_report` (checker.cpp), main.cpp flag (D703).
- Tests: `test_c_union_decls` (run O0 + O2: read / write / borrow / by-value copy / nested, 13 rejects);
  `test_layout_queries_vs_clang` + 6 size / align twins (Un Um Uo Ua Ub Uo[2]) and 5 offset twins (union in
  struct, struct in union, 6 profiles, O0 + O2); `test_layout_directive_constants` (local + cross-module
  const, generic field, O0 + O2, 9 rejects); `test_emit_layout` (check, build, repeat build, input guard);
  c-interop seed cases (D704). fmt-cx reject snippet `c union` -> `c enum`.

### H3.1c (branch `h3-1c-distinct`)
- Parser: `[pub] distinct D: T;` -> `Structure::distinct` + field `repr` (out of the E0901 "later" set). Checker:
  `distinct_structure`, `distinct_conversion` (Call `D.from_repr` / MethodCall `repr` -> PointerMethod
  `distinct_repr`), `distinct_conversion_type` (hint), `distinct_compare` (`==` / `!=` wrap both operands, others
  E0102), `field()` refuses D, `c_compatible` = T's, Copy check after `traits()`; interface text ` distinct`;
  `--emit-layout` kind "distinct". Lowering: `ir_type(types, program, t)` maps D to T, `named_body` = T's shape,
  `memory_names` holds D iff T is memory, PointerMethod `distinct_repr` = identity (value + into).
- Tests: `test_distinct_types` (run O0 + O2: methods on D, D in struct / c struct, D over D / f32 / array, ref
  receiver; IR = T for u64 / f32 / pointer (VkBuffer / VkDevice shapes), c struct field i64 (L32), emit-layout;
  15 rejects), `test_distinct_interface_cache` (u32 -> u64 changes the fingerprint, dependent rebuilds).
- Left (hardening-debt.md H3.1c rows): C twins Win + Linux + aapcs64 HFA (L31) after `extern C`, non-Copy T,
  const-item `from_repr`.

### H3.2a (branch `h3-2a-packed`)
- Engine: `layout::packed_cap` (0 / 1 bare / N) + `layout::capped` (align = min(natural, cap)), applied
  before a field `@layout::align` in checker `measure_layout`, `layout_report` (`--emit-layout`) and debug
  info member offsets. Registry: packed effective on `struct`, `c struct` pending H3.2b (E0901 "(H3.2b)").
- Lowering (D708): `named_body` stand-ins + markers; `define_type` registers `IrTypes::set_packed`;
  `FunctionBuilder::field` returns the field shape + `Addr::align`, `at` / `element` / union members
  inherit a base's under-alignment (`inner_align`), `load` / `store` use `load_access` / `store_access`
  with that align. `nominal_contains_array` is true for packed records (D709: memory passing).
- Checker: `Expr::packed_align` set in `Expr::Member` (packed base or under-aligned base) and
  `Expr::Index` (element of an under-aligned array); `refuse_packed_borrow` at `Expr::Borrow` and the
  receiver auto-borrow (E0833 + fix text); traits pass refuses cleanup fields / `drop fn` (E0833).
- Tests: `test_layout_packed_records` (run O0 + O2: P / packed(2) Q / nested N / Q inside native Outer /
  array of P / by-value pass / `&self` method copy-out; IR bodies + `align 1` / `align 2` access;
  `--emit-layout` offsets = clang pack; L9-L12 + drop rejects); registry / c struct rows now "(H3.2b)".
  Manual ch. 14 "Packed records" (run + E0833 doctest), ch. 13 index E0833.
- Left (hardening-debt.md H3.2a rows): native packed `_Static_assert` twins (6 profiles), generic packed
  instance cleanup check, implicit borrows outside `&` / receivers (pattern by-ref, format args).

### H3.2b (branch `h3-2b-cpacked`)
- Engine: one rule `layout::field_alignment(natural, record, field, target)` (+ `field_layout`) replaces
  `capped` + `field_aligned` at every packed site: checker `measure_layout`, `layout_report`
  (`--emit-layout`), `Expr::Member` packed_align (E0833), debug info members, lowering `named_body`
  stand-ins / markers + `set_packed` access align. Not packed: max(natural, raise). Native + MSVC
  `c struct`: max(min(natural, cap), raise). Itanium `c struct` (abi != msvc) with `packed(N)`:
  min(max(natural, raise), N) (clang ItaniumRecordLayoutBuilder: MaxFieldAlignment overrides the
  aligned attribute); bare `packed` keeps the raise (L13). Registry: packed effective on `c struct`.
- Probed with clang (C mode, 6 triples): no MSVC size rounding to the pack value when a field has
  `__declspec(align)` (C++-only quirk not hit); record `aligned(8)` + pack(2) raises the record on both.
  MSVC ignores `pack(N)` above the pointer size: no layout effect on the 6 64-bit profiles (no type
  with natural align > 8 except i128 = 16, and pack(16) caps nothing), so not modelled.
- Tests: `test_layout_c_packed_vs_clang` (9 twins: L13, Lb, pack 1 / 2 / 4 with raises, bare packed
  with raise + f64 array, record align + pack, nested in a plain c struct; size_of / align_of /
  offset_of static_asserts = clang under `check --target` for all 6 profiles; windows vs linux L13
  pinned 24/8/b@8 vs 12/2/b@2; `&l.b` ok on windows-x64, E0833 on linux-x64; host run O0 + O2 with
  `&raw` offsets = clang host answers). Registry / c struct reject rows for packed c struct removed.
  Manual ch. 14 `### Packed c struct` (run doctest, target-independent asserts).
- Left (hardening-debt.md H3.2b rows): L14 by-value C round trip (no `extern C` in tree), Linux run
  (WSL mirror) of the twins, MSVC required alignment through nested types.

### H3.3a slice 1 (branch `h3-3a-bits`)
- Engine: `layout::c_struct_places(record, field layouts, target)` -> `{whole, fields[{byte_offset,
  bit_offset, bit_width}]}` (src/layout.cpp). Itanium = clang `LayoutBitField` (start at the next
  aligned unit of the declared type when `bits % unit + W > type bits`); MSVC = clang
  `layoutBitField` (join the open unit only with the same declared size and room, else a new unit
  at the type's alignment). Sites: checker `measure_layout`, `layout_report` (`--emit-layout` adds
  `bit_offset` / `bit_width`), `offset_path` (bitfield parent -> engine byte offset; a bitfield
  -> E0834), Plain rule (D811), debug info members (bit offsets), lowering `named_body` (D810).
- Checker `check_bitfield` (decl pass, before `c_compatible`): E0842 non-integer (L8) / W = 0 or
  > width / bool W != 1 (L20); native struct -> E0901 "(H3.3b)"; c union -> E0801; packed -> D812.
  Parser + const fold no longer range-check bits (E0802 only for a non-literal). Registry: bits
  effective on Field.
- Tests: `test_layout_bitfields_vs_clang` (6 twins: L16, L17, mixed whole + bits incl. 40-bit u64,
  signed, type-change straddle, record align 16; size / align / offset_of static_asserts = clang
  for 6 profiles; `--emit-layout` bit places = `clang -Xclang -fdump-record-layouts` per field;
  L16 pinned linux 4 vs windows 8; rejects L8 / L19 offset_of / L20 / native / c union / packed /
  slice-2 E0901; host run O0 + O2: Plain bitfield record bitcast + by-value pass; E0832 padding
  bits). Registry rows updated. Manual ch. 14 `## Bitfields` (run doctest), ch. 13 E0842.
- Left = slice 2 (D810): read (shift / mask / sign-extend) + write RMW lowering, compound assign,
  initializers, E0833 on `&` / `&mut` / `&raw` of a bitfield (L19), P0004 / constant E0842 (L18),
  L15 (`c enum` not in tree: E0901).

### H3.3a slice 2 (branch `h3-3a2-bits`)
- First commit = slice 1 review BUG: debug info members carry `bit_size` + storage-unit offset
  (`LLVMDIBuilderCreateBitFieldMemberType`; DW_AT_bit_size / CodeView LF_BITFIELD);
  `debug-info-names` checks a bitfield record (source written at test time: the Crux formatter
  twin has no `@` attributes yet, debt row) in the PDB / DWARF.
- Lowering: `IrTypes::set_bits` (types.cpp, next to set_packed) records each field's engine
  `{shape, byte_offset, bit_offset, width, signed}`; `FunctionBuilder::field` = `gep i8` to the
  byte, a bitfield `Addr` carries `bit_offset` / `bit_width` / `bit_signed`; `load` / `store`
  route bitfield places to `bit_load` (load covering `iN`, lshr, trunc, sext / zext) and
  `bit_store` (trunc, zext, shl, RMW with `keep_mask` decimal constant). Every path that loads /
  stores a place (assign, compound `PlaceValue`, `into`, rvalue base `field(e)`) works unchanged.
  `Backend::bit_range` (P0004: trunc + extend back != value) before assign / `into` stores.
  Initializers of a bitfield record `zero(dest)` first (D813). `nominal_contains_array` true for
  bitfield records -> Indirect passing (the `{iA, [n x i8]}` body has no leaves; 16-byte `Sg`
  crashed `let` without it).
- Checker: E0901 stubs gone; `Expr::bit_width` set on a Member of a bitfield field;
  `refuse_bitfield_borrow` E0833 from `refuse_packed_borrow` (`&` / `&mut` / receiver / slice)
  + `&raw`; `bit_constant` E0842 "constant N does not fit bitfield T bits(W) (range a to b)" for
  assign + initializer constants.
- Tests: `test_layout_bitfields_access` (byte image of 6 C_BITS_TWINS records = clang -O2 folded
  `union { struct; bytes }` after memset + stores, host x64; field reads back; writes keep
  neighbours; compound; signed min / max; rvalue base; P0004 assign + compound; E0842 x3, E0833
  `&` / `&mut` / `&raw`; whole field of a bitfield record borrows), O0 + O2. Manual ch. 14
  `## Bitfields` example now writes fields (doctest), ch. 13 E0833 / E0842 rows.
- Left: L15 `c enum` bitfields (no `c enum` yet), native / packed bitfields, C round trip (H3.3b).

### H3.3b (branch `h3-3b-native-bits`)
- Checker `check_bitfield`: native-struct E0901 and packed E0901 (D812) gone. Every site already
  keyed on `layout::has_bitfields(record)`, not `c_layout`, so native records take the same
  `c_struct_places` path (D-C58, one code path). Engine: Itanium skips the straddle pad when the
  record has any pack (D814); MSVC unchanged (capped alignment already matched clang).
- Tests: `C_BITS_TWINS` + PageEntry (spec section 15 verbatim), VkAsi (`VkAccelerationStructureInstanceKHR`,
  transform as `c struct VkTm{m:f32[12]}`, 24 + 8 bit fields, u64 ref), native `Nb` (mixed + `bool`
  bits(1)), packed `Pa` / `Pb` (`packed(2)`) / native packed `Np`: size / align / offset_of + clang
  dump bit places on 6 profiles; host byte image (clang -O2 fold, now 64 bytes) + read-back O0 + O2.
  `C_BITS_VALUES` tuples = (crux, C[, no compare]) for the struct-valued transform. Load-proof:
  dropping the packed skip fails linux-x64. Manual ch. 14 `## Bitfields` native + packed text and a
  native `Pixel` + `PageEntry` run doctest.
- Left (hardening-debt.md H3.3b rows): L21 C read / write both directions (no `extern C`), L15
  (`c enum` not in tree), Linux / arm64 run of the byte image (G4 / HX).

### H3.4a (branch `h3-4a-gpu`)
- `src/layout.cpp` `gpu_check` (`GpuChecker`): walks the c struct with the engine rule (`field_layout` +
  align-up, same as `layout_report`), maps each field (D-C60: 2 / 4 / 8-byte scalars, `@layout::vec T[2..4]` =
  vecN align 2s / 4s / 4s (scalar: s), arrays align = element (std140 round 16), stride = size rounded to
  it, nested `c struct` = max member align (std140 16), size rounded) and fails E0841 on: offset not a
  multiple of the base align, vector straddle (std140 / std430), CPU element stride != GPU stride, a member
  below the end-of-aggregate floor (`align_up(off + size, align)` after a struct / array), bitfields,
  non-GPU types. Nested records walk once per use. Called from the checker `layouts()` pass after all
  nominal layouts (`each` = recovery). `gpu_field_check` runs in the field pass before E0609: `@layout::vec`
  shape E0802 (L23c), `bool` E0841 (L25).
- Registry: `gpu` effective on `c struct`, `hlsl_cbuffer` refused in `Parser::attach_builtins` (E0901
  "(H3.4b)"), `vec` effective on `GpuField` (parser passes it for fields of a gpu record), `cb_element` ->
  "(H3.4b)". `capabilities` lists gpu + vec effective.
- Tests: `test_layout_gpu_rules` (L22-L26 accept / reject with message text, padding floor, pointer,
  bitfield), `test_gpu_layout_fixtures` (13 cases from `tests/fixtures/gpu_layout/cases.json`: generated
  `static_assert(offset_of)` per reflected member + `size_of<elem>() == stride`; ok cases check clean,
  E0841 cases also fail E0835 with the directives stripped). Manual ch. 14 `## GPU layouts` + doctest,
  ch. 13 E0841 row.
- Left (hardening-debt.md H3.4a rows): matrices / arrays of vectors not mapped, nested-record errors point
  into the inner record with the outer name, `distinct` fields refused, no Linux run of the fixture script.
