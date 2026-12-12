# 03 — Capabilities, compiler knowledge of std, trusted contracts

Scope (user prompt §7, §9): structural capabilities (Copy, Transfer, Share, Plain, ReloadSafe, borrowed-ness,
destruction, linear, layout; proposed Owned / NoDrop / Zeroable / Unpin / Sized); where each is computed and
duplicated; unified memoized model; audit of every place compiler knows std (A/B/C/D); trusted contracts +
provenance; `impl unsafe` + `unsafe {}` counts and audit grouping.
Base: cairn `16a3fbaf5` (worktree), prebuilt `build-release/clynxc.exe`. Directive applied: breaking changes
allowed → migration = work item, never reason to keep worse design.
Probes: `C:/repos/tmp/lang-review/capabilities/p0N-*` (one dir each). Line numbers = `src/checker.cpp` unless named.

## 0. Probe ledger

| probe | what | result |
|---|---|---|
| p01-fake-std-memory | user entry unit `module std::memory::core;` declares own `InteriorMut<T>{value:T}`, passes `&m` to `fn takes_share<T: Share>` | E0863 "is InteriorMut" in both frontends → non-std type gets InteriorMut capability by module name |
| p02-fake-uninit/drop.cx | user `module std::memory::core;` declares `Uninit<T>{v:T}` holding `Guard` whose `drop fn` calls `exit(7)` | **exit 0** (destructor skipped = `never_drops` privilege gained). Control `module probe;` (p02 ctl2) → exit 7. **Sealing hole confirmed.** |
| p03-unsafe-audit | scan `impl unsafe` + `unsafe {` in std + consumers, heuristic classes | counts §8 |
| p04-redundant/probe.cx | user copies of std types' field lists, *no* opt-in, checked against `T: Share/Transfer/ReloadSafe` | FixedBitSet-like, Store Handle, PgConn, TdsConn pass structurally → std `impl unsafe` lines redundant; MySqlConn **fails** (raw `u8*` in `CompressCodecBox`) → SAFETY comment `sql/mysql/conn.cx:660` false |
| p05-std-knowledge | regex scan of compiler sources for std names/modules/annotations; `classify.py` A/B/C/D | 725 token sites, §6 |
| p07-mainthread | `need<T: Transfer>(&MainThread<u32>)` | E0863 via `value: InteriorMut<u32>` → InteriorMut kills Transfer too |
| p06-marker-blowup | diamond DAG `S{i}{a:(own S{i-1})?; b:(own S{i-1})?}`, `need<T: Share>(&S{n})` | **2^n check time**: n=16 0.17 s, 20 0.83 s, 22 3.35 s, 24 12.83 s; no-bound control 0.12 s flat; both frontends (cxx 3.05 s / crux 3.14 s at n=22); Transfer same |

Measure command (p06): `clynxc.exe check g_Share_<n>.cx --no-daemon`, wall time via PowerShell `Measure-Command`.

## 1. Capability inventory (current)

`TypeTraits` bitset `src/crux.hpp:499-529`: copyable, cleanup, destructor, enumeration, results, parametric,
never_drops, interior_root / interior, borrows / mutable_borrows, loan_drop, linear_root / linear,
released_linear. Markers + Plain are **not** in it: recomputed per query.

| capability | user syntax | computed where | composition | memo |
|---|---|---|---|---|
| Copy | none (inferred); spec §5 "Copy and move": marker interface, no conformance grants it | `traits()` 30416-30573 global do/while fixpoint over all units + instances + tuples; `Type::copyable` crux.hpp:1043; `type_facts` 6330 | struct/enum: all fields copyable, no destructor, not linear; arrays/optionals/tuples elementwise; `&T` copy, `&mut T` not; closures by capture via `apply_instance_overrides` 3694 | traits stored per nominal; type_facts memo |
| Drop / cleanup | `drop fn T(self: &mut T)` | `traits()` cleanup/destructor bits | any field cleanup → cleanup | yes |
| Linear | `linear struct`, `<linear T>` | `instance_linear_root` 3706, `drop_fn_releases` 3661 | field linear → linear; released_linear via consumer | yes |
| Share / Transfer / ReloadSafe | `impl unsafe Share;` (needs `///`, E0863/E0864), statement form `Mutex<T: Transfer> impl unsafe Share;` | `marker_rule` 1552-1748 coinductive walk; overrides `register_marker_overrides` 28608, `marker_needs` 28737 | `&T` needs T Share; `&mut T` same marker as T; raw ptr / interface object fail; fn ptr ok (ReloadSafe no); InteriorMut root fails Share+Transfer; ReloadSafe fails borrows + closures | **none** (fresh `MarkerOpen` set per call) |
| Plain | none (inferred, layout) | `plain_rule` 1244-1432 | no padding, no destructor, no union, ints/floats/arrays/padding-free SIMD; recomputes layout per call | none |
| ZeroValid | none | `zero_valid_failure` 1454 (`c_zeroed`) | per field | none |
| Interior | `InteriorMut<T>` (std) | `traits()` 30433 `is_memory_module(name) && name=="InteriorMut"` | propagates as `interior` | yes |
| NeverDrops | `Uninit<T>` (std) | 3979 `is_memory_module && name=="Uninit"` | root only | yes |
| Borrows (ref struct) | `ref struct`, `<ref T>` | traits borrows / mutable_borrows / loan_drop | field with loan → borrows | yes |
| Layout guarantees | `c struct`, `u struct`, `distinct` | layout code, `layout_text` build_cache.cpp:211 | — | per layout |

