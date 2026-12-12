# 08 — Consumer friction + DX scenario corpus

Investigator: consumers. Compiler: `C:/repos/cairn/build-release/clynxc.exe` (C++ frontend; self-hosted `compiler/`
retired per L0.4 → never cited as consumer). Probes: `C:/repos/tmp/lang-review/consumers/`. User directive:
breaking changes allowed → migration = work item, never reason to keep worse design.

Evidence sources: vortex-crux (651k lines excl `reference/c3`), clynx-packages (p-rhift 185k, p-veyl 87k, weft 59k,
syn 4.5k), ProjectThoth 55k, cairn `examples/` 1.8k, `stdlib/std` 240k (baseline, not consumer). Standalone
`C:/repos/rhift` + `C:/repos/veyl` = stale mirrors of `packages/*` → not double-counted.
Friction logs read: `vortex-crux/docs/crux-friction.md` (V-001..V-024), `clynx-packages/packages/veyl/docs/crux-friction.md` (P-001..P-011),
`clynx-packages/packages/rhift/docs/crux-friction.md` (F-001..F-049), `ProjectThoth/docs/CLYNX_REQUIREMENTS.md` §6 (G1..G21).

Measurement (re-run any time):
- `python C:/repos/tmp/lang-review/consumers/tools/count.py` → `tools/counts.txt`, `counts_pkgs.txt` (feature regex counts per repo)
- `python .../tools/analyze.py` → `analyze.txt` (discard targets, ok/err arms, `.get()` receivers, unsafe files, closure typing)
- `python .../tools/moves.py` → `moves.txt`; `python .../tools/from_redundant.py` (elidable `from`)
- scenario: `cd C:/repos/tmp/lang-review/consumers/scenarios && sh ../tools/run.sh <dir|file>` (MODE=check for check-only)
Counts = regex over source text: ±5% noise (comments, strings); order-of-magnitude claims only.

## 0. Headline numbers

| feature (per repo) | vortex | thoth | p-rhift | p-veyl | weft | std |
|---|---|---|---|---|---|---|
| `move` total | 14613 | 3176 | 2489 | 2083 | 4016 | 6110 |
| ↳ `return move x;` | 1294 | 133 | 15 | 125 | 411 | 482 |
| ↳ `return ok(move x)` | 162 | 210 | 25 | 26 | 79 | 475 |
| ↳ `(move x).m()` by-value receiver | 2242 | 29 | 624 | 170 | 360 | 77 |
| ↳ field init `f: move y` | 2816 | 1281 | 218 | 310 | 338 | 1089 |
| `discard` | 9012 | 451 | 1694 | 1127 | 843 | 1308 |
| `&*x` explicit downgrade/payload | 774 | – | 154 | 64 | 172 | 177 |
| `.get()` (Shared / guard / Arc) | 313 | – | 2086 | – | 372 | 608 |
| `ok(x) => ok(x)` / pass-through arms | 383 | 109 | – | 157 | 129 | 366 |
| `err(e) => err(remap)` | – | 110 | – | – | 12 | 71 |
| `unsafe {` | 198 | 20 | 5559 (3123 d3d12 bind) | 585 | 214 | 1798 |
| `from` clause | 175 | – | 40 | 28 | 193 | 797 |
| ↳ elidable (one borrowed input) | 59 | – | 16 | 32 | 78 | 528 |
| `<ref T>` | 101 | – | – | – | 24 | 499 |
| receiver view `.{` | 0 | 0 | 0 | 0 | 0 | 0 (spec only) |
| closure literals params typed | 49/49 | – | 76/76 | – | 366/367 | – |
| `fn [move` capture list | 37 | 8 | 8 | 3 | 337 | 41 |

Reading: `move` + `discard` dominate token noise (vortex: ~1 `move` per 45 lines, 1 `discard` per 72 lines).
Borrow-annotation surface (`from`, `<ref T>`, `ref struct`) concentrates in std; consumers write little of it →
cost lands on library authors, not apps (01 §1-3 owns design). Field-scoped receiver views: zero uses outside spec.

In-code friction comments: almost none language-related (TEMP WORKAROUND markers vortex 7: V-016/017/023/024).
Recorded pain lives in friction logs: rhift F-log = mostly E0901 "not implemented" gaps (generic assoc types,
fn ptr over generics, c union by value) + 3 silent miscompiles/ICEs (F-034 defaulted enum fields → -1 SIGSEGV,
F-033, F-036 mangling collision) — all closed. Open: V-024 (method call on imported const parsed as type, E0100;
workaround `vortex_game/src/rules/blocks/station_reach.cx:28`).

