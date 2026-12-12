# 07 — Concept inventory, diagnostics, docs (lang review 2026-12-11)

Scope: user prompt §3 (concept inventory), §15 (diagnostics + LSP), §16 (docs / capabilities / naming / std doc
test). Base: cairn `16a3fbaf5`; probes with prebuilt `build-release/clynxc.exe` (Dec 10 22:51) + `clynx.exe`
(Dec 8; project tool, older; used only for `capabilities` / `explain`). Probes: `C:/repos/tmp/lang-review/inventory/`
(`diag/` 18 probes + `run.sh` + `tally.py`, `caps/` claim probes, `stddoc/` doc-test replication + `bucket.py`,
`footprint.py`, `usage.py`, `docrefs.py`). Directive applied: breaking changes allowed, migration = work item only.

Notation: "proxy files/lines" = grep footprint over `src/**` + `compiler/src/**` (264,741 lines, 228 files;
`footprint.py`) — a touch-count signal, not exact LOC. "Use" = occurrences in std / all consumers (`usage.py`;
std 239k lines, packages 334k, vortex 4.1M incl. vendored bindings, rhift 184k, veyl 89k, thoth 55k).

---

## 1. Concept map

Two structural facts dominate every row below:

- **Every concept is implemented twice**: C++ checker (`src/checker.cpp` 34,594 + `src/borrowing.cpp` 9,693 +
  `src/parser.cpp` 6,242) and Clynx shadow frontend (`compiler/src/check/body.cx` 28,076 + `declare.cx` 24,885 +
  `borrow/flow.cx` 11,209 + `syntax/grammar.cx` 7,299), plus bridge `src/frontend_cx/*`, LSP text scans
  (`src/lsp/*` 12,486), formatter, lowering (29k). **User decision 2026-12-11 (roadmap L0.4): Clynx self-hosted
  frontend retired** → classify `compiler/`, `src/frontend_cx/`, `--frontend=` flag, frontend-diff tooling,
  `cruxc0` bootstrap = **remove**. Post-removal a concept's cost = 1 checker + LSP + docs; the ~100k-line shadow
  (79k `.cx` + bridge) leaves; L2 parity rows become moot. Proxy footprints below still count both trees (read
  as upper bound). Inventory (§5.4) targets the C++ frontend only.
- **Reserved words 47** (`src/parser.cpp:24-33` `reserved_word`) + **≥ 35 contextual words** the parser matches by
  text (`ref`, `linear`, `wraps`, `reflect`, `c`, `union`, `opaque`, `gen`, `yield`, `test`, `bench`, `params`,
  `from`, `ok`, `err`, `in`, `raw`, `thread_local`, `static_assert`, `errdefer` (hint only), `embed*`, `profile`,
  `feature`, `build`, `pkg`, ABI words `cdecl/stdcall/fastcall/thiscall/interrupt`…) + **23 built-in annotations**
  (`src/annotations.cpp` table) in 8 namespaces. Reserved-but-unimplemented: `tasks`, `spawn` (E0901, probe
  `diag/p12`). Reserved-but-legacy: `public` (spec §4 "not an alternative spelling"), `impl` block form.

### 1.1 Fundamental (cannot be derived; keep)

| Concept | Syntax | Guarantee / enforcing site | Proxy footprint | Use std / consumers | RT cost | Build cost | Notes / overlap | Class |
|---|---|---|---|---|---|---|---|---|
| Modules + imports | `module a::b;` `import x::Y as Z;` `pub import`, grouped `{}` | no glob, no implicit search (spec §4); `src/modules.cpp`, `resolution.cpp` | high | all | 0 | per-module cache | `pub import` of module = E0901 (`diag/p18`) | keep; finish module re-export |
| Bindings | `let` / `var`, params `var x:` | no shadow in block; init before use | — | all | 0 | 0 | `let owner: own T` ≠ mutable borrow: extra rule | keep |
| Functions | `fn`, `Type.method`, `=> expr` body | no overloads; explicit return type | — | `=>` 4.7k std | 0 | 0 | `fn` keyword = decl + closure literal + fn type + `new fn` (4 roles) | keep |
| Structs / enums | `struct`, `enum` (tagged), `.variant` | all fields init (spec §4); exhaustive match | match/enum 93 files | all | 0 | 0 | optional `match` unsupported (`caps/claims.cx` E0003) | keep; add optional match |
| Scalars + checked arith | `i8..i128`, `as` | traps in all profiles (spec §1.4) | — | `as` 100k vortex | check cost | 0 | `i128` works (`diag/p15` → 42) | keep |
| References | `&T` `&mut T` `&raw` | aliasing XOR mutation; `borrowing.cpp` / `borrow/flow.cx` | borrow core ~21k lines ×2 | — | 0 | dominant check cost (L4) | — | keep |
| Ownership + move | `own T`, `new T {}`, `move x` | no use-after-move (E0203); explicit transfer (E0205) | move 12 files | `move` 91k vortex, 6.1k std | 0 | flow-sensitive | `move` 3 roles (expr, `[move x]` capture, `new fn [move]`); `discard s` of owned value needs `discard move s` (E0205, `diag/p02`) | keep; see §2 |
| Optionals | `T?`, `null`, `??`, `if let` | no null deref | 149 files | all | tag | 0 | — | keep |
| Errors | `fails E`, `try`, `ok()/err()`, `wraps` | result obligation (unhandled = error) | 54 files | `fails` 4.8k std, `try` 24k vortex | tag | 0 | `try` 3 roles: propagate, `try new` (fallible alloc), `try_` method prefix | keep |
| Interfaces + generics | `interface`, `T impl I;`, `<T: I>`, assoc types | static dispatch default; `&I` vtable explicit | interfaces 61 files / 2.5k lines; generics 65 / 2.3k | impl 1.1k vortex | mono | instance re-check (L4) | `impl` statement + legacy block keyword | keep |
| `unsafe` + raw ptr | `unsafe {}`, `T*`, `&raw` | raw deref only in unsafe (T1) | 44 files | 13.8k vortex, 11.9k rhift (FFI) | 0 | 0 | — | keep |
| Control flow | `if while for break continue match` | `if` expr nested-control E0901 | — | all | 0 | 0 | — | keep |

### 1.2 Derived (expressible from fundamentals + a rule)