Negative markers: **no syntax**. std fakes them with phantom raw-ptr fields `not_share: (const u8*)?` (8 sites:
`sql/async_sql.cx:1139,2337,2910,3267,3374,4028,4164`, `task/reactor.cx:120` `local_only`) → field also kills
Transfer → type then needs `impl unsafe Transfer` = unsafe line written only to undo a hack.

Marker recognition by bare name: `marker_override` matches "Share"/"Transfer"/"ReloadSafe" unless shadowed
(`scope_item` 27416). OK (no privilege: still `unsafe`).

Side effect of InteriorMut rule: it fails Transfer too, not only Share. `std/thread.cx:576-577`
`MainThread<T>` "never Transfer" holds only because field `value: InteriorMut<T>` happens to kill Transfer
(p07: E0863 "is InteriorMut"). Intent rides on accidental structure → with `impl not Transfer` (C2) intent
explicit. (Rust: `UnsafeCell` is Send if T Send; Clynx stricter → every `Cell`-holding owner type needs
`impl unsafe Transfer`, part of the 101 Transfer opt-ins. Open Q1.)

## 2. Duplication (same fact, several implementations)

Copyable composition alone has ≥8 implementations:

| # | site | note |
|---|---|---|
| 1 | `Type::copyable` crux.hpp:1043 | per type form |
| 2 | `type_facts` 6342-6370 | memo layer, own composition |
| 3 | `settle_traits` 3665 | instances |
| 4 | `traits()` struct loop 30428 / enum loop 30469 | fixpoint |
| 5 | `make_instance` init ~4761 | instance seed |
| 6 | `apply_instance_overrides` 3694 | closure_once, async_fn |
| 7 | `src/program_import.cpp:1389-1410` tuple settle + `param_type_of` 1283 | **drift**: tuple settle omits results / released_linear / mutable_borrows / loan_drop bits |
| 8 | Clynx `compiler/src/check/declare.cx` `copyable` 20500, `settled_copyable` 14983/15094, `copy_reason` 20532 | port, punts (return 2) to C++ |

Markers / Plain / ZeroValid / Linear also ported in Clynx frontend with punts: `plain_leaf/record/nominal/size`
declare.cx:20605-20807, `plain_type_field` 2285, `zero_valid` 21273, `marker_leaf/part/nominal` 21341-21520,
`marker/marker_needs/marker_override` 3130-3376, linear 12604/12633/22850/23062/23209/23376; `body.cx`
`plain_type/plain_value/plain_bits` 12333/12340/22973, `type_needs_cleanup` 11855. Arena seal duplicated
(declare.cx:11189, 15849 via `c.u_std`). `copy_reason` exists twice (C++ + Clynx) → E0102 text can differ.
std_snapshot (`src/std_snapshot.cpp` ~105-145) serializes 15 TypeTraits bits + generic bound flags
(share/transfer/reload_safe 860-895) + unsafe opt-in flags (1792-1794); markers themselves recomputed on load.
LSP: uses checker output (9 std-name sites in `lsp/features_completion`), no own capability logic found.

Consequence: L2 parity families (frontend-diff 233 type diffs) partly = these ports disagreeing; every capability
rule change = ≥3 edits (C++, Clynx, snapshot) + test per frontend.

## C1. Copy

**Current.** Inferred; spec §5: Copy marker, no conformance grants; changing copyability = API change. E0102 with
`copy_reason`. Global fixpoint `traits()` (whole program, every check).
**Why.** No derive boilerplate; value semantics for POD.
**Friction.** (a) Copy implicit → adding private `String` field to pub struct silently breaks downstream copies
(API change invisible at decl). Fingerprint covers it (`interface_text` 33545 emits copyable) → rebuild correct,
but author not warned. (b) Global fixpoint → can't compute per unit; fights L4 incremental. (c) 8 implementations.
**Options.**
1. Keep inferred, fix plumbing (memo + one impl).
2. Inferred for private / module-local types; **pub types state it**: `pub copy struct P {x: f32; y: f32}`;
   checker verifies (E: "declared copy but field `name: String` is not") and non-declared pub type is never Copy
   outside its module. API contract explicit, local.
3. Rust-style `impl Copy` opt-in everywhere — boilerplate for every POD.
**Impact (2).** Safety same. Runtime none. Build time: removes global fixpoint for cross-module queries (decl
bit read from interface). Incremental: copyability = declared bit → private field edit can't flip downstream
verdict → fewer invalidations. Diags: error at decl, not at far use. Migration: tool adds `copy` to every pub
type currently inferred Copy (mechanical, fix-it).
**Rec: 2 + 1.** Class: improve inference + consolidate.