## 1. Scenario corpus (§17) — results

Dir: `C:/repos/tmp/lang-review/consumers/scenarios/sNN_*/main.cx` (all PASS after listed workarounds);
`fail_*.cx` = minimal rejected spelling; `ice_*.cx` = compiler bug; `probe_*.cx` = control.

| # | scenario | rc | first-try? | friction (rule causing it) | verdict |
|---|---|---|---|---|---|
| s01 | basics | 0 | ~ | `StringView` needs import though literals are StringView (no prelude) | clean-ish |
| s02 | structs+methods | 5 | ~ | `(move b).into_name()`; `return move self.name` (E0205, `fail_return_field_no_move.cx`) | awkward: move noise |
| s03 | borrowed views | 13 | ✓ | `from` elided for 1 input; `from a, b` for 2 (good); `byte_len()` not `len()` | **clean, keep** |
| s04 | borrowed aggregates | 14 | ~ | StringView methods need `import std::string;` (methods live with module, not type) | clean + import papercut |
| s05 | generic containers | 3 | ✗ | `memory::replace` import; no `String.clone`; `map.get(&k) ?? &0` E0204 temp (L3.2); `return move old` (`fail_return_no_move.cx`) | awkward |
| s06 | generic fns | 14 | ✗ | `ops::Ord` absent (`Order`); `T: ops::Order` alone → E0102 "Order requires Eq" (supertrait not implied, checker.cpp `operator_call` ~18169) | awkward |
| s07 | interfaces | 38 | ✗ | `x.area()` on `&&Shape` → E0102 "has no methods" (checker.cpp `find_method` 12277; no auto-deref of ref-to-iface-ref); `ArrayList<own Shape>` E0901 (checker.cpp `resolve_type_shape` 5439) | **awkward: no owned iface values** |
| s08 | iteration | 47 | ✗ | `for (x in xs.as_mut_slice())` yields `&` → E0104; adapters free fns: `iter::count(iter::filter(xs.as_slice().iter(), fn(x: &&i32): bool => **x % 4 == 0))` | awkward |
| s09 | higher-order | 98 | ✗ | **ICE** `ice_own_fn_as_ref.cx`: `&f` (f: `own Fn`) → `&Fn` param: `check` rc 0, `build` E9000 "unsupported type reached LLVM lowering" (src/lowering/types.cpp:261); untyped closure params = parse error (`fail_untyped_params.cx`, L7.3) | bug + awkward |
| s10 | closures | 21 | ~ | FnMut closure needs `var`; `run_twice(move tick)`; two closures share slot via `Cell<T?>` (safe) | clean, keep |
| s11 | stored callbacks | 16 | ✗ | `new fn [](..)` E0423 "needs no box" (checker.cpp `boxed_closure` 11117) + named fn → `own FnMut` E0102 (`fail_*`): no spelling for capture-free stored handler → dummy capture `[move unused]`; handlers can't borrow app → context-param pattern | **awkward** |
| s12 | error propagation | 0 | ~ | no let-else / `?? return`; two-level wrap needs nested `err(.config { cause: .parse { cause: move e } })` | awkward (L7.5) |
| s13 | resource cleanup | 4 | ~ | plain struct can't hold `&mut` (E0204 → ref struct); `defer` = one call only; linear `Txn` via `(move t).commit()` | clean, keep |
| s14 | files | 5 | ✓ | `discard try f.write(..)`; `enum E { io wraps io::Error }` | clean, keep |
| s15 | network (check) | 0 | ✗ | `HttpError` must import from `std::http::types` (client no re-export, E0110); `status.code`; derived `json::Decode` needs all fields `pub` (static_assert E0835) | import papercut |
| s16 | db transaction | 31 | ✗ | manual `impl meta::Record` E0102 (inferred); **private fields → `query_as` fails at RUNTIME (rc 3), not compile**; closure tx body can't use `try` (no Result fns) | awkward + std bug |
| s17 | worker threads | 20 | ✓ | `rx.get().lock().get().recv()` 3-hop `.get()` chain (no Deref, L7.2) | clean, `.get()` noise |
| s18 | scoped concurrency | 46 | ✗ | `for (p in px)` SliceMut → E0104 (need `.iter_mut()`); split = free fn returning ref struct, no destructure; capture of ref struct E0901 → `fn [move halves]` + `let left = move halves.left`; **void task → E0102 "type argument must be a value type" reported at std/thread.cx:142, no user span** (`fail_void_task.cx`) | awkward + diag bug |
| s19 | async | 100 | ✗ | no `join`/`select`; concurrency only via `unsafe LocalExecutor.spawn_in`; spawning fallible op → E0301 "result may be overwritten by the callee" (src/borrowing.cpp:6594 `evaluate`; `fail_spawn_fallible.cx`) → infallible wrapper; `Result ?? 0` E0102 | **awkward** |
| s20 | cancellation | 0 | ~ | `e.kind != io::ErrorKind.cancelled` → E0102 (no Eq on fieldless enum; `probe_enum_eq.cx`: even `enum C impl ops::Eq {..}` demands hand `eq`, E0412) | awkward |
| s21 | ECS update | 12 | ~ | `spawn` reserved-unimplemented keyword → E0003 "expected identifier" (src/parser.cpp:30 list, :3532 E0901); disjoint field borrows `w.vel.as_slice()` + `&mut w.pos` work | clean + keyword papercut |
| s22 | event dispatch | 13 | ✗ | `ArrayList<own FnMut(..)>.new()` in expr → E0003 at `own` (parser; needs `type Handler = own FnMut(..)`); `for (h in list)` with `list: &mut ArrayList` yields `&` → FnMut call E0104 → `&mut *list`; dummy capture again | awkward + parser bug |
| s23 | asset loading | 113 | ~ | `fs::write` absent (`write_file`; read side `read_bytes`/`read_to_string`/`read_file(alloc)`) | clean |
| s24 | GPU resources | 220 | ✓ | linear handles + deferred destroy; leak → E0208 (`fail_leak_*.cx`; diag names type `Buffer`, not binding `mesh`) | **clean, keep** |
| s25 | custom allocator | 0 | ✗ | `let p = unsafe { .. }` E0003 (statement-only, by design F-015); `unsafe fn` body not unsafe ctx (E0830, `fail_unsafe_fn_body.cx`; Rust-2024 rule, keep); `realloc` required (std comment "default body waits for L7" stale — default bodies exist, std/json/typed.cx:199) | clean |
| s26 | arenas | 53 | ✗ | `fn build(a: &Arena): &Expr from a` (ref enum) → E0902 "returning a reference to a ref struct is not supported yet" (checker.cpp `signatures` 26687); `Arena.create` returns `&mut`, **no `&mut T → &T` coercion anywhere** → `&*two` (`fail_no_mut_to_shared_coercion.cx`) | **awkward** |
| s27 | C interop | 156 | ✓ | `extern C fn`, `export C fn` callback, `c struct`, `CString`, `memory::size_of<Pt>()` | **clean, keep** |