| Concept | Syntax | Why it exists | Proxy | Use std / pkgs / vortex | Necessity | Simplification / replaceable-by | Class |
|---|---|---|---|---|---|---|---|
| Borrowed aggregates | `ref struct`, `ref enum` | only legal home of borrowed fields (spec §6 "Borrowed structs") | 21 files / 252 | 203 / 71 / 185 | high (iterators, views) | README still says "unsupported" | keep; fix docs |
| Returned-borrow origin | `: &T from a`, `from a, b`, `from self.f` | explicit contract when >1 borrowed input | 20 / 125 | 816 / 275 / 1271 | high | inferred for 1 input; LSP inlay shows inferred `from` (`features_hints.cpp:273`). Errors don't suggest list form (`diag/p17`) | keep; improve diag |
| Field-scoped receiver views | `self: &mut T.{a, &b}` | disjoint field borrows through methods (D-C118 GE.2) | 14 / 181 | **0 / 0 / 0 published** | inference used intra-module only | published form has **zero** users anywhere (`usage.py`, regex + manual grep); cross-module = whole `self` (`diag/p06` E0202) | redesign: export inferred view in summary (see 02/03 investigators); drop published syntax or auto-publish |
| Linear types | `linear struct/enum`, `<linear T>` | must-consume (txn, join handles) | 27 / 425 | 12 / 36 / 36 decl; `<linear T>` 60 std | medium | same opt-in-prefix pattern as `ref` | keep; unify capability spelling §2.2 |
| Destructors | `drop fn T.drop(self: &mut T)` | deterministic cleanup | 45 / 364 | — | high | — | keep |
| `defer` | `defer call;` | scoped cleanup | 21 / 73 | **3 / 1 / 6** | low (drop + linear cover it) | `defer` used 10× in 4.6M lines; no `errdefer` (diag note) | keep (cheap) or move to "rare" docs; don't extend |
| Closures | `fn (x) => ..`, `[move x]`, `own Fn`, `Fn/FnMut/FnOnce`, `&Fn` | callbacks, no hidden alloc (boxing = `new fn`) | 61 / 1087 | `[move` 44 / 348 / 250 | high | 5-row callback taxonomy; L7.6 table | keep; docs table |
| async | `async fn`, `await` | state machines, library executors | 31 / 195 + `async_transform.cpp` 991 | 165 / 17 / 17 | medium | E0209 conservative; soundness bug L10.0 | see 05 async |
| generators | `gen fn`, `yield` | iterator sugar | 11 / 33 | **0 / 0 / 0** | low | needs explicit `import std::iter` else E0901 (`caps/misc.cx`): language construct gated on a std import | experimental; keep behind inventory status; consider removing until used |
| `distinct` | `distinct Id: u64;` | nominal newtype | 36 / 171 | 10 / 116 / 116 | medium | manual ch3 says "not yet, E0901" — stale (declaration accepted, std `arch/x86_64.cx:17`) | keep; fix docs |
| Type alias | `type A = B;` | synonyms | — | — | — | generic aliases wait | keep |
| Const generics / const eval | `<const N: usize>`, `const`, `static_assert(c, "msg")` | array lengths | 10 / 52 | — | medium | — | keep |
| Operators | `T impl std::ops::Add` | operators on user types | 63 / 518 | — | medium | — | keep |
| statics | `static`, `thread_local static` | global state w/o init order | — | 37 / 77 / 497 | medium | `thread_local` keyword vs `MainThread<T>` library for same "thread affinity" fact | keep |
| Visibility | `pub`, `pub(pkg)`, `pub(std)` | module privacy | 19 / 94 | `pub(std)` 816 std; `pub(pkg)` 0 std / 32 pkgs / 6.3k vortex | — | **`pub(std)` ≡ `pub(pkg)` inside std** (spec §4: std = one package) | consolidate: delete `pub(std)`, sweep 816 → `pub(pkg)` |

### 1.3 Structural capabilities (type facts the checker derives or trusts)

| Capability | How stated | Derived? | Enforcer | Note |
|---|---|---|---|---|
| Copy | implicit (copyable aggregates) | structural | checker | no spelling at all |
| Plain | implicit hidden bound (H2.3b D672-D677) | inferred | checker; LSP hover only in bound slot (`features_builtins.cpp:68`) | invisible capability |
| Transfer / Share | `T: Transfer` bound, `impl unsafe Transfer` | structural + unsafe opt-in (161 std impls) | checker E0863 | soundness hole L10.0 (async op) |
| Borrow-admitting generic | `<ref T>` prefix | opt-in | E0204 "declare `<ref T>`" (`diag/p05`) | 588 std uses |
| Linear-admitting generic | `<linear T>` prefix | opt-in | E0102 (!) | — |
| Borrowed aggregate | `ref struct` prefix | opt-in | E0204/E0207 | — |
| Must-consume | `linear struct` prefix | opt-in | E0208 | — |
| Interior mutability | `InteriorMut` lang core | structural | E0863 text leaks `std::memory::core::InteriorMut` | — |
| C layout | `c struct` / `c union` prefix | opt-in | — | vs `@layout::*` annotations |
| Destructor | `drop fn` | explicit | — | — |

→ five different surface forms for "this type/param has property P" (§2.2).

### 1.4 Intrinsics / compiler-known std

`memory::size_of/align_of` (need `memory` import; without it E0901 "explicit type arguments are parsed but not
checked yet", `caps/misc2.cx`), `@runtime::builtin` fns (`std::memory`), `@runtime::lang_item` (StringView, CStr,
WStr), `@runtime::print`, `@runtime::panic`, atomics, SIMD `f32x4` + `std::arch` (`arch_intrinsics.cpp`), `asm`,
`static_assert`, `meta::fields<T>()` / `meta::variants<E>()` + `const for`, `@build::embed/_text/_dir`,
`reflect struct` (contextual). Classification: keep; all should be inventory rows with status.

### 1.5 Runtime facilities

Checked arithmetic / bounds traps (P0001-P0012), panic = abort (no unwind; C hosts die — L9.5), global allocator
hooks `@runtime::allocate/deallocate` (spec §6), thread runtime, `task::block_on` (busy poll, L10), stack probes.
No GC / RC: verified, `Shared<T>` explicit (spec §6 "Handles").

### 1.6 Std abstractions with compiler privilege ("specialized exceptions")