```
// now                                  // proposed
pub struct Vec2 { x: f32; y: f32; }     pub copy struct Vec2 { x: f32; y: f32; }
// add `tag: String` → far-away E0102     // add `tag: String` → E at decl: "copy struct field tag: String not copy"
```

## C2. Share / Transfer / ReloadSafe

**Current.** Structural auto-markers (`marker_rule` 1552-1748), opt-in `impl unsafe X` with mandatory `///`
SAFETY doc (E0863/E0864), dup E0418, conditional statement form with needs bits. No negative form.
**Why.** Thread-safety without annotations (Rust auto-trait model) — right default.
**Friction / evidence.**
- **Exponential check time** (p06): no memo + coinductive walk re-expands shared subterms → 2^n on DAG-shaped
  types. 24-level chain of two optional owning ptrs = 12.8 s for one bound. DoS for LSP on hostile / generated
  code; realistic deep generic nests (ASTs, `Result<Option<Box<...>>>` instances) pay polynomial waste.
- Redundant unsafe opt-ins verified (p04): `collection/fixed_bit_set.cx:15/18/21`, `collection/store.cx:116/119/122`,
  `sql/pg/conn.cx:6533/6535`, `sql/tds/conn.cx:155/157` → structural verdict already true. Each = unsafe audit
  surface with zero value. weft ~13 more with docs "only String/ArrayList/scalars" (likely same).
- **Wrong SAFETY comment** (p04): `sql/mysql/conn.cx:660` claims "contains only String, Secret, Duration,
  primitives, bool"; `MySqlConfig.compress_codec: CompressCodecBox?` holds `data: u8*`. Opt-in may still be
  right (codec owned uniquely?) but stated justification false → audit unanchored.
- Phantom `not_share` fields (8) → forced `impl unsafe Transfer`.
- Async op frames: markers checked before `async_transform` fills frame (see 04-async C4) → capability of
  closure / frame types must be computed from final captured slots.
**Options.**
1. Keep, add memo only.
2. **Memoized capability set per type (C9) + safe negative syntax** `impl not Share;` / `impl not Transfer;`
   (removes capability, safe, no doc needed) + lint **W: redundant `impl unsafe X`** (structural verdict already
   holds → error in std, warning elsewhere) + require `impl unsafe` SAFETY doc to name invariant class tag
   (`/// SAFETY(owner): ...`, classes §8).