First-try clean: s03, s14, s17, s24, s27 (+ s10/s13 near). 12/27 hit a rule a newcomer from Rust/Swift would not
expect. Compare: Rust needs ~same `move`-free code (implicit moves), Go/Swift no borrow annotations, Zig/C explicit
allocator like Clynx (s25 comparable to Zig `std.mem.Allocator` vtable, shorter than C++ pmr).

## 2. Concepts

### C1. `&mut T` → `&T` coercion (missing) — NEW, rank 1

**Current.** `src/checker.cpp` `coerce` (~13930-13990): implicit `T* → const T*`, `&T → &I`, `SliceMut<T> → Slice<T>`
(rewritten as `&*e`), `own T` payload coercion; **no** `&mut T → &T`. Probe `s26_arenas/fail_no_mut_to_shared_coercion.cx`:
`let m = &mut x; let s: &P = m;` and `read(m)` (param `&P`) both E0102 "expected &P, found &mut P".
Comment in coerce itself says "`T*` → `const T*` widens implicitly (… like `&mut` → `&`)" → intent existed.
**Why.** Not found in spec as a rule; spec §6 L206/L227 only names "temporary reborrowing of `&mut T` for a call".
**Evidence.** `&*x` sites: vortex 774, weft 172, p-rhift 154, std 177 (part = `own T` payload). Arena builders
(s26), `Store.get_mut` → read helper, guard `get_mut()` → `&T` API all hit it.
**Options.**
- A keep: zero work; noise stays; newcomers hit E0102 on first arena/tree.
- B implicit shared reborrow at every coercion site (arg, let w/ type, field init, return) = exactly SliceMut rule
  generalised: rewrite to `Borrow(Deref(e))`; borrow checker already freezes the exclusive loan while shared lives
  (same path as SliceMut, borrowing.cpp loan of reborrow). Safety: unchanged (shared reborrow of exclusive = sound,
  Rust model). Runtime 0. Build: trivial. Diagnostics: existing E0202 when `m` written while `s` lives.
  Migration: none forced; `&*x` sweep optional (lint W: needless reborrow).