| Exception | Where stated | Why | Replaceable by general rule? |
|---|---|---|---|
| Sealed `Arena.create` / `try_create` → fresh `&mut` from `&self` | spec §6 l.346 | arena alloc | a general "fresh-place" result marker (L9.1 trusted-op ledger) |
| Sealed `ArenaList.push` store rule | spec §6 (D1018) | loans into list | container-store rule SA.12 already general → candidate to retire the seal |
| `ArenaList.get` sealed (D1034) | spec §6 | — | same |
| SA.12 container store (`<ref T>` + `&mut T` param = store) | spec §6 l.400 | memory::replace/swap | general; very long rule (1 paragraph ≈ 400 words) |
| Move-restore through `&mut` + hole rule | spec §6 l.393 | iterators over `SliceMut` | general but complex; Rust uses `mem::take` |
| Two-phase borrow (D1123) | spec §6 l.350 | `next(f, f.count)` | general (Rust norm) — keep |
| Static-data borrowed constants (D1029) | spec §4 l.116 | embed blobs | general ("program-lifetime loan") — keep |
| Field-scoped receivers inferred same-module only | spec §6 l.352 | disjointness | see 1.2 |
| `MainThread<T>` re-entry trap | spec §4 l.117 | UI state | library — keep |
| `@runtime::print` statement-call formatting | annotations.cpp | `print($"..")` no alloc | library + interpolation rule — keep |

### 1.7 Convenience syntax

Contextual initializer `{ f: v }`, `$"..{x,align:fmt}"`, raw `"""`, `c"..."`/`w"..."`/`b"..."`, grouped imports,
`params` variadics (56 std, **0 consumers**), `=>` bodies (57k vortex — heavily used), `.variant` shorthand,
autoref receivers, repeat literals `[x; N]`, `try new`. Classification: keep all; `params` = keep (C-variadic
mirror) but low value.

### 1.8 Legacy

`public` reserved word; `impl` block form (rejected, capability case `legacy_impl_block_rejected`);
`stdcall/fastcall/thiscall` (map to C on x64); `crux.toml` / `crux.lock` accepted beside `clynx.*`
(`src/lsp/documents.cpp:48`, `workspace.cpp:85`); `.crux/` cache dir (`src/main.cpp:569`); `cruxc` binaries;
Clynx self-hosted frontend (`compiler/`, `src/frontend_cx/`, `--frontend=cxx|crux|clynx`, `CLYNX_FRONTEND`,
frontend-diff, `cruxc0`) = **remove** (user decision, L0.4; C++ frontend is the only one; self-hosting very
long term). Classification: remove `public` from reserved set (frees a
name; error hint can stay as a diagnostic on `public fn`), remove `crux.*` manifest aliases after migration
command, rename `.crux/`.

### 1.9 Experimental / spec-only / planned (status today)

| Item | Status (probe) |
|---|---|
| `tasks {}` / `spawn` | reserved keywords, E0901 "statement feature 'tasks' is not implemented" (`diag/p12`) |
| optional `match` (`null =>`) | E0003 parse error (`caps/claims.cx`) — not even a clean E0901 |
| `pub import` of a module | E0901 (`diag/p18`) |
| `@codegen::naked` | spec §15 rule 7 describes it as live; compiler: E0801 unknown annotation (`caps/naked.cx`) |
| `@layout::cb_element` / `hlsl_cbuffer` | parsed, refused E0901 (capabilities `effective:false`) |
| generic `gen fn` | E0901 |
| async v2, Deref (L7.2), user annotations, cyclic imports, registry | planned |

### 1.10 Interaction / cost summary of the heavy concepts

- Borrow analysis (refs, ref struct, from, receiver views, SA.12, linear, E0209): one flow engine per frontend;
  build-cost owner (roadmap L4: 98% of edit work repeats borrow checking). No runtime cost.
- Generics + interfaces: mono instances; instance re-check cost (L4.3); runtime = static dispatch.
- Closures: env structs + per-instance closure fns; runtime cost explicit (`new fn` = heap, `&Fn` = vtable).
- async: `async_transform.cpp` state machines; frame size; executor in library.

---

## 2. Cross-cutting inconsistencies

### 2.1 Keywords with multiple meanings

| Word | Meanings | Harm | Proposal |
|---|---|---|---|
| `ref` | `ref struct`, `ref enum`, `<ref T>` | low: one concept "may carry loans" | keep; document as one capability |
| `linear` | `linear struct`, `<linear T>` | same pattern | keep |
| `move` | `move x`, `[move x]`, `new fn [move x]` | low | keep |
| `new` | global alloc `new T {}` + `T.new()` constructor convention (D678 lets `.new` be a member name) | medium: `Uninit<T>.new()` vs `new T` read alike; allocation visibility rule says "`new` = heap" but `ArrayList.new()` doesn't allocate | rename allocation keyword? Cheaper: lint + docs; or rename constructor convention to `T.init()/T.empty()` (breaking OK) |
| `fn` | decl, closure literal, fn-pointer type `fn(A): R`, boxed `new fn` | low | keep |
| `try` | propagate, `try new` (fallible alloc), `try_*` method naming | low | keep |
| `from` | borrow origin `from a`; `String.from(x)` conversion; `fails E from self` (error borrow origin) | medium: `fails SqlError from self` reads like error conversion | keep `from` for origins; rename conversion methods `String.of(...)`? Breaking but consistent. Low priority |
| `impl` | conformance statement `T impl I;` vs legacy block | low | drop legacy recognition after sweep |
| `static` | global `static`; "static interface functions"; `static_assert` | low | keep |
| `c` | `c struct`, `c union`, `c"..."`, `extern C` | low | keep |
| `discard` | ignore result; on owned local needs `discard move s` | medium: E0205 friction (`diag/p02`), 57k discards in vortex | L8.2 needless-discard lint; consider `discard x` = drop (implicit move of a dead local) |

### 2.2 Same kind of fact, different spellings (annotation vs keyword vs bound)

| Fact kind | Spellings today |
|---|---|
| Type capability | prefix keyword (`ref struct`, `linear struct`, `c struct`), param prefix (`<ref T>`, `<linear T>`), bound (`T: Transfer`), conformance statement (`T impl unsafe Share;`), inferred hidden (`Copy`, `Plain`) |
| Codegen request | keywords `inline` / `noinline`; annotations `@codegen::target_feature`, (spec) `@codegen::naked` |
| Layout | keyword prefix `c struct`; annotations `@layout::align/packed/bits/gpu/vec` |
| Linkage | keywords `extern C` / `export C`; annotations `@link::name`, `@link::dllimport` |
| Tests | `test` / `bench` blocks (contextual words); `@test::tag`, `@test::serial` |
| Thread affinity | `thread_local static` keyword; `MainThread<T>` library |