3. Rust-identical `unsafe impl Send` + `PhantomData<*const ()>` — what std emulates today; worse.
**Impact (2).** Safety: fewer unsafe lines; negative markers safe (removing capability can't be unsound).
Runtime none. Build: O(types) not O(2^n). Incremental: capability bits in interface → stable. Diags: lint points
at redundant line; E0863 can print the path to the failing leaf (already partly). Migration: delete 10+ std
lines, 8 phantom fields → `impl not Share;`, re-tag 175 SAFETY docs (audit = L9.2 anyway).
**Rec: 2.** Class: consolidate + simplify syntax + fix (perf bug).

```
// now (sql/async_sql.cx)                     // proposed
pub struct Stmt { ...; not_share: (const u8*)?; }   pub struct Stmt { ...; }
/// SAFETY: ... uniquely owned                 Stmt impl not Share;
Stmt impl unsafe Transfer;                    // Transfer inferred, no unsafe line
```

## C3. Plain / ZeroValid / layout

**Current.** `plain_rule` layout-based (1244-1432), `zero_valid_failure` 1454; both recompute layout per call,
no memo; Clynx ports. Used by byte casts, `c_zeroed`, `std.memory` ops.
**Friction.** Same recomputation + port drift; no user way to *require* Plain at decl (silent loss when field
added); Zeroable not separable from Plain (a type with padding can still be zero-valid).
**Options.** 1 keep. 2 fold into capability set (C9) as two bits `plain`, `zero_valid`; pub decl form
`pub plain struct` (asserts, like `copy`). 3 user `impl unsafe Plain` — rejected: layout fact is computable.
**Rec: 2.** Zeroable = the `zero_valid` bit (no new syntax; bound `T: Zeroable` maps to it). Class: consolidate.

## C4. Linear / Drop / NoDrop

**Current.** `linear struct`, `<linear T>`; spec §9; `drop fn`; `Uninit<T>` = never_drops root recognized by
module name (hole, p02).
**Options.** NoDrop as user-visible capability ("type has no destructor, no cleanup") = negation of `cleanup`
bit → expose as bound `T: NoDrop` (needed by arena: today D959 check `f.fresh_loan && (needs_cleanup || ...)`
11723-11731 is special-cased to Arena.create; a bound would make it an ordinary signature
`create<ref T: NoDrop>`). **Rec:** expose `NoDrop` bound, compute from cleanup bit; remove fresh_loan-specific
E0102 branch. Class: generalize.

## C5. Owned (proposed)

28 std opt-ins (class C1 "unique owner raw ptr") are hand-written `ArrayList`/`Box`-like: struct holds `T*` it
uniquely owns → Share iff T Share, Transfer iff T Transfer. **Option:** std primitive `own_ptr<T>` / `Unique<T>`
(B-class intrinsic type whose markers = T's markers) → those 28 become structural, zero `impl unsafe`. Rust
`Unique<T>` precedent. **Rec:** add (std + 1 compiler rule in capability table). Class: move to std + generalize.

## C6. Unpin, Sized

- **Unpin:** async frames immovable story belongs to 04-async C3 (flow-based pinning). Capability model: one bit
  `immovable` (frame with self-borrow); no user-facing Unpin trait. Rec: internal bit only.
- **Sized:** every Clynx type sized except slice / str views (fat ptr, never by value). No dyn-sized values →
  no `?Sized` machinery needed. Rec: reject (§Rejected).

## C7. Borrowed-ness (ref struct)

Bits borrows / mutable_borrows / loan_drop computed in traits(). Fine; fold into C9 set. Tuple settle in
`program_import.cpp:1389-1410` drops mutable_borrows / loan_drop → **cross-module tuple of ref structs may lose
loan facts** (not probed to a miscompile; open Q2, add test).

## C8. Interface fingerprint

`interface_text` 33545 emits per type: copyable, cleanup, results, destructor, linear, ref, c, u, distinct, all
fields (private incl.) with types, conformances incl `unsafe` flag. So marker opt-ins covered; derived markers /
Plain / interior = derived from fields → private field edit = interface change for every importer (correct but
coarse). **Rec:** fingerprint = capability bitset + public API; private fields excluded once capabilities are
explicit bits (pub `copy`/`plain` declared, markers exported as computed bits). Private-field edit that keeps the
capability set → no downstream recheck (layout still in `layout_text` for codegen). Feeds L4.4 early cutoff.

## C9. Unified capability model (design)

**Goal.** One function, one table, both frontends, memoized, locally computable, bounded.

```
Caps = bitset {copy, cleanup, destructor, linear, never_drops, interior, borrows, mut_borrows, loan_drop,
               share, transfer, reload_safe, plain, zero_valid, immovable}
caps(type_id) -> Caps            // type_id = interned canonical instance id
```
- **Leaf table:** one row per type form (int, float, ptr, `&T`, `&mut T`, fn ptr, slice, array, optional, tuple,
  interface object, closure, async frame) → rule over component caps. Lives in one data file (e.g.
  `src/capabilities.def`) included by C++ and generated into Clynx (`compiler/src/check/caps_table.cx`) → no
  hand port.
- **Nominal:** `caps(S<args>) = meet(caps(fields)) ⊕ declared(S)` where declared = `impl unsafe X` (adds, needs
  bits over params), `impl not X` (removes), `copy`/`plain` assertions (checked), sealed lang-item roots
  (InteriorMut, Uninit, Atomic, Unique) selected by **item identity** not name.
- **Recursion:** greatest fixpoint per strongly-connected component of the type graph (Tarjan over field edges;
  coinductive = start all-true for markers, all-true for copy, iterate down). Each SCC computed once → O(V+E).
- **Memo:** per `type_id`, stored with instance; generics: compute on `S<T>` symbolically once as "caps =
  f(caps(T))" (monotone bit formula per param) → instance = evaluate formula, no walk. Bounded: formula size ≤
  bits × params.
- **No trait solver:** markers never come from user impls with arbitrary where-clauses; only declared adds with
  param-bit needs → bound check = bit test.
- **Interface:** caps + per-param formula exported in `interface_text` and std_snapshot (replace 15 TypeTraits bits
  + recompute); snapshot load = no marker walk.
- **Closures / async:** caps of closure = meet(capture caps); async frame caps computed after slot layout (04 C4
  option 2: signature-declared, body-checked).
**Which get user syntax:** `copy`, `plain` (pub assertion), `impl unsafe Share|Transfer|ReloadSafe`,
`impl not Share|Transfer|ReloadSafe|Copy`, bounds `T: Copy|Share|Transfer|ReloadSafe|Plain|Zeroable|NoDrop`.
Internal only: cleanup/destructor detail, interior, never_drops, borrows bits, immovable.
**Perf expectation:** p06 n=24 12.8 s → linear (~0.12 s baseline). Verify by rerun.

## 6. Compiler knowledge of std (audit)

Method: `p05-std-knowledge/scan.py` greps compiler sources (C++ `src/**`, Clynx `compiler/src/**`) for std
module strings, std item names in string compares, `crux_rt_` hooks, sealed annotations → `sites.tsv` (725 token
sites; one line can hold several names). `classify.py` maps keys → classes. Heuristic: token-level, includes
both frontends (each concept counted per frontend).

| class | meaning | token sites | distinct keys | top files |
|---|---|---|---|---|
| A fundamental | syntax desugars to std item (ops, `?`/Option/Result, slices, string/CStr literals, Fn*, for/Iterator, Range, async Poll/Context, Caller, PanicInfo, provenance checks `shipped_std`) | 268 | 71 | checker.cpp 110, declare.cx 58, parser.cpp 25, body.cx 15 |
| B intrinsic | compiler implements op: std.meta / reflect builtins, Atomic + MemoryOrder, memory ops, InteriorMut, Uninit, Simd, math.fast, hint, `@runtime::builtin`/`print`, allocate hooks, from_raw_parts | 352 | 66 | checker.cpp 137, const_eval.cpp 81, codegen/instances.cpp 57, body.cx 28 |
| C trusted contract | std Clynx code + compiler trusts unprovable invariant: Arena/ArenaList, Scope.start / Pool.scope, dylib symbol/load_table | 44 | 12 | checker.cpp 31, declare.cx 8, body.cx 3 |
| D ordinary library | removable: Flags/Hash sugar, fmt Handler, test, linalg, runtime hooks by import, vendor link table, const_constructors, Vec/Box hint text | 61 | 37 | modules.cpp 17, checker.cpp 14, llvm_sink 6, build_cache 5 |

Key path:line rows (representative; full list in sites.tsv):

| class | concept | site(s) | sealed by | proposed |
|---|---|---|---|---|
| A | operator interfaces std.ops | checker 4107-4140 | module name | lang_item id |
| A | Option/Result/Slice/StringView | many; `sealed_method_modules` 12122 / crux.hpp:3630 | module name | lang_item id |
| A | StringView/CStr/WStr literal types | `@runtime::lang_item` checker 26005 | shipped_std | keep |
| A | Caller | 585 `t.name == "std.source.Caller"` | name | lang_item |
| A | Poll/Context, Iterator | 17620, 17678 | module name | lang_item |
| A | PanicInfo | 26980 | name | lang_item |
| B | std.meta Field/Variant/Method/Type builtins | instances.cpp ~1111-1360, const_eval.cpp (82), checker | method-name strings ×3 files | one builtin id table, `@runtime::builtin` keyed |
| B | Atomic ops, MemoryOrder | `is_atomic_module` memory_ops.hpp, 4554, 14353 | **module name only** | builtin id |
| B | memory ops (19) | `memory_operations` memory_ops.hpp, `is_memory_module` :119 | **module name only** | builtin id |
| B | InteriorMut root | 30433 | **module name only** (p01) | lang_item, shipped_std |
| B | Uninit never_drops | 3979 | **module name only** (p02 hole) | lang_item, shipped_std |
| B | TypeId/LayoutId | 16404 | name | builtin |
| B | Simd | 5122 | name | lang_item |
| B | std.math.fast table | 7831 | module name | `@runtime::builtin` |
| B | AllocError | 19732 | name | lang_item |
| C | Arena.create/try_create fresh_loan, ArenaList.get carried_view, ArenaList.push store plan | 27133-27142, 26670-26675 | shipped_std+module+fn name | sealed contract (C10) |
| C | Scope.start / Pool.scope scoped_spawn / scope_entry | 26923-26951 | shipped_std+names | sealed contract |
| C | Library.symbol / load_table foreign_symbol / foreign_table | 27133-27142 | shipped_std+names | sealed contract |
| C | reflect_query | ~26950 | shipped_std+names | builtin |
| D | `@flags` Flags<E> | 17960 `module_name == "std.flags"` | module name | general derive / annotation |
| D | Hash auto for backed enums | 30083 std.hash | module name | general derive |
| D | fmt Handler | 19206 | module name | ordinary interface |
| D | std.test | 24127, 24870 | module name | `@test` annotation general |
| D | const_constructors Cell/Mutex/Once/Condvar/MainThread | 23517-23521 (D878 "until const fn") | name table | `const fn` |
| D | runtime hooks by import (std.env/io/thread/crash/os.signal) | build_cache.cpp:839-845, lowering/abi.cpp:691-695, fast_x64 2500-2517 | module name | `@runtime::hook("args")` on std decl |
| D | link libs per module (std.net.tcp→ws2_32, vendor libs) | modules.cpp:2356-2399 | module name | `@link("ws2_32")` on extern block |
| D | Vec/String/Box/Option hint names | 3888-3897 | text only | keep (diagnostic table) |
| D | layout_report skips std | 6279 | module | keep |

**Sealing finding.** Three recognition mechanisms coexist: (1) `shipped_std` provenance (modules.cpp:1091
`shipped_std_entry`: canonical path under CRUX_STDLIB_DIR + module name `std…`; `import std.*` always resolves to
std root, local shadow E0116 1061-1084) — sound; (2) sealed annotations `@runtime::builtin` (77 in std; E0801
outside std, 24100/24848), `lang_item`, `print` — sound; (3) **bare module-name checks** (`is_memory_module`,
`is_atomic_module`, `module_name == "std.flags"` …) — **unsound**: an entry unit naming itself
`module std::memory::core;` (allowed as long as it doesn't also import real std.memory.core → else E0112) gains
InteriorMut / Uninit semantics (p01, p02). Impact today: user can skip a destructor without `unsafe` (p02 →
leak, skipped side effect; not memory-unsafe by itself since Uninit content never read without unsafe, but
violates "no privilege by name" goal) and may get Atomic / memory-op intrinsic lowering on user fns with
matching names (not probed — open Q3). Fix: every recognition = `unit->shipped_std && item has lang_item/builtin id`.
Also: reserve `std` root for user `module` decls (E: "module std::… reserved") — one-line close of the class.

## C10. Trusted contracts + sealed allocation contract

### Inventory

| contract | invariant | why safe code can't establish | recognition | impl | violation → | tests (+ / −) |
|---|---|---|---|---|---|---|
| Arena.create / try_create fresh_loan | returned `&mut T` disjoint from every other live loan from same `&self`; lives ≤ arena borrow | `&self` → `&mut` needs aliasing proof over bump state in `Cell` | shipped_std + module std.memory.arena + fn name (27133-27142; Clynx declare.cx:11189/15849) | `stdlib/std/memory/arena.cx` create (transmute slot + `SliceMut.from_raw_parts_mut`) | aliased `&mut` → UB | + test_std_arena_fresh_loans 36659, chunks 36705, try_create sweep 36752; − same-shape user fn in `module std::memory::arena` stays E0204 (36659), destructor E0102 36795. **Missing:** guard that no `&self` method frees chunks (whole arena.cx = trust surface; `reset` must stay `&mut self`) |
| Arena no-destructor rule | T has no cleanup (D959) | arena never runs drops | special branch 11723-11731 | checker | leak / skipped drop | + 36795. Rec: becomes `T: NoDrop` bound |
| ArenaList.get carried_view, ArenaList.push store plan | element addresses stable while list borrowed (chunked, never moves) | address stability not expressible | names 26670-26675 | arena.cx ArenaList | dangling ref | + test_arena_list_ref 10643; − missing (user ArenaList-named fn) |
| sealed_carrier (Arena.create/try_create, ArenaList.get, std.meta Field.*) | loan carried through returned ref | — | names 26670 | std | dangling | partial |
| Scope.start / Pool.scope scoped_spawn / scope_entry | scope joins all spawned before return → borrows outlive threads | join-before-return = control-flow property of std impl | names 26923-26951 | std/thread.cx, std/jobs.cx | use-after-free across threads | + scoped tests; − user `Scope.start` shape missing |
| Library.symbol / load_table | symbol ptr valid while Library alive; fn type matches | foreign ABI | names 27133-27142 | std/dylib | crash | partial |
| InteriorMut | only `&` mutation path; kills Share/Transfer | primitive | **module name** 30433 | memory/core.cx:175 | data race | − p01 shows spoof → missing negative test |
| Uninit | never drops content | primitive | **module name** 3979 | memory/core.cx:137 | leak / double drop | − p02 spoof works → missing |
| Atomic + MemoryOrder | atomic lowering | intrinsic | **module name** | std/atomic | race | − missing |
| `impl unsafe Share/Transfer/ReloadSafe` (175) | type-specific sync / ownership | not structural | `unsafe` keyword + `///` doc | each type | data race | L9.2 |
| `pub(std)` / is_std_only 565 | std-internal API | — | shipped_std | — | — | ok |
| const_constructors | const-init of Cell/Mutex/… | no const fn | name table 23517 | — | — | D |

### Sealed allocation contract (arena / pool / slab / region)

Problem: fresh-loan privilege hard-wired to 3 fn names; pools / slabs / regions in std or first-party packages
can't get it; user arenas impossible without `unsafe` returning `&mut` (no checker help).

**Option A (keep names).** Each new allocator = compiler edit. Rejected: grows C class, no provenance story.
**Option B: sealed `unsafe interface` with compiler-understood signature.**
```
// std/memory/region.cx (shipped std only)
@runtime::lang_item("region")
pub unsafe interface Region {
    /// Returns storage disjoint from every other live allocation of `self`; valid until `&mut self` use.
    unsafe fn alloc_slot<ref T: NoDrop>(self: &Self) -> &mut Uninit<T>;
}
pub fn create<ref R: Region, ref T: NoDrop>(r: &R, value: T) -> &mut T  // safe, fresh_loan by lang_item
```
Rules: `fresh_loan` recognized only on the lang_item `create` (identity, shipped_std); implementing `Region` =
`impl unsafe Region` (audited like markers, SAFETY(alloc) tag); the trusted part shrinks to one function per
allocator (`alloc_slot`) + the rule "no `&self` method may invalidate slots" stated in the interface doc and
tested by a fuzz test per impl. Pools / slabs / packages implement it with `unsafe` (same trust level as
`impl unsafe Share`) — no compiler edit, no name match.
**Option C: region types in type system** (lifetimes per allocation, Cyclone). Too big; rejected.
**Rec: B.** Arena, ArenaList (via `Region` + `StableList` contract), jobs/thread scope (`@lang_item("scope")`)
same pattern: compiler knows one lang item per *contract shape*, never per std type name.

### Provenance rule (normative proposal)

1. Privilege source = item identity: decl inside unit with `shipped_std` (path under CRUX_STDLIB_DIR **and**
   module `std…`) **and** carrying a sealed annotation (`@runtime::lang_item(id)` / `@runtime::builtin(id)`).
2. Sealed annotations outside shipped std = error (exists: E0801) — extend to `lang_item`.
3. User `module std::…` = error (closes p01/p02 class even before 4).
4. Every compiler check by name / module string replaced by lookup `lang_items[id] == decl` (table filled at std
   load, snapshot carries it). Grep gate test: no `module_name ==` / `is_memory_module` / `name == "<StdType>"`
   string compares in checker except the lang_item table builder (CI test greps sources).
5. Matching signatures never confer anything (negative test per contract: same-shape user fn → normal rules).

## 8. `impl unsafe` + `unsafe {}` audit grouping

Counts (std, `stdlib/std`, p03 scripts): `impl unsafe` marker lines **175** (Transfer 101, Share 60, ReloadSafe
15; raw grep 176 incl 1 doc-comment false positive `h2.cx:1440`). `unsafe {` blocks **1798**; `unsafe fn` 101;
`extern "C" fn` 958; `@runtime::builtin` 77. SAFETY comment near block: 356 / 1798 (**20%**).
Consumers: clynx-packages 115 opt-ins (weft 84, rhift 31) / 6383 unsafe blocks; ProjectThoth 16 / 80; veyl 0 / 585.

Marker opt-ins by invariant class (heuristic, doc keywords; C7 = needs human):

| class | meaning | count | std audit test |
|---|---|---|---|
| M1 owner | unique-owner raw ptr (ArrayList/Box-like) | 28 | replace by `Unique<T>` (C5) → 0 |
| M2 immutable | read-only after construction | 31 | Share test with interior-mut element must fail |
| M3 sync | lock / atomic guarded | 41 | stress test cross-thread, non-Transfer T compile-fail |
| M4 handle | OS / FFI handle | 24 | doc names OS thread-safety guarantee |
| M5 confined | thread-confined | 1 | — |
| M6 carried | carries param's markers | 2 | conditional form check |
| M7 unclear | doc doesn't say | 49 | human audit first |

Unsafe blocks by invariant class (heuristic): I1 FFI call 1139 (63%), I8 unsafe-fn call 215, I3 punning /
transmute 186, I5 raw ptr read/write 126, I9 other 66, I4 from_raw_parts 50, I2 uninit 13, I7 alloc 3. By area:
net 297, sys 244, collection 240, crypto 209, http 153, sql 152.
**Audit proposal (refines L9.2 / L9.4):** require tagged SAFETY doc `/// SAFETY(<class>): …` on every
`impl unsafe` and `unsafe {}` (lint, std = error); class list fixed (owner, immutable, sync, handle, confined,
carried, ffi, init, pun, raw-rw, parts, alloc); per-class checklist + one test template; audit progress =
count per class tagged + reviewed. FFI blocks (63%) → mostly mechanical: wrapper generator / `extern` safe
signatures (`extern "C" safe fn` for pure-value C fns) would drop large share of I1.

## Ranked top findings

1. **Exponential marker check** (p06): `marker_rule` no memo → 2^n; 12.8 s at n=24; both frontends. Perf + LSP DoS.
2. **Unsealed std recognition by module name**: user `module std::memory::core;` gains Uninit never-drop (p02 run
   exit 0 vs 7) + InteriorMut (p01). Violates "no privilege by name". 13 `is_memory_module` + 9
   `is_atomic_module` + other module-string sites.
3. **Capability logic implemented ≥8× (Copy) + Clynx ports of every marker / plain / linear rule** + snapshot
   partial; tuple-settle drift in `program_import.cpp:1389-1410`. Root of parity families.
4. **Redundant / wrong unsafe opt-ins**: ≥10 std `impl unsafe` lines structurally redundant (p04); MySql SAFETY
   doc false; only 20% unsafe blocks have SAFETY comment; 49 opt-ins with unclear justification.
5. **No negative marker syntax** → phantom raw-ptr fields → forced extra `impl unsafe Transfer`.
6. **Trusted contracts keyed by fn names** (fresh_loan etc.); no generic allocation contract; arena trust surface
   = whole module, no guard test.
7. Implicit pub Copy / Plain → API breaks invisible at decl; capability not in interface as declared fact.
8. D-class std knowledge (61 sites) = removable compiler special cases (hooks, link table, Flags/Hash, const ctors).

## Proposed roadmap tasks

**LC1 — memoized capability set (fixes finding 1, 3).**
Objective: one `caps(type_id)` with SCC fixpoint + per-generic formula; replaces marker_rule / plain_rule /
zero_valid / traits() copy loops / type_facts / program_import tuple settle. Files: new `src/capabilities.{hpp,cpp}`
+ `capabilities.def`, checker.cpp (1244-1748, 3661-3706, 6330, 30416-30573), program_import.cpp 1283/1389,
std_snapshot.cpp, Clynx `compiler/src/check/declare.cx` / `body.cx` (generated table). Steps: (1) design note
[structural capabilities](../structural-capabilities.md); (2) C++ impl behind same answers, diff harness over std + tests (verdict
equality per type); (3) switch C++; (4) generate Clynx table, delete ports; (5) snapshot carries caps.
Tests: p06 diamond n=24 < 0.3 s (perf gate), tuple-of-ref-struct cross-module, every existing marker test.
Accept: zero verdict diffs over std + test corpus; p06 linear. Deps: L0. Risk: medium (coinductive semantics
must match: start-true greatest fixpoint).
**LC2 — seal std recognition (finding 2).** Objective: provenance rule §C10. Files: modules.cpp (reserve `std`
root), memory_ops.hpp, checker.cpp module-string sites, annotations.cpp, std decls gain `@runtime::lang_item`.
Tests: p01, p02 as compile errors (user `module std::…` → E new); grep gate test; per lang item negative
same-shape test. Accept: grep gate green, no string module compares outside lang table. Deps: L0. Risk: low.
→ fold into L9.1.
**LC3 — negative markers + redundant-opt-in lint (findings 4, 5).** `impl not X;` syntax both frontends; lint
redundant `impl unsafe X` (error in std); migrate 8 phantom fields, delete redundant lines, fix MySql doc.
Tests: `impl not Share` then `T: Share` → E0863 with "opted out at …"; redundant lint fires on Bits copy.
Deps: LC1 (lint uses structural verdict). Risk: low.
**LC4 — tagged SAFETY audit (finding 4).** `SAFETY(<class>)` lint; tag all 175 opt-ins + 1798 blocks in std;
`Unique<T>` primitive removes M1 (28). Merges into L9.2 / L9.4. Deps: LC3. Risk: low, large volume (mechanical
+ human for M7 49).
**LC5 — sealed contract shapes (finding 6).** `Region` unsafe interface + lang_item `create`, `NoDrop` bound,
scope / dylib contracts via lang_item ids; delete name-keyed fresh_loan / scoped_spawn tables. Tests: existing
arena suite + user pool implementing Region (positive) + same-shape non-lang fn (negative) + "no `&self` free"
fuzz per impl. Deps: LC2, LC1 (NoDrop bit). Risk: medium (borrow-checker integration).
**LC6 — explicit pub capabilities (finding 7).** `copy` / `plain` on pub types, fingerprint = caps not private
fields. Deps: LC1; feeds L4.4. Risk: low; migration fix-it (L11).
**LC7 — D-class removal (finding 8).** `@runtime::hook`, `@link`, const fn for const_constructors, general
derive for Flags/Hash. Deps: none (each independent). Risk: low.

**L rows that change:** L9.1 (ledger → LC2 + LC5: inventory table above = seed; add provenance rule + grep gate),
L9.2 (161 → 175; class grouping §8; redundant-lint + `Unique<T>` first shrink set), L9.4 (classes fixed list,
SAFETY tag lint), L2.1/L2.2 (capability ports = one parity family; LC1 deletes it), L4.4 (caps in fingerprint),
L1.1 unaffected, L10 step 4 (immovable bit lives in caps set; 04-async C4 fix uses LC1). New rows LC1, LC3,
LC6, LC7 under L (suggest L12 "capabilities"). L11 entries: `impl not`, `copy`/`plain` on pub, `std` module root
reserved, phantom field removal.

## Open questions

Q1 InteriorMut kills Transfer (Clynx) vs Rust `UnsafeCell: Send if T: Send`. Rust rule = sound (moving
unique owner moves the cell) and would delete many `impl unsafe Transfer` lines on Cell-holding owners
(e.g. Arena). Count not measured; candidate for LC1 rule change + explicit `impl not Transfer` where
thread-affinity is the intent (MainThread, reactor `local_only`). Needs soundness review: shared `&InteriorMut`
across move impossible since move requires no live loans.
Q2 tuple settle drift: does a cross-module tuple of ref structs lose loan_drop → missed E0902? Needs probe.
Q3 does a user `module std::atomic;` fn named like an atomic op get intrinsic lowering? (not probed).
Q4 Copy explicit for pub types: also for generic pub types (`pub copy struct P<T>` = copy iff T copy) — formula
or require bound?

## Rejected ideas

- User `impl unsafe Plain` / `impl Copy` opt-in: layout / copy facts are computable; opt-in adds unsound or
  boilerplate surface.
- Rust auto-trait leakage through async bodies (see 04 C4): body → interface edge, breaks incremental.
- `?Sized` / Sized trait: Clynx has no unsized by-value types.
- User-visible Unpin trait: pinning handled by compiler-tracked immovable frames (04 C3), bit stays internal.
- Region / lifetime types (Cyclone-style) for allocators: large type-system cost; sealed `Region` contract covers
  arenas / pools / slabs with one audited unsafe fn each.
- Keeping name-keyed contract tables "because std is trusted anyway": std path provenance sound but name checks
  without provenance proven spoofable (p02); and tables block package allocators.
- General trait solver for markers: needless; declared adds with param-bit needs are enough and stay O(1) per check.