**Rec: B — improve inference.** Small, isolated in `coerce`; regress test both directions + E0202 on write-while-shared.
```
// now                                  // proposed
let sum = a.create(Expr.add { l: &*two, r: &*three });   let sum = a.create(Expr.add { l: two, r: three });
```

### C2. `move` noise at positions with no possible later use — rank 2

**Current.** Spec L206: "Returning an existing owned binding also requires `return move value;`". Enforced
E0205 (probes `s05/fail_return_no_move.cx` local, `s02/fail_return_field_no_move.cx` field via `self`).
**Why.** Uniform rule: every transfer of an existing binding spelled `move` → greppable ownership flow.
**Evidence.** `return move x;` 2,474 sites across consumers+std, `return ok(move x)` 977. These are never
ambiguous: after `return` the local's scope ends; no reader learns anything from `move`. By contrast
`(move x).m()` 3,503 and field init `f: move y` 6,059 DO carry info (x dead afterwards, mid-scope).
**Options.**
- A keep all.
- B implicit move for `return <local>` / `return ok|err(<local>)` / tail `=> local` when operand is a whole
  local or by-value parameter (not a field, not through ref). Non-negotiable "no hidden ownership transfer":
  not hidden — the function's whole frame ends; C++11 implicit move on return, Rust, Swift do same. Borrow checker
  already treats return as last use. Fields (`return move self.name`) stay explicit (partial move of aggregate).
- C last-use implicit move everywhere (Swift-style) → rejects non-negotiable (hidden transfer mid-scope). Rejected.
**Rec: B — simplify syntax.** Enforcing site to change: E0205 path for return operand (checker move-requirement);
keep W-lint `needless move` optional. Migration: mechanical sweep (`return move x;` → `return x;`), ~3.4k sites.
Diagnostics unchanged elsewhere.

### C3. Derived structural Eq / Hash / Order — rank 3

**Current.** No derivation. Fieldless enum `==` → E0102 "needs X to implement ops::Eq" (checker.cpp
`operator_call` ~18169); `enum C impl ops::Eq { .. }` without body → E0412 "missing method 'eq'" (checker.cpp
~30263). Compiler privileges std only: auto Hash for backed enums keyed on module name `std.hash`
(see 03 §D table: checker.cpp 30083) → std gets a derive users can't.
**Evidence.** 52 hand `X.Eq.eq` impls (std+vortex+packages), each ~12 lines incl helper (`std/context.cx:38-55`
`Reason` = `reason_id` match + compare). `io::ErrorKind` has **no Eq at all** → users match instead (s20). Json
Decode already derives via `const for meta::fields` default bodies (std/json/typed.cx:199) → mechanism exists.
**Options.**
- A keep (hand impl).
- B `impl ops::Eq` with no method body = structural default body (fields compared in order, enums by tag+payload)
  written in std via `const for` reflection default methods (no compiler magic; same as json::Decode). Opt-in →
  no hidden behavior. Requires all fields Eq (E0412-style diag names field).
- C implicit Eq for every fieldless enum → silent API commitment; rejected (opt-in better).
**Rec: B — move to std (default bodies) + generalize** the std-only Hash privilege into same mechanism
(delete module-name check). Add `impl Eq, Hash` to std public enums (`ErrorKind`, `Reason` simplify).

### C4. Callable surface (closures, own Fn) — rank 4 (02 owns design; evidence here)

Findings:
1. Closure params must be typed — untyped = parse error E0003 "expected ':'" (`s09/fail_untyped_params.cx`).
   Consumers type 100%: weft 366/367, vortex 49/49, rhift 76/76 → L7.3 (contextual typing) has full demand.