Proposal (needs capabilities investigator's verdict): one rule — **semantic facts the checker enforces = keyword
or bound; build/codegen/link/layout hints with no safety meaning = `@ns::name` annotation.** Then: `inline` /
`noinline` → `@codegen::inline` / `@codegen::noinline` (frees 2 reserved words; they carry no safety meaning,
spec §13 l.965 says "optimization requests"); keep `extern C` / `c struct` (they change ABI semantics); and
capabilities: param prefix `<ref T>` / `<linear T>` vs bound `T: Transfer` — pick one family (bound-style
`<T: ?Linear + ?Borrowed>` is Rust's `?Sized` pattern; prefix-style is shorter). Recommendation: keep prefixes
for the two *opt-out-of-default-restriction* markers (`ref`, `linear` widen what T admits) and bounds for
*requirements* (`Transfer`, `Share`) — then document that as the rule; today nothing states it.

### 2.3 Rules that differ by context

- Receiver views: inferred inside defining module, whole-`self` across modules (published `.{}` unused) → same
  call compiles or fails depending on file location (`diag/p06` E0202 vs same code single-module accepted per
  review). Also: C++ and Clynx frontends disagree (L1.2).
- Language constructs gated on std imports: `gen fn` needs `import std::iter`; `size_of<T>()` without
  `memory` import → misleading E0901; string literals need no import but `StringView` type does
  (E0100 hint says so). Rule proposal: constructs the language defines resolve their std items implicitly
  (prelude of lang items), no import.
- `pub(std)` only legal in std; `pub(pkg)` legal everywhere incl. std.
- E0209 limitation only for async frames (sync code has no equivalent restriction); manual says "E0209 at
  `build`" (ch26 l.144) — `check` reports it too (`diag/p09`).
- `discard` of call result fine; `discard` of an owned local needs `move`.

### 2.4 Diagnostic codes overloaded (emission sites in src + compiler/src)

E0102 "type mismatch" **679 sites** (incl. linear-in-plain-generic, static_assert arity, `as` on non-numeric);
E0901 149 (unsupported feature AND stale "generics parsed, not checked yet" fallbacks); E0003 122; E0204 72
(escape, ambiguous origin, borrowed generic arg, static-data rule); E0902 36 (+3 Clynx) incl. formatter
("formatter cannot safely preserve this syntax") and a true unsupported ("partial moves of noncopyable places
are not implemented"). E0001-E0004 emitted but absent from `diagnostic_index.inc` (generated from manual ch13).

---

## 3. Diagnostics

### 3.1 Probe scorecard (`diag/out/*.check.txt`; 0-2 per criterion: A attempted, W why invalid, R rule named,
O origin of conflict shown, F fix given; P = proven violation vs conservative limit)

| # | Case | Code + text (abridged) | A | W | R | O | F | /10 | P (actual) | Leak / defect |
|---|---|---|---|---|---|---|---|---|---|---|
| p01 | ownership conflict (view into list, then `&mut` method) | E0202 "access conflicts with shared loan at 18:18" + related "shared loan taken here" | 1 | 1 | 0 | 2 | 0 | 4 | proven | doesn't name the access (`&mut w` by `grow`) nor say "may reallocate" |
| p02 | use after move (branch) | E0203 "place was moved" + "moved here" | 2 | 1 | 1 | 2 | 0 | 6 | proven | plus E0205 on `discard s` (friction) |
| p03 | ref escape (wrong input) | E0204 "returned reference must borrow from input 'self'" | 1 | 1 | 1 | 0 | 0 | 3 | proven | no "add `from other`", doesn't state receiver-default rule |
| p04 | generic capability | E0863 "…does not implement Transfer, required by the bound of 'T' in 'send': `Cell<i32>.inner: std::memory::core::InteriorMut<i32>` -> … is InteriorMut" | 2 | 2 | 2 | 2 | 0 | 8 | proven | exposes std-internal type path |
| p05 | borrowed generic | E0204 "…'T' in 'wrap' does not admit borrowed types (declare `<ref T>`)" | 2 | 2 | 2 | 1 | 2 | 9 | proven | code shared with escapes |
| p06 | receiver conflict cross-module | E0202 "access conflicts with shared loan at 7:12" | 1 | 0 | 0 | 1 | 0 | 2 | contract limit (callee only writes `events`) shown as proven conflict | no mention of callee's whole-`self` contract or `.{events}` fix |
| p07 | closure capture | E0207 "a boxed closure must own its captures (all-owned rule), but it borrows 'x'; move them in with `fn [move x, ..]`" | 2 | 2 | 2 | 1 | 2 | 9 | proven | — |
| p08 | thread transfer | E0863 "type probe::thread_transfer::$closure0$env does not implement Transfer … `$closure0$env.c: Cell<i32>` -> …" | 2 | 2 | 2 | 2 | 0 | 8 | proven | **internal mangled `$closure0$env`** |
| p09 | async lifetime | E0209 "…holds a borrow of the operation's own frame across an `await`; the operation may move once suspended (D1088): borrow from a parameter instead…" | 2 | 2 | 1 | 0 | 2 | 7 | **conservative** (no moved-after-poll check yet, spec §12 l.794) but worded as fact | **ledger id D1088**; doesn't name `r`/`local`; span = whole statement |
| p10 | linear violation | E0208 "a linear value is not consumed before this exit; consume it … or with Txn.commit" | 2 | 2 | 2 | 1 | 2 | 9 | proven | doesn't name binding `t` |
| p11 | error propagation | E0302 "try requires the enclosing function's error type or an error enum variant that wraps it" | 2 | 1 | 2 | 0 | 0 | 5 | proven | names neither `ParseError` nor `IoError`; no "add `parse { wraps ParseError }` to IoError" |
| p12 | unsupported | E0901 "statement feature 'tasks' is not implemented" | 2 | 2 | 1 | – | 0 | 5 | unsupported | no alternative (`thread::scope`, `LocalExecutor`) |
| p13 | conservative | E0902 "a reference to a ref struct can only be held at the top level" | 2 | 1 | 1 | 0 | 0 | 4 | conservative | text doesn't say "analysis limit, not a proven bug" |
| p14 | **missing import of generic type** | E0901 "explicit type arguments are parsed but not checked yet" | 0 | 0 | 0 | 0 | 0 | **0** | — | **wrong diagnostic**: real cause = `ArrayList` not imported. Source: `src/checker.cpp:3924-3927` (`instantiate_type` → stale R4c "parsed not checked" for any unresolved `Name<..>`), `:10107` (expr type args); Clynx mirror `compiler/src/check/declare.cx:19513`. Same for `size_of<T>()` w/o import |
| p17 | multiple origins, no `from` | E0204 "ambiguous returned borrow; specify 'from NAME'" (span = whole signature) | 2 | 1 | 1 | 0 | 1 | 5 | proven-by-rule | doesn't offer `from a, b` (list form); fix-it trivially mechanical |
| p18 | `pub import` module | E0901 "re-exporting module … not implemented; re-export its items with 'pub import path::Item;'" | 2 | 2 | 1 | – | 2 | 7+ | unsupported | good |

JSON (`tally.py`): **every** probe diagnostic has `notes=0`, `fixes=0`; only conflicts carry `related`. The
schema (`docs/diagnostics.schema.json`) has a `fixes` array; the compiler never fills it (no `fixes.push` in
`src/` or `compiler/src/`). The LSP rebuilds quick fixes by **parsing message text** (43 `message.find` /
code matches in `src/lsp/features_actions.cpp`) → rewording a message silently breaks a code action.

Footer on every error: "For more information about this error, try `crux explain EXXXX`"
(`src/diagnostic_render.cpp:402`) — command is `clynx explain`; `clynxc explain` = E0901 "not implemented".
`clynx explain E0902` prints only manual pointers, no example, no "conservative vs proven" note.

Ledger leakage: ≥ 50 message string literals in `src/*.cpp` + `compiler/src` embed ledger / milestone ids
(`(D1088)` `async_transform.cpp:758`, `(D115 recheck)` `borrowing.cpp:9590`, `(D-C59)` `checker.cpp:1996`,
`(D667)` `:7954`, `(D959)` `:11729`, `(D665)` `:14674`, `(D772)` `:15878`, `(D574)` `:15900/15936`,
`(D584)` `:17076`, `(D1092)` `:17084`, `(D600)` `:19042`, …). The ledger they cite **no longer exists in the
repo**: 787 distinct D-ids referenced, no ledger file (deleted with docs in `76cfb9886`, 2026-12-04, −60,146
lines). Internal names leak too: `$closure0$env`, `std::memory::core::InteriorMut`. Brand leaks: "Crux has no
`errdefer`" note (parser), `crux explain`.

### 3.2 Proposed diagnostic design (one structured diagnostic, rendered three ways)

1. **Diagnostic record = facts, not prose**: `{code, kind: proven|conservative|unsupported|config, attempted
   (op + place), rule_id (stable slug, e.g. `borrow.exclusive-while-shared`), origin[] (spans + role: "loan
   taken", "moved here", "contract of World.emit is whole self"), fixes[] (text edits, applicability:
   machine|maybe)}`. Renderer builds CLI text; JSON emits the record; LSP code actions read `fixes[]` instead of
   message text. Kind field = the E0902-vs-E0202 split L3.3 asks for, generalized.
2. **Code hygiene**: split E0102 by family (type mismatch / capability-not-admitted / builtin arity); E0204 →
   escape vs ambiguous-origin vs borrowed-generic-arg; move formatter failures off E0902 to an F-code; move
   "partial moves … not implemented" from E0902 to E0901; retire every "parsed but not checked yet" fallback
   (replace with E0100 + import hint). Registry test (L1.3) also bans `D\d+` / `D-C\d+` / milestone ids
   inside message literals and `$`-mangled names in rendered types (render closures as "closure at f.cx:8:27").
3. **Fix-its** (mechanical, all have the data at the emit site): add `from other` (p03), `from a, b` (p17),
   `<ref T>` (p05, already textual), `[move x]` (p07), add `wraps` variant (p11), insert import for unresolved
   `Name<..>` (p14), publish narrowed receiver view (p06 — LSP already computes it: "Write inferred receiver
   view" `features_actions.cpp:1635`), `discard move s` or drop the discard (p02).
4. `clynx explain` = manual section + minimal failing + fixed example (taken from the manual's `expect-error`
   blocks, so it is tested) + kind (proven/conservative).

### 3.3 LSP today vs proposed (`src/lsp/*`, 12,486 lines)

Today (server.cpp methods): diagnostics, hover, definition, typeDefinition, references, documentHighlight,
completion, signatureHelp, rename, codeAction, formatting/range, semanticTokens (full/delta/range),
inlayHint, callHierarchy, documentSymbol, workspace/symbol, foldingRange, selectionRange. Ownership-specific:
inlay `: T` types, param names, **inferred `from p`** and **`moved`** after move sites (`features_hints.cpp`
l.273/303), hover on `new` = what the allocation owns (`features_navigation.cpp:196`), `Plain` bound hover,
code actions "Insert explicit 'move'", "Return a borrow from 'p'", "Narrow receiver view", "Write inferred
receiver view", "Wrap in unsafe", "Propagate with try", "Discard the result".

Missing (proposal, all from facts the checkers already compute):
| Info | Surface | Source fact |
|---|---|---|
| Effective receiver view of a method (inferred + published) | hover on method name / call | receiver fixpoint (spec §6 D-C118) |
| Why a call borrows whole `self` cross-module | diagnostic origin + hover | published contract |
| Borrowed-ness of a local (`carries loans of x, y`) | hover on binding; inlay optional | loan sets |
| Return origin of a call result | hover on call | summary `from` |
| Capability set of a type (Copy / Plain / Transfer / Share / linear / ref / drop) + failing field path | hover on type | E0863 path logic |
| Closure captures + mode (borrow / mut / move) + env size + boxed? | hover on `fn` literal | closure env |
| Allocation sites (`new`, `try new`, boxed closure, std allocating calls) | semantic token modifier / inlay | `new_allocation` + allocator param |
| Async frame size + values live across each `await` | hover on `await` | async_transform |
| Generic instance count / constraints of a call | hover | mono table |
| Conservative vs proven | diagnostic tag | kind field §3.2 |
`clynx capabilities` advertises LSP features = 7 (diagnostics, symbols, hover, definition, completion,
formatting, range_formatting) — real list ≈ 25 (stale).

---

## 4. Std doc test (`tests/test_doc_examples_std.py`)

Replicated step 1 (`stddoc/run_doc.py`, `bucket.py`):

- **Windows host (default target): fails before any doc check** — 11× E0611 "C symbol 'bind' is declared with a
  different signature in module std::context::wake" from `std/sys/posix.cx:2902-2917`: the test's entry imports
  *every* std module unconditionally, so posix `extern C fn bind/listen/accept/connect/get*name/setsockopt/
  getsockopt/recv/send/shutdown` collide with Windows winsock decls `@link::name("bind") extern C fn wsa_bind`
  (`std/context/wake.cx:181`, `net/tcp.cx`). Two problems: (a) test harness ignores `@target` gating;
  (b) language: C symbol identity is global across modules with per-module redeclaration → E0611 whenever two
  OS backends coexist in one check. Fix: harness entry wraps posix-only modules in `@target::family("posix")`;
  std: one `extern C` declaration per symbol in `std::sys::*` (pub(pkg)), others import it.
- **`--target linux-x64`: exactly 943 E0700 + 37 E0704 in 41 files** (matches audit).

E0700 (943) by kind: 401 undocumented `pub fn`, 298 `pub const`, 241 `pub field`, 2 enum, 1 struct. By area:
sql 869 (tds 287, mysql 178, pg 164, async_sql 205, wire 13, value/control/types 17), http/websocket 54,
encoding/toml 25. Root cause is **visibility, not docs**: spot-checked symbols are consumed only by sibling std
modules (`TBL_EXPLICIT` toml/parser+value; `CLIENT_FOUND_ROWS` mysql/conn+proto; `compute_line_col`
toml/error+json/error; `TcpSslReply` async_sql/driver+pg; `H2WsAttempt` single file), and none appear in any
consumer. Fix = `pub(pkg)` (or private), not 943 doc comments. Introduced by `836a21725` (2026-12-08, Unix
sockets + MySQL compression) and earlier SQL drops — the gate is `LABELS fast` in `CMakeLists.txt:1231-1232`
yet landed red → gate not enforced pre-merge on Linux.

E0704 (37) categories:
| n | Cause | Example | Fix |
|---|---|---|---|
| 12 | prose `@fails Returns …` (first word taken as case name) | `encoding/hex.cx:181`, `net/url.cx`, `http/qpack.cx`, `compress/gzip.cx:246` | source: `@fails buffer_too_small …`; tooling: E0704 note "first word must name a case of HexError" |
| 5 | `@fails TypeName …` / `PacketError.malformed` (type, not case) | `sql/tds/packet.cx:114`, `mysql/packet.cx` | source; checker could accept `Type.case` |
| 11 | **checker bug**: `@fails` on an interface method requirement with `fails` → "on an item without 'fails'" | `sql/wire/driver.cx:167` (`fn prepare(...) : u32 fails SqlError;`), `sql/value.cx:1002` | `src/doc/check.cpp:86-101` routes interface requirements through `item()` (non-function path); fix checker |
| 7 | `@fails` on async op fns returning `AsyncResultOp<T>` / `AsyncConnectOp` (no `fails` clause) | `sql/pool.cx:542`, `net/async_tcp.cx:823` | language gap: async fallibility isn't `fails` (errors live in op type) → either async fns use `fails` in signature (async v2) or doc tag `@fails` allowed on `*ResultOp` |
| 1 | two `@fails` for non-enum error `io::Error` | `fs.cx:353` | source (one tag) or allow per-kind tags for `io::Error` (kind enum) |

---

## 5. Docs

### 5.1 Contradictions — verified

| Claim | Where | Reality (probe) | Verdict |
|---|---|---|---|
| `i128`/`u128` "not yet" | manual ch3 l.18 | `diag/p15` builds, returns 42; capabilities lists `int128` | stale |
| `distinct` "not yet, E0901" | manual ch3 l.18 | declaration accepted; std uses (`arch/x86_64.cx:17`); ch13/ch17 document it | stale |
| `String`/`ArrayList` not `Transfer` | manual ch23 l.57-59 | `diag/p16` moves both into `thread::start`, returns 42; `array_list.cx:46` `ArrayList<T: Transfer> impl unsafe Transfer` | stale |
| user-defined borrowed aggregates unsupported | README l.62 | `ref struct` = spec §6 + 203 std uses | stale |
| "returned reference names at most one input" | manual ch6 l.4 | `from a, b` (D949) works (audit `origin.cx`); README only shows single | stale/contradicts own chapter |
| Git sources, binding generation, C-call execution unsupported | README l.91 | `clynx capabilities`: `sources.git: supported`, command `bind-c` present; extern C used 1,136× in std | stale |
| stage table M5 threads / M6 async "Not started" | spec §2 l.50-51 | threads + scoped threads (manual ch23), async v1 (ch26) shipped | stale |
| §11/§12 headings "later milestone" | spec | generics, closures, threads, async implemented | stale headings |
| `@codegen::naked` rule | spec §15 rule 7 | E0801 unknown annotation (`caps/naked.cx`) | spec ahead of impl, unmarked |
| E0209 "at `build`" | manual ch26 l.144 | `check` reports it (`diag/p09`) | imprecise |
| UTF-8 | spec l.3, l.7, §11/§12 headings | mojibake `â€”`, `â€“` (double-encoded) | broken |
| `clynxc capabilities` `unsupported` list | `src/main.cpp:242-333` (hand-written string) | `closures`, `anonymous_functions`, `enum_methods`, `partial_moves` (let-struct field moves), `threads_async`, `strings_arrays`, `c_abi`, `packages`, `compiler_format_command`, `cross_compilation` (cross *check* works) **work** — first four by probe (`caps/claims2.cx` → 42, `diag/p16`), the rest by existence (String/ArrayList, 1,136 std `extern C`, `clynx fmt`, `--target linux-x64` check); `annotations` half-true (built-ins work, user annotations don't); `stage: "M0/M1/M2 partial"`; `commands` = 4 | stale, hand-maintained |
| `clynx capabilities` | project tool | `unsupported: binding_generation` while `bind-c` in `commands`; `C_ABI_execution` unsupported; LSP 7 features; `scheduler: serial` | self-contradictory |
| version strings | spec "Design draft 0.1", `language_version 0.2-draft`, `syntax_addendum_version 0.3-draft`, `tool_version 0.4.1-prototype` | four unrelated numbers | consolidate |

### 5.2 More found

- **Design docs deleted, references remain**: `76cfb9886` (2026-12-04 "consolidate docs/scripts") deleted 169
  doc files (ROADMAP, IMPLEMENTATION.md, LSP.md, PERFORMANCE.md, TOOLCHAIN.md, MIGRATION-CLYNX.md, borrow-sparse,
  aggregate-memory, …). Dangling `.md` names (`docrefs.py`): spec+manual 8 of 40 (simplicity-review,
  variadics, memory-model, core-ergonomics, game-ergonomics, concurrency, r6a-os-interop, IMPLEMENTATION);
  compiler sources 42 of 51; stdlib 12 of 23. Combined with the missing D-ledger (787 ids), the "why" behind
  most rules is not recoverable from the tree (only from git history).
- Spec mixes layers in single paragraphs: normative rule + ledger id + milestone tag (R4-5, SA.12, PF1.b) +
  staging note + perf target (§17) + tenet tags. Example spec §6 l.346 (one paragraph = arena rules + sealed
  list + ledger ids + rule).
- Index generated from manual ch13 (`scripts/gen_diagnostic_index.py`) → docs are the code registry (good),
  but E0001-E0004 missing.
- 27 docs in `docs/architecture/` are mostly std/package designs; status lines inconsistent ("Status: design",
  none, "Status**: … for `cairn`").
- Historical HTTP review says "no client" while facade exports one (audit §8) → historical docs unmarked.

### 5.3 Doc hierarchy (proposal)

| Layer | Content | Home | Rule |
|---|---|---|---|
| 1 Normative | language rules only (no ids, no stages, no perf) | proposed chapter files in docs/spec/, "Clynx Language Specification" | change = language decision |
| 2 Implemented status | per-feature status / targets / evidence tests | generated from inventory (§5.4) → spec appendix + `capabilities` + README table | never hand-written |
| 3 Teaching | manual chapters; every "not yet" = `expect-error` block (L6.2) | `docs/manual/` | doc-tested |
| 4 Proposed / experimental | design docs with `Status: proposed\|accepted\|implemented\|superseded` + analyzed commit | `docs/architecture/` | header mandatory (lint) |
| 5 Rationale / ledger | D-ids → one line each + link | restore the deleted docs/ledger.md from git history (pre-`76cfb9886`) or strip ids | ids in code must resolve (lint) |
| 6 Perf targets vs measured | targets in spec §17; measured in bench output | bench JSON + generated table | — |
| 7 Limitations | from inventory rows with `status: limited` + diag code | generated | paired negative test |

### 5.4 Single machine-readable feature inventory (design)

File `features.toml` (cairn root; L2.3 = L6.1). One row per **subfeature**, three kinds (language / compiler
switch / tool command) kept apart:

```toml
[feature."lang.borrow.return_origin_list"]
kind = "language"                # language | compiler | tool | std
title = "Returned borrow from several inputs (`from a, b`)"
status = "stable"                # stable | limited | experimental | unsupported | planned | removed
since = "0.4.0"                  # compiler version first passing evidence
spec = "spec/06-ownership.md#returned-borrows"
manual = "manual/06-borrowing.md#several-sources"
targets = ["*"]                  # or ["windows-x64", "linux-x64"]
evidence = ["tests/conformance/borrow/origin_list.cx"]          # must pass
negative = [{ test = "tests/conformance/borrow/origin_missing.cx", code = "E0204" }]
limits = []                      # e.g. [{ what = "self-borrow across await", code = "E0209", kind = "conservative" }]
owners = { parser = "src/parser.cpp", check = "src/borrowing.cpp", lsp = "src/lsp/features_hints.cpp",
           lowering = "", formatter = "" }   # one frontend (C++); Clynx frontend retired (L0.4)
```
Consumers: (1) `clynxc capabilities` / `clynx capabilities` embed the generated table (replaces the hand string
at `src/main.cpp:242-333`; schema 2.0: `features: {id: {status, targets, since, limits}}`); (2) generated spec
appendix "Implementation status"; (3) README support table; (4) LSP: hover on an unsupported construct shows
the row + alternative; E0901 text derives from it ("`tasks` = planned (L10.3); use `thread::scope`");
(5) conformance coverage test: every `stable`/`limited` row has passing evidence + every `limits` code has a
negative test, every E-code in the registry maps to ≥ 1 row; (6) target support matrix; (7) LSP/formatter
coverage: owner field empty = tooling gap. Normative text stays hand-written; the inventory never states a rule.
Build-time cost: zero for compiles (generated at build of the compiler). Checker: a CTest
`features-inventory` validates file paths + runs evidence lists.

---

## 6. Naming (Cairn / Crux / Clynx)

Counts (word-bounded, `grep -rwo`): `crux` docs 735 / src 1,699 / compiler 56 / stdlib 40 / tests 3,351 /
README 19; `Crux` docs 162 / src 228 / tests 297; `clynx` docs 112 / src 85 / tests 124 / README 1; `Clynx`
docs 21 / src 5 / stdlib 13 / README **0**; `cairn` docs 20 / tests 28 / README 2. Env vars: all `CRUX_*`
(`CRUX_INTERNAL_*` 20+ names, `CRUX_PROGRESS`) vs user-facing `CLYNX_*` in `--help`. Binaries: `clynx`,
`clynxc`, `crux`, `cruxc`, `cruxc0` side by side in `build-release/`. Files: `docs/Crux_Language_Spec.md`,
manual "A tour of Crux", `.crux/` cache, `crux.toml` accepted, C++ `namespace crux`, schema
`urn:crux:diagnostics:1.0`, diagnostic footer `crux explain`. Repo dir `cairn`.

Plan (breaking OK): (1) user-visible strings → Clynx now: diagnostics footer/notes, `capabilities`, README,
spec title + file name, manual, `explain`, schema URN (bump schema major), cache dir `.clynx/` (read old once,
migrate); (2) drop `crux.toml`/`crux.lock` acceptance after `clynx migrate` handles them; drop `crux`/`cruxc`
binary names; env vars `CLYNX_*` with `CRUX_*` read for one release then removed; (3) internals
(`namespace crux`, `CRUX_INTERNAL_*`, test names) = mechanical sweep, separate commit, no behavior change;
(4) "Cairn" = repo name only, one line in README ("repository historically named cairn"); (5) a test greps
user-visible output strings for `crux` / `Crux` (allow-list for historical docs).

---

## 7. Ranked top findings

1. **Unresolved generic names report E0901 "parsed but not checked yet"** (missing `ArrayList` / `size_of`
   import) — wrong diagnosis, newcomer-facing; `src/checker.cpp:3924,10107` (Clynx mirror goes with retirement).
2. **Three disagreeing sources of truth for feature status**: `clynxc capabilities` (hand string, ≥ 11 false
   "unsupported"), `clynx capabilities` (self-contradictory), README/manual/spec (≥ 10 stale claims verified).
   → inventory §5.4.
3. **Rationale is gone**: design ledger (787 D-ids) + 169 docs deleted in `76cfb9886`; 42/51 doc names cited by
   compiler source dangling; ≥ 50 diagnostics print ledger ids users can't look up.
4. **Diagnostics carry no structure**: 0 notes / 0 fixes on all 16 probe diagnostics; LSP re-derives fixes by
   parsing message text (43 sites); conservative limits (E0209, E0902) not labelled; codes overloaded
   (E0102 ×679 sites).
5. **Receiver-view published syntax has zero users** (std + 5 consumers), while cross-module calls take whole
   `self` → location-dependent acceptance; the information exists (LSP "Write inferred receiver view").
6. **Std doc gate red for a visibility reason**: 943 E0700 = sibling-std internals declared `pub`; plus doc
   checker bug (interface requirements, 11), prose `@fails` (12), async ops lack `fails` (7). On Windows the
   test dies earlier on E0611 C-symbol collisions.
7. **Five spellings for type/param capability facts**; codegen/link/layout facts split between keywords and
   annotations without a stated rule.
8. **Language constructs gated on std imports** (`gen fn` → `std::iter`, `size_of` → `memory`).
9. `pub(std)` redundant with `pub(pkg)` (816 sites). `gen fn` / `params` / `defer` near-zero use.
10. Naming: Clynx absent from README; `crux explain` footer points to a non-working command name.

## 8. Proposed roadmap tasks

Frontend retirement (L0.4) → L2.1/L2.2 parity rows + L1.2 shadow-divergence + L3.6 `program_import` drop out
(they exist only for the Clynx path); L2.3 manifest survives as the one-frontend inventory. Rows changed:
**L1.3** widened (8.2), **L2.3 + L6.1** merged into 8.4, **L3.3** generalized (8.3), **L6.2**
gains rows, **L6.3** rewritten (8.6), **L7.6** gains LSP list (8.5). New: 8.1, 8.7, 8.8, 8.9.

| # | Objective | Files | Steps | Tests | Acceptance | Deps | Risk |
|---|---|---|---|---|---|---|---|
| 8.1 (new L3.7) | Kill stale "parsed but not checked yet" fallbacks | `src/checker.cpp:3924,10107,25258` | unresolved `Name<..>` → E0100 + import hint via existing `fail_unknown_type` hint path; real unsupported generic forms keep E0901 with named form | probes p14 + `size_of` w/o import | no "parsed but not checked" string left | — | low |
| 8.2 (L1.3+) | Registry + message lint | `diagnostic_index.inc`, gen script, new CTest | registry includes E0001-4; test bans `\(D-?C?\d+\)`, milestone ids, `$` mangled names in rendered messages; split E0102/E0204/E0902 families; formatter → own code | lint test shown failing on today's tree (≥ 50 hits) | 0 hits | — | low |
| 8.3 (L3.3+) | Structured diagnostics | `diagnostic_render.cpp`, checkers, `lsp/features_actions.cpp` | add `kind`, `rule`, `origin[]`, `fixes[]`; fill for E0202/E0203/E0204/E0207/E0208/E0209/E0302/E0863/E0902; LSP actions consume `fixes[]`, delete message parsing as each lands | per-code JSON golden; LSP action tests | 16 probes: ≥ 8/10 each, fixes non-empty where mechanical | 8.2, L0.4 (do after shadow removal: one emit site per code) | medium |
| 8.4 (L2.3=L6.1) | `features.toml` inventory | new file, `src/main.cpp:242-333`, project_main capabilities, gen spec appendix | schema §5.4; seed from this doc's §1 tables; generate capabilities JSON 2.0 | inventory CTest (evidence exists + passes; negative codes) | capabilities derived only; README table generated | L6.2 | low |
| 8.5 (L7.6+) | LSP ownership hovers | `src/lsp/features_navigation.cpp`, hints | hover: effective receiver view, result origin, capability set + failing path, captures, async frame live set, allocation marker | LSP tests per hover | user-visible: live editor check | 8.3 facts | medium |
| 8.6 (L6.3 rewrite) | Std doc gate green on both hosts | `tests/test_doc_examples_std.py`, `src/doc/check.cpp:86-101`, std sources | harness entry gates posix/windows modules by `@target`; fix interface-requirement `@fails` bug; sql/http/toml internals → `pub(pkg)`/private; fix 17 prose/type `@fails`; decide async-op `@fails` | test green Windows + Linux | 0 E0700/E0704; gate pre-merge | — | low |
| 8.7 (new L6.5) | Docs layering + rationale recovery | spec split, historical docs/ledger.md from Git, arch-doc status header lint | restore ledger lines for ids still cited (or strip ids); fix UTF-8; spec stage table → generated; mark `@codegen::naked` planned | link + id-resolve lint | 0 dangling `.md`, 0 unresolved D-ids | 8.4 | low |
| 8.8 (new L6.6) | Naming sweep | strings, binaries, env, cache dir, schema | §6 plan | grep test on user-visible output | no `crux` in user-visible output | — | low (breaking OK) |
| 8.9 (new L7.7) | Surface consolidation | parser, std | delete `pub(std)` → `pub(pkg)` (816 sites); `public` unreserved; `inline`/`noinline` → `@codegen::*` (if capability investigator agrees); lang constructs resolve lang items w/o import (`gen fn`, `size_of`); decide receiver-view publication (auto-publish inferred view in module summary vs keep syntax) | per change: old spelling = migration diag | sweeps done in std + consumers | 02/03 reports | medium |

## 9. Rejected ideas

- **Weaken doc checker (E0700 warnings in std)** — rejected: the errors found a real visibility leak; fix sources.
- **Machine-generated normative spec** — rejected: rules stay human; only status is generated.
- **Remove `defer`** (10 uses in 4.6M lines) — rejected for now: tiny impl, C-familiar, no cost; just don't grow it.
- **Rename `from` (origin) to avoid `String.from` clash** — rejected: origin `from` is the language keyword;
  if anything rename conversion methods; low value.
- **Drop prefix capability markers for Rust-style `?Linear` bounds** — not recommended: prefixes are shorter
  and read as "widens what T admits"; stating the rule fixes the inconsistency cheaper.
- **Keep hand-written capabilities with a review checklist** — rejected: drifted ≥ 11 entries already.

## 10. Open questions

- Receiver views: auto-publish inferred view (API stability cost: body edit changes public contract → cache
  invalidation of callers) vs explicit-only. Needs 02/03 + build-perf input.
- Async fallibility: should `async fn … fails E` be the only form (doc tag + `try await` uniform)? → 05 async.
- Is `crux.toml` acceptance still needed by any consumer (vortex-crux name suggests yes)?
- Probe compiler is Dec 10 build of near-main; `clynx.exe` is Dec 8 (capabilities/explain only).