2. Capture-free stored handler unspellable: `new fn [](..)` / `new fn(..)` E0423 "nothing is a fn(..) pointer and
   needs no box" (checker.cpp `boxed_closure` 11117) and fn item → `own FnMut` E0102 → dummy `let unused: u8 = 0;
   new fn [move unused]` (s11, s22). Fix: `new fn(..)` with no captures = box of zero-size env (alloc of 0 bytes
   via allocator rules) or let `fn` item coerce to `own Fn*` (stateless, no alloc: vtable + null env). Prefer
   latter (no alloc; matches `owned_closure_coercion` path in `coerce`).
3. **Parser bug**: `own` inside expression-position type args (`ArrayList<own FnMut(..)>.new()`) → E0003 at `own`
   (s22 `fail_first_try.cx`); type position OK. Fix in parser `type_arguments_follow` / expression generic args.
4. **ICE**: `&f` (f: `own Fn`) passed to `&Fn` param passes `check`, `build` dies E9000 (src/lowering/types.cpp:261)
   — `s09/ice_own_fn_as_ref.cx`. check/build divergence = trust issue (also E0209 async borrow-across-await only at
   build, manual 26 §Borrowed parameters).
5. Borrowing a ref struct into closure: E0901 "borrowing a noncopyable ref struct … into a closure is not supported"
   (s18) → move chain. Scope tasks then need `let left = move halves.left` per part.
6. Void scoped task: `s.start(fn [..]() {..})` → E0102 "a type argument must be a value type" at
   `std/thread.cx:142` with **no user span** (`s18/fail_void_task.cx`). Fix: `void` (unit) as value type for
   `JoinHandle<void>`/`Handle<void>` or checker maps instantiation error to call site.
Rec: L7.3 confirmed; add rows C4.2-C4.6 (bugs/diags). Classification: improve inference (1), generalize (2), bug (3,4,6), redesign-lite (5, 01/02 scope).

### C5. Owned interface values `own I` — rank 5

**Current.** `ArrayList<own Shape>` → E0901 "interface … used as an owned value type is not implemented"
(checker.cpp `resolve_type_shape` 5439); only `own Fn*` erased. Manual 04 "Not yet: owned interface values".
Also `&&I` receiver no auto-deref (E0102 "type Shape has no methods", `find_method` 12277) → `(*x).area()`.
**Evidence (unsafe in app code).** weft `src/di.cx:43-80,344-369`: type-erased service boxes via `u8*` +
`transmute` + `RawBoxPtr` — DI container = `Map<TypeId, own Any>` in any other language. weft
`controller.cx:189-197`: reflection writes via transmute+offset. rhift F-020: no Box → `own T` + try new.
Heterogeneous scene/component lists in vortex use enums instead (OK where closed set).
**Options.** A keep (enums / own Fn); B `own I` = fat owner (data ptr + vtable w/ drop slot), `new T as own I` explicit
alloc (no implicit heap) — same layout `AllocRef` already hand-builds (std/memory/alloc_ref.cx DROP/SIZE/ALIGN slots:
the pattern exists in unsafe std code); C `std::any::Any` only (downcast) — subset of B.
**Rec: B — generalize** (own Fn → own I), then `Any` in std on top; deletes weft di.cx unsafe + alloc_ref.cx manual
vtable math. Plus auto-deref one level for method calls on `&&I`/`&&T` (receiver only, like `&self` autoref).

### C6. Error adaptation — rank 6 (L7.5)

Evidence: pass-through `ok(x) => ok(x)` arms vortex 383, std 366, p-veyl 157, weft 129, thoth 109; remap
`err(e) => err(..)` thoth 110, std 71. `??` on Result → E0102 "null-default left operand must be optional" (s19).
No let-else: `if let r = lookup(..) { r } else { return err(..); }` (s12). Closure bodies can't use `try` when
signature is plain `Result` (s16 `db.transaction(fn(tx): Result<..> { match .. })`).
Rec: L7.5 as written (`map_err`, `context`) + `Result.ok(): T?` (enables `??` + `if let`) + let-else
`let x = e else { return err(..); };` (syntax, Swift guard / Rust let-else). `try` in closure whose return type is
`Result<T,E>` = same as `T fails E` (unify the two spellings: `fails` sugar for Result return).
Classification: move to std (adapters) + simplify syntax (let-else).

### C7. Iteration ergonomics — rank 7

- Adapters are free fns (`std/iter.cx`, `<ref I: Iterator, ref P: FnMut..> from inner, pred`) → inside-out
  nesting (s08). Methods E0100. Rec: interface default methods on `Iterator` (`map/filter/count/sum`) — default
  bodies exist now → generalize. Free fns stay as impl.
- `for (x in slicemut)` / `for (h in list)` with `list: &mut ArrayList` yield shared refs → E0104 when mutating
  (s08, s18, s22). Rule: `for` over a `SliceMut` value or `&mut C` binding should pick `iter_mut` (Rust IntoIterator
  for `&mut`). Rec: improve inference (iteration of exclusive view yields `&mut`).
- Iterating `for (p in image)` array yields `&u32` → `sum += *p` (s18) fine but surprising vs Go/Swift value iteration; keep.

### C8. `.get()` on Shared / guards — rank 8 (L7.2)

`.get()` counts: p-rhift 2086 (shared 307, arc 118), weft 372, vortex 313 (59 guard), std 608. s17:
`my_rx.get().lock().get().recv()`. Spec SH13 "no auto-deref" (std/shared.cx:99, std/sync/mutex.cx:177).
L7.2 Deref design covers it; evidence confirms demand. Keep `.lock()` explicit (sync visible); only deref hops.

### C9. Imports, naming, discoverability — rank 9 (05 owns std)

- Methods live in the module, not the type: importing `StringView` without `import std::string;` hides
  `slice`/`trim` (s04). Rust: methods travel with type. Rec: method resolution searches the type's defining module
  automatically (receiver-driven lookup) — module name already known from type. Redesign-lite.
- `StringView`/`String` not in prelude though literals are `StringView` (s01).
- Re-export holes: `HttpError` (s15); `fs::write` vs `write_file` (s23); `ops::Ord` vs `Order`; `Order` doesn't
  imply `Eq` (supertrait not propagated, s06) → Rec: bounds imply declared supertraits (checker `operator_call`).
- Reserved-unimplemented keywords `spawn`, `tasks` (+ `public`, `mut`, `distinct`, `inline`) steal identifiers
  (src/parser.cpp:30); diag "expected identifier" doesn't say "reserved keyword" (s21). Rec: unreserve
  `spawn`/`tasks`/`public` (async uses executors, no `spawn` keyword planned per 04); diag names reserved word.
- V-024 open: method call on imported const parsed as type.

### C10. Borrow-annotation surface seen from consumers (cross-ref 01)

- `from` elidable (single borrowed input) still written: std 528, weft 78, vortex 59, p-veyl 32, p-rhift 16 (e.g.
  `std/sync/mutex.cx:177`, `weft/src/binding.cx:1451`). Elision works (s03 probes) → lint W "redundant from" +
  sweep. Classification: improve docs + lint.
- Receiver views `self: &mut T.{a, &b}`: 0 consumer uses → candidate **deprecate/remove** (01 §4-5 decides).
- Returning `&R` of ref struct/enum E0902 (s26) → 01 scope.
- E0204 temporary receiver `map.get(&k) ?? &0` (s05) = L3.2.

### C11. Async from a consumer seat — rank 10 (04 owns design)

- No `join`/`select`/`race` in std::task (grep `std/task/*.cx`: none). Only concurrency path = `unsafe
  LocalExecutor.spawn_in` (std/task/local.cx:130, SAFETY: neither moves) or threads. Every app writing 2 parallel
  requests needs `unsafe` → violates "unsafe out of app code". Rec: safe structured `task::join(a, b)` /
  `join_all(slice)` / `select` ops (pinned in parent frame, no alloc) → move to std.
- E0301 on `spawn_in(&mut Task<fallible op>)` (s19) = result-obligation tracking over-approximates Task<O>
  (borrowing.cpp:6594 `evaluate`, m_ob_call_result). Bug.
- Two `Context` types (`std::task::Context` poll ctx vs `std::context::Context` cancel) → naming clash; rename
  poll one `task::Cx`/`Waker ctx` (05).

### C12. Unsafe in application code — why

| site | why | safe fix |
|---|---|---|
| weft `src/di.cx:43-80,344-369` | type-erased service storage | C5 `own I` / `Any` |
| weft `src/controller.cx:189-197` | construct struct from reflected fields | std `meta::construct` via `const for` default body (like json Decode) |
| weft `src/controller.cx:1885-1915` | launder `&raw input_slot` via usize to share slot between 2 sibling closures | `Cell<T?>` + `replace` (proved s10) → sweep (no lang change) |
| vortex `vortex_worldgen/src/structure_gen.cx:92,110,2560,2600,2627` (20 sites) | `StringView.from_utf8_unchecked(b[0..end])` | std `slice/trim/split` exist → stale code sweep |
| vortex `kiln_core/src/math/noise.cx` | FFI FastNoise2 (V-006 no autovec, 9.42x) | keep (C interop is the point) / SIMD |
| vortex http_tcp.cx 33, kiln os_audio.cx 32, win32_window 14 | OS FFI | keep; bind-c |
| any async concurrency | `spawn_in` | C11 safe join |
| `weft/src/router.cx:746` | RequestContext ref struct can't be stored in boxed closure | L7.4 scope-bounded own FnOnce |

App-level unsafe w/o FFI reason → 3 language gaps (own I, reflection construct, structured async) + 2 sweeps.

### C13. Clean — keep (protect)

linear structs + E0208 (s24, s13 Txn); `wraps` one-step error enums (s14); single-input `from` elision (s03);
`from a, b` multi-source (s03); scoped threads borrowing locals + `split_at_mut` (s18); channels + AtomicShared
workers (s17 first try); Arena + ArenaList + reset freeze (s26); Store generational handles (s23); C interop
(s27 first try); explicit allocator `AllocRef` (s25); `unsafe fn` body not unsafe ctx; `defer`; `discard` of
results (keeps E0301 obligation — but see 07 for needless-discard lint L8.2).

## 3. Compiler / std bugs found (all new unless noted)

| id | repro | symptom | where |
|---|---|---|---|
| B1 | `s09_higher_order/ice_own_fn_as_ref.cx` | check OK, build E9000 ICE | src/lowering/types.cpp:261 |
| B2 | `s19_async/fail_spawn_fallible.cx` | E0301 false positive on `&mut Task<fallible>` | src/borrowing.cpp:6594 `evaluate` |
| B3 | `s18_scoped_concurrency/fail_void_task.cx` | E0102 inside std/thread.cx:142, no user span | instantiation diag |
| B4 | `s22_event_dispatch/fail_first_try.cx` | `own` in expr type args → E0003 | src/parser.cpp `expr` |
| B5 | s16 private fields + `query_as` | runtime failure, no compile error (Record inferred over private fields) | std/sql + meta::Record inference |
| B6 | std/memory/core.cx:283 comment | "default body waits for L7" stale | doc |
| B7 | manual 04 "Not yet: default bodies"; spec L981 "own Fn… E0901" | stale | docs (L6.2) |

## 4. Ranked top findings

1. No `&mut T → &T` coercion (C1) — 774 `&*` in vortex; trivial fix in `coerce`.
2. `return move local` noise (C2) — 3.4k sites, zero info.
3. No derived Eq/Hash (C3) — 52 hand impls, std enums lack Eq, std-only privilege.
4. Callable gaps + 3 bugs (C4) — capture-free handler unspellable, closure params always typed, ICE B1, parser B4, diag B3.
5. No `own I` (C5) — root of weft DI unsafe.
6. Error adaptation (C6) — 900+ pass-through arms; `Result.ok()`, let-else.
7. Iteration: `for` over exclusive views yields `&`; adapters free fns (C7).
8. `.get()` chains (C8) → L7.2.
9. Import/discoverability (C9): receiver-driven method lookup; reserved keywords.
10. Async: no safe join/select → unsafe in apps (C11).

## 5. Proposed roadmap tasks

| id | objective | files | steps | tests | acceptance | deps | risk |
|---|---|---|---|---|---|---|---|
| L-DX.1 | `&mut T → &T` coercion | src/checker.cpp `coerce`; spec §6 | generalise SliceMut branch to any `&mut T`→`&T`; spec rule | positive arg/let/field/return; E0202 write-while-shared; borrow_model seeds | `fail_no_mut_to_shared_coercion.cx` compiles; vortex suite green | – | low |
| L-DX.2 | implicit move on `return local` | checker move rule; spec L206/227 | accept whole local / by-value param operand of return, ok/err, tail arm; fields unchanged | probe both fail_return_* (local passes, field still E0205); drop-order test | sweep std + packages + vortex | L0.1 | low-med (drop timing identical: return already last use) |
| L-DX.3 | opt-in derived Eq/Hash/Order | std/ops.cx default bodies via `const for`; checker 30083 std.hash privilege removed | default `eq` body over meta::fields; enums by tag+payload | `probe_enum_eq.cx` passes; field-not-Eq diag | std `ErrorKind`, `Reason` simplified | L7 default bodies (exist) | med (generic default bodies perf, L4) |
| L-DX.4 | capture-free `own Fn*` | checker `boxed_closure`, `owned_closure_coercion` | fn item / `new fn(..)` no capture → own Fn with null env, no alloc | s11 fail_* pass; alloc count 0 | dummy captures removed (weft sweep) | – | low |
| L-DX.5 | fix B1/B2/B3/B4 | lowering/types.cpp, borrowing.cpp, parser.cpp, checker instantiation diag | each: regression test from corpus file | 4 corpus files as C++ regression tests | all 4 behave | L0.1 | low |
| L-DX.6 | `own I` + `std::any` | checker 5439, lowering vtable drop slot; std/any.cx | owned fat ptr, `new T as own I`; then Any downcast | E0901 file passes; drop runs once; Transfer rules | weft di.cx unsafe gone | L9.2 audit | high (layout, Transfer) |
| L-DX.7 | `for` over exclusive view yields `&mut`; Iterator default methods | checker for-loop iteration choice; std/iter.cx | | s08/s18/s22 fail_* pass | | L7 | med |
| L-DX.8 | receiver-driven method lookup + reserved word cleanup | checker `find_method`; parser.cpp:30 | search defining module of receiver type; unreserve spawn/tasks/public; diag "reserved keyword" | s04 w/o `import std::string`; s21 fail passes | | 05 | med (ambiguity rules) |
| L-DX.9 | safe structured async join/select | std/task (04 design) | | s19 without unsafe | | 04 | med |
| L-DX.10 | corpus as regression + doc examples | `tests/ergonomics/` (exists: double_buffer, pairwise_collision) | copy 27 scenarios + fail_* with expected rc/diag | runner asserts rc | each L-DX row flips its fail_* to pass | – | low |

ROADMAP L rows affected: **L7.3** (closure typing: evidence 100% typed, parse-level rejection → must also accept
untyped params syntactically), **L7.5** (add `Result.ok()`, let-else, try in Result closures), **L7.2** (Deref
demand numbers), **L7.4** (router.cx:746 + capture-free handler L-DX.4), **L7.1** (+ derived Eq L-DX.3 subsumes
eq_sv sweep partly), **L3.2** (s05 `?? &0`), **L6.2** (B6/B7 stale docs; reserved-word doc), **L8.2** (needless
discard: vortex 9012 discards — measure needless share first), **L4** (check/build divergence B1/E0209 → `check`
should run the lowering-legality pass), new L-DX.1..10 (slot under L3/L7).

## 6. Rejected ideas

- Last-use implicit `move` everywhere (Swift) → hidden ownership transfer mid-scope (non-negotiable).
- Implicit `discard` of results → loses E0301 obligation (protected feature per review §2 "checked result obligations").
- Implicit Eq for all fieldless enums → silent public API commitment; opt-in `impl Eq` instead.
- `unsafe { }` as expression (`let p = unsafe {..}`) — F-015 rejected by design; s25 shows statement form costs 1
  indent level only → keep.
- Auto-deref of `.lock()` (implicit sync) → hidden sync (non-negotiable); only `.get()` hops via Deref.
- Exceptions / `?`-style implicit error conversion → `wraps` one-step stays exact.
- Removing `<ref T>` / `from` for consumers: consumers barely write them (counts §0) → cost is std-author cost; 01 decides.

## 7. Open questions

- C2: should `return move self.field` (by-value `self` method consuming self) also be implicit when `self` is by
  value? (self dies at return too) — lean yes; field of `&mut self` stays explicit.
- C1: coercion inside generic `<ref T>` inference — does `&mut X` bind `T = &mut X` or `&X`? Need rule (Rust: no
  coercion during inference).
- B5: should `meta::Record` inference require pub fields at compile time (static_assert like json::Decode)?
- How many of vortex's 9012 `discard` are needless (L8.2 lint) vs obligation? Measure before syntax change.

## Scenario sources

`C:/repos/tmp/lang-review/consumers/scenarios/`: s01_basics, s02_structs_methods, s03_borrowed_views,
s04_borrowed_aggregates, s05_generic_containers, s06_generic_fns, s07_interfaces, s08_iteration, s09_higher_order,
s10_closures, s11_stored_callbacks, s12_error_propagation, s13_resource_cleanup, s14_files, s15_network_request,
s16_db_transaction, s17_worker_threads, s18_scoped_concurrency, s19_async, s20_cancellation, s21_ecs_update,
s22_event_dispatch, s23_asset_loading, s24_gpu_resources, s25_custom_allocator, s26_arenas, s27_c_interop
(each `main.cx` + `fail_*`/`ice_*`/`probe_*` variants). Tools: `C:/repos/tmp/lang-review/consumers/tools/`.
