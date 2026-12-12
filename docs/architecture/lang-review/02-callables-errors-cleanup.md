# 02 — Callables, cleanup, errors (lang review, cairn 16a3fbaf5)

Scope: user prompt §6 (callables), §8 (cleanup), §11 (errors). Breaking changes allowed (lead directive 2026-12-11):
migration = work item, never a reason to keep a worse design.

Evidence base:
- Probes: `C:/repos/tmp/lang-review/callables/pNN_*/main.cx`, run with `bash C:/repos/tmp/lang-review/callables/run.sh <dir> [check|run]`
  (prebuilt `C:/repos/cairn/build-release/clynxc.exe`, Dec 10 build; default frontend; `--frontend=cxx` gives the same verdicts where cross-checked).
- Consumer scan: `python -I C:/repos/tmp/lang-review/callables/scan/scan.py` → `scan/scan.txt`; error-arm classifier `scan/errmap.py`.
  Roots: packages (334 kLOC), vortex-crux (4.1 MLOC, generic-heavy), rhift (184 k), veyl (89 k), ProjectThoth (55 k), std (240 k).
  Dot-dirs (`.claude` worktrees), `out/` and `reference/c3` excluded (first pass without the exclusion double-counted Thoth 4x).
- Regex counts are approximate (±10 %); each headline number is backed by sampled `path:line` sites.

Caveat: the brief cites "the 8 universal rules in the user prompt"; that text was not given to this investigator. §2.1 uses
a reconstruction (R1–R8); lead should map them onto the user's wording.

---

## 1. Callables

### 1.1 Current model (verified)

| Form | Syntax | Repr / dispatch | Enforced by |
|---|---|---|---|
| fn pointer | `fn(A): R` | 1 ptr, native CC, copyable | spec §11 l.751; parser `signature` |
| C fn pointer | `extern C fn(A): R` | 1 ptr, C ABI; no call interface (E0423) | spec l.749, l.1254 |
| non-capturing literal | `fn(x: i32): i32 => x+1` | coerces to `fn(A): R` (R4d d2) | `src/parser.cpp:5440 closure_literal` lifts to `$closureN` module fn |
| borrowing closure | same literal, names locals | anonymous `ref struct` env of `&x` / `&mut x`; capture mode **inferred** from use | `src/checker.cpp:13148 scan_closure` (D746: assigned / receiver / called / passed flags) |
| moving closure | `fn [move a, move b](..)` | owned env; plain struct if all moved | parser 5444 (only `move` entries legal) |
| Fn / FnMut / FnOnce | **inferred from body** | `Fn ⊂ FnMut ⊂ FnOnce`; FnOnce when body moves a noncopyable capture out | scan_closure `consumed`; E0414/E0423/E0201 |
| generic callable param | `<F: Fn(A): R>(f: F)` | mono instance per closure type, direct call, inlinable | spec l.750; manual 18:109 |
| erased borrow | `&Fn(A): R`, `&mut FnMut(A): R` | fat ref {env, vtable}; no alloc | manual 18:266 |
| owned erased | `own Fn/FnMut/FnOnce(A): R` from `new fn [move ..]` | heap box via global allocator (visible `new`) | E0207 all-owned rule, `checker.cpp` |
| thread / scoped | `F: FnOnce(): R + Transfer` (owning), `ref F: .. + Transfer` (scoped) | Transfer bound cancels the implied `ref` | spec l.981 (R8.1, R8.3) |
| C callback + context | `export C fn cb(ud: void*, ..)` + `ffi::UserData<T: Share>` | manual; no closure→C conversion | `stdlib/std/ffi.cx:279` |

Already inferred today (keep): shared vs exclusive capture, Fn-kind, nested-closure capture chaining, closure-in-generic
instance generics, `R` type args of bounds from the closure's own signature (`thread::start(fn(): u64 {..})` binds R).

Must be written today: every closure parameter type, the return type (even for `=>` bodies), every owning capture
(`[move x]`, also for copyable `x`), the Fn-kind in every callee signature, `new` for heap storage.

### 1.2 Friction evidence

| Metric | packages | vortex | std | note |
|---|---|---|---|---|
| closure literals | 681 | 1113 | 101 | thoth 10, rhift 58, veyl 6 |
| …with written return type | 504 | 878 | 55 | param types 100 % (grammar requires) |
| capture lists `fn [..]` | 348 | 238 | 42 | 100 % are `move` (only legal entry) |
| `new fn` (heap closures) | 80 | 0 | 14 | weft DI / handlers |
| `ref F: Fn..` without Transfer (redundant: spec l.668 "Fn bound implies ref") | 57 total (packages+vortex+std) | | | |
| `transmute<usize>(&raw ..)` address smuggling into closures | 27 | 0 | 4 | weft `controller.cx:2766` |
| `.create(fn ..)` arena-stored closures | ~40 | | | rhift graph, veyl `rhift_graph.cx:455` |

- Position of literals: ≈742 in argument position, 136 `let` (65 with a typed `let`), 1 `return` → **>85 % have an expected
  type at the literal** (scan; regex counts in `scan/`). Contextual typing would cover almost all of them.
- Capture-list sizes (all consumers): 1:303, 2:141, 3:84, 4:60, 5:21, 6:17, ≥7:10 (max 18).
  Worst case `vortex-crux/kiln/src/render/session/windowed.cx:3202`: 17 names written 3× (param, `[move ..]`, body `move ..`)
  — every capture is moved out in the body, so the list is pure redundancy.
  `veyl/src/render/rhift_graph.cx:463`: 10 captures, all copyable (ptrs, keys, u64) → listed only because the closure is
  stored; also raw `const DeviceCore<B>*` captures + recursion (`emit_steps_rec`) instead of a loop to dodge borrow captures.
- Real annotation noise, `vortex` `retain`:
  `self.accepted_seq.retain(fn(c: &SectionCoord, a: &mut AcceptedMesh): bool => world.section_at(*c) != null && ..)`.
- Inconsistent callee kinds in std: `ArrayList.retain` / `Deque.retain` / `Map.retain` take `Fn`, `OrderedMap.retain` /
  `OrderedSet.retain` take `FnMut` (`stdlib/std/collection/*.cx`); `SliceMut.sort_by` takes `Fn` (Rust: FnMut). The callee
  author picks the kind by hand; too-strict picks reject FnMut callers (E0414) for no reason.

### 1.3 Bugs / footguns found (probes)

- **B1 false E0301** (`p26f`): calling a closure through `&mut FnMut(i32): Result<void, E>` → caller gets
  `E0301 a result must be handled` on its `return` even with the result `discard`ed. Same via `&Fn` works (`p26e`); generic
  `F: FnMut(..): Result<..>` works (`p23`). Both frontends agree (C++ path verdict identical) → checker bug, not parity.
- **B2 `fails` unspellable in callable types** (`p21`): `F: FnMut(i32): void fails E` → E0003 (`>` expected); `f: &mut FnMut(i32): void fails E`
  as a param → E0003 (`fails` parsed as the outer fn's). Spec l.749 says "`fails E` may follow the result type". Workaround
  `Result<void, E>` works. Zero consumer uses of `Fn(..) .. fails` (grep) — the shape users reach for is unusable.
- **B3 `=>` closure without return type is silently `void`** (`p24`): `let f = fn(v: i32) => v * 2; f(3);` compiles, value
  dropped (`parser.cpp:5533 plain_void` → expression statement). Passing it to `F: Fn(i32): i32` then gives a confusing
  E0414 "`$closure0$env` does not implement Fn(i32): i32" (`p02`), naming an internal type.
- **B4** E0414 messages expose `p02::$closure0$env`; should print the literal's span + inferred signature.

### 1.4 Options per sub-concept

**(a) Contextual closure typing (L7.3) — recommend: improve inference**

- Keep: 100 % param annotation. Simple parser lift (`parser.cpp:5482 signature(f)` needs types at parse time).
- Proposed: a closure literal's missing parameter / return types come from the expected type at that position: a bound
  `F: Fn(A): R` after substituting the callee's already-inferred type args, `&Fn..`, `own Fn..`, `fn(A): R`, a typed `let`,
  a struct field, a return type. Return type: from context, else from the `=>` expression's type (closures only — named fn
  signatures stay written: they are API). Block-body closure with no context: annotate (E-code "cannot infer closure
  parameter type here; annotate").
  - Inference order per call: non-closure args → callee type args → closure params → closure body → remaining type args
    (e.g. `U` in `Iter.map`). Purely local to one call expression → no whole-program, no new incremental key (closure is
    part of the enclosing body's fingerprint already).
  - Runtime: zero (same monomorph, same env). Build time: one extra pass over arg list; unmeasured, expect noise-level.
  - Implementation: parser keeps lifting but records "untyped param"; checker fills `Function.parameters[i].type` at the
    use site before checking the body. Clynx frontend already threads `expected` into `closure_value`
    (`compiler/src/check/body.cx:2415`). A literal used twice (bound to `let`, passed to two callees) types from the first
    use = Rust rule; or require annotation for untyped `let` literals (simpler; recommend).
  - Fixes B3 (return type inferred or required).
- Rejected: `|x|` syntax (two closure spellings); inference from callee body (API instability).

**(b) Move-capture inference — recommend: improve inference (2 narrow rules)**

- Rule M1: a capture the body moves out (`move x`) is captured by move. Today that is E0205 "list it with move" — the
  compiler already knows the answer. Ownership transfer stays visible (the body says `move x`). Rust does the same.
- Rule M2: in an *owning* context — `new fn`, argument to a non-`ref` bound (`F: .. + Transfer`), `return` — a **copyable**
  capture the body only reads is copied. Noncopyable captures in owning contexts still need `[move x]` (or M1).
  No hidden ownership transfer (copies of Copy types only), no alloc.
- `[move x]` stays for: moving a noncopyable value the body only borrows (e.g. keep-alive `AtomicShared`), or mutating
  an owned copy.
- Effect on evidence: `windowed.cx:3202` list disappears (M1); `rhift_graph.cx:463` list disappears (M2).
- Diagnostics: later use of `x` → E0201 with note "moved into the closure at L:C because its body moves it".
- Option rejected: `[move]` = move everything (C++ `[=]`): hides which names transfer.

**(c) Where Fn / FnMut / FnOnce must be spelled — recommend: keep in signatures, add lint + sugar**

- Must stay explicit at API boundaries (bound / `&Fn` / `own Fn`): it is the contract; inferring from the callee body breaks
  separate compilation + API stability.
- Add lint "bound stricter than body needs": a callee that calls `f` only sequentially through an owned / `&mut` param
  should take `FnMut`; a callee that calls once should take `FnOnce`. Local, per-fn. Sweep std (`retain`, `sort_by`).
- Sugar (cross-lane with generics investigator): bare `f: FnMut(A): R` param type = anonymous bound `<F: FnMut(A): R>(f: F)`.
  Today it is a reserved E0901 whose message already suggests the bound (`p03`). Same codegen; removes one generic param
  per callback API. Distinguishes cleanly from `&FnMut` (erased).
- Drop the redundant `ref` on Fn bounds (57 sites) via lint; the "Transfer cancels implied ref" rule (spec l.981) is a
  hidden special case → consider making `ref` always explicit for closure bounds instead (one rule: `ref` = may borrow).
  Open question; either is consistent, today's mix is not.

**(d) Borrowed erased FnOnce (L7.4) — recommend: generalize to `&mut FnOnce(A): R`**

- Today: `&FnOnce` = E0901; std works around with `unsafe erase_borrowed_once` (`stdlib/std/os/windows/service.cx:576`,
  transmute + copy_nonoverlapping + forget on an `F?` slot).
- Proposed: `&mut FnOnce(A): R` = fat ref {env, vtable(call_once, drop)} to a caller-owned `F` slot with a drop flag;
  calling consumes the referent (flag cleared), a second call E0201; if never called the caller drops it at its scope end.
  Loans of F last as long as the `&mut` (ordinary rules) → scope-bounded, no heap, no refcount. With `+ Transfer` it can
  run on another thread for the call's duration (same rule as scoped threads).
- Deletes `erase_borrowed_once`; serves "run this borrowed job once on that thread / service / dispatcher".
- `own FnOnce` remains for escaping storage.

**(e) Function pointers + C interop — recommend: keep ABI, generalize generic-fn values**

- Keep `fn(A): R` (native CC) and `extern C fn` separate; never convert implicitly (constraint: no silent ABI change).
- Gaps (probe `p40`): a generic fn cannot become a pointer (E0901, manual 18:531), `export C fn` cannot be generic (E0609),
  explicit type args `trampoline<F>` = "parsed but not checked" (E0901). So a closure → C callback needs a hand-written
  `export C fn` per closure type (79 `export C fn` in consumers; 10 files use `UserData`).
- Proposed: allow an instantiated generic fn (incl. a generic `export C fn` that is never header-exported) as a pointer
  value with explicit type args. Then std ships, in library code only:
  `ffi::callback<F: FnMut(i32)>(f: &mut F): (extern C fn(void*, i32), void*)`. Explicit C ABI, one instance per F,
  caller owns `f` (loans tracked). Same mechanism also fixes "non-capturing closure naming a type param → pointer" (E0901).

**(f) Fallible callbacks — recommend: fix B2, keep semantics**

- `try` inside a closure returns from the closure (C-like, local) — keep. Wraps apply inside closures (`p30`).
- Make `Fn(A): R fails E` parse in bounds and `&Fn`/`own Fn` param types (B2); the ambiguity with the enclosing fn's
  `fails` is resolved by parenthesizing the callable type `(&mut FnMut(A): R fails E)` or by the rule "a `fails` after a
  callable type in a parameter list binds to the callable" (params end at `,` / `)`, so no real ambiguity).

**(g) Async callbacks — defer to L10, consolidation note**

- Today: async closures, async fn in interfaces = E0901 (async.md table row 5). Draft D1139 adds `AsyncFn*` (3 more
  interfaces). Justified only by *lending* (returned op borrows the closure env). Consolidation option: one call family
  where the result may be a `ref type` borrowing `self` (lending `Fn`), so `AsyncFn(A): R` = `Fn(A): Op<R> from self`
  spelled as a std alias. Open question for L10.7; keep D1139 if lending `Fn` costs more checker special cases.

### 1.5 Current vs proposed code

Collection iteration
```clynx
// current
self.accepted_seq.retain(fn(c: &SectionCoord, a: &mut AcceptedMesh): bool => world.section_at(*c) != null && world.section_incarnation(*c) == a.inc);
let lens = it.map(fn(s: &String): usize => s.len());
// proposed (L7.3)
self.accepted_seq.retain(fn(c, a) => world.section_at(*c) != null && world.section_incarnation(*c) == a.inc);
let lens = it.map(fn(s) => s.len());
```
Sorting
```clynx
// current
order.as_mut_slice().sort_by(fn(a: &usize, b: &usize): Ordering => keys[*a].cmp(&keys[*b]));
// proposed (+ std sort_by takes FnMut)
order.as_mut_slice().sort_by(fn(a, b) => keys[*a].cmp(&keys[*b]));
```
Event listeners / stored callbacks
```clynx
// current
struct Button { on_click: own FnMut(&ClickEvent); }
let id = self.id;                       // copyable
b.on_click = new fn [move id](e: &ClickEvent) { log_click(id, e); };
// proposed (M2 copies `id`; params from field type)
b.on_click = new fn(e) { log_click(id, e); };
```
UI callbacks (borrowed, not stored)
```clynx
// current
UI.with(fn(ui: &mut Ui) { ui.label("hi"); });
// proposed
UI.with(fn(ui) { ui.label("hi"); });
```
Thread creation
```clynx
// current (windowed.cx:3202, 17 names × 3)
thread::Builder.new().name("vortex-render").start(
    fn [move init, move ready_sync, /* 15 more */](): SurfaceStats? => render_worker_entry<B>(move init, move ready_sync, /* .. */));
// proposed (M1: body moves them → captured by move; R from bound)
thread::Builder.new().name("vortex-render").start(
    fn() => render_worker_entry<B>(move init, move ready_sync, /* .. */));
```
Job execution (scoped, borrowed run-once on another thread)
```clynx
// current: unsafe erase_borrowed_once(&raw mut held) → own FnOnce (service.cx:555-564)
// proposed (L7.4)
fn run_service_boxed(name: StringView, main: &mut FnOnce(&Context): i32 + Transfer): i32 fails ServiceError;
return run_service_boxed(service_name, &mut main);   // main: F local, borrowed for the call only
```
C interop
```clynx
// current: one hand-written export C fn per callback + UserData
export C fn on_item(ud: void*, x: i32) { unsafe { let s = UserData<State>.borrow_raw(ud); s.add(x); } }
c_each(n, on_item, data.as_raw());
// proposed: generic fn values (std library helper, explicit C ABI)
var add = fn(x: i32) { sum += x; };
let (cb, ud) = ffi::callback(&mut add);
unsafe { c_each(n, cb, ud); }
```
Async callbacks (L10.7)
```clynx
// current: E0901 (no async closures); workaround = named async fn + fn pointer, no captures
// proposed (D1139 or lending Fn)
server.route("/u", async fn(ex) { return await get_user(ex, &db); });
```
Error-producing callbacks
```clynx
// current: `fails` unspellable in bounds (B2) → Result<..> spelling; full annotations
fn each<F: FnMut(i32): Result<void, LoadError>>(var f: F, n: i32): void fails LoadError;
each(fn(x: i32): void fails LoadError { let v = try parse(x); sum += v; return ok(); }, 4);
// proposed
fn each(f: FnMut(i32): void fails LoadError, n: i32): void fails LoadError;
each(fn(x) { let v = try parse(x); sum += v; return ok(); }, 4);
```

---

## 2. Cleanup

### 2.1 Universal rules (reconstruction) — verified + exceptions

| # | Rule | Verdict | Evidence |
|---|---|---|---|
| R1 | Every owned value has one owner; `move` transfers cleanup duty | holds | E0201 / E0205 (`borrowing.cpp`); p10 cond move uses drop flag (`lowering/statements.cpp:69`) |
| R2 | Every owned value is cleaned up exactly once | holds except X1–X4 | p10, p11 (replace / reassign / discard) |
| R3 | Cleanup = one reverse sequence of locals + defers | holds | p10 "drop 2, defer 1, drop 1"; `lowering/statements.cpp:150-170` |
| R4 | Cleanup runs on every non-panic exit (fallthrough/return/try/break/continue) | holds | p10 |
| R5 | `defer` evaluates args + receiver at registration, call at exit | holds; see X6 | p25 "defer sees 1" after `x = 5` |
| R6 | Destructors + defers cannot fail or suspend | holds | E0210, E0303 (`checker.cpp:21780`) |
| R7 | Linear values must be consumed on every success exit | holds except X5, X7 | E0208 `borrowing.cpp:2643 fail_linear`; p12 |
| R8 | Panic aborts; no cleanup anywhere | holds | p14 (exit 3, no drop/defer); spec l.514 |

Exceptions (complete list found):
- X1 `memory::forget` skips drop (safe for non-linear; E0102 on linear) — `memory/core.cx:72`.
- X2 Destructuring `let T { .. } = move v` skips `T`'s destructor (only in T's module) — the *only* way for a linear type
  with a rollback destructor to commit without running it (p11 needed it; spec l.543, l.571 "by-value self consumer still
  runs the destructor").
- X3 `process::exit`, panic, and detached threads at process end: owned values never dropped (p13: detached thread's
  `Noisy 60` never dropped; `process.cx:25` documents BufWriter data loss).
- X4 `Uninit<T>` never drops; `ArrayList<linear T>.destroy_empty` **panics** if non-empty (runtime, not static).
- X5 Linear relief on error exits applies only to a failing `try` or a *literal* `return err(..)`; `return sub();` with a
  live linear is a success exit → E0208 even when `sub` fails (D-C322; p12 A). Correct but surprising; document.
- X6 `defer` holds its receiver / argument loans until block end: `defer b.flush(); b.push(4);` → **E0202** (p16).
  The canonical defer use (clean up a resource you keep using) is rejected. Result: `defer` count = 0 in packages,
  vortex, rhift, veyl, std; 23 in Thoth, all with shared `&pool` args. Diagnostic also says "shared loan" for a
  `self: &mut` receiver (p16) — wording bug.
- X7 Async: `defer` in an `async fn` = E0901 (p20). Cancellation (dropping a suspended op) drops live locals incl. linear
  ones through their destructor (`lowering/async.cpp:282 drop_async_frame`, no linear check) → cancel is a third
  "non-success exit" with no doc in manual 07 / 26 (cancel-drop order tested: `tests/test_compiler.py:22250, 22406`).
- X8 Types with `drop fn` cannot be partially moved (E0206) or matched by value (E0206 for enums) — consistent with R2.

### 2.2 Cleanup behavior matrix

✓ = cleanup runs (probe), ✗ = no cleanup, E = compile error, — = n/a. Order always reverse registration.

| value kind \ exit | fallthrough | return | try-error | break | continue | panic | cancel (drop op) | thread exit |
|---|---|---|---|---|---|---|---|---|
| owned w/ `drop fn` | ✓ p10 | ✓ p10 | ✓ p10 | ✓ p10 | ✓ p10 | ✗ p14 | ✓ tests 22250/22406 | ✓ joined/finished thread drops closure captures p13; ✗ detached at process end p13 |
| `defer` | ✓ p10 | ✓ p10 | ✓ p10 | ✓ p10 | ✓ p10 | ✗ p14 | E (E0901 in async fn, p20) | ✓ (fn exit on that thread) |
| linear | E0208 unless consumed p12 | E0208 (success) / ✓ drop on literal `return err` p11 | ✓ destructor p11 | E0208 p12 | E0208 (same rule) | ✗ | ✓ destructor, obligation silently waived (X7, lowering) | `JoinHandle<linear R>` must be joined (manual 23:78) |
| partially moved | ✓ rest dropped p10 | ✓ | ✓ | ✓ | ✓ | ✗ | ✓ (flags per slot) | ✓ |
| partially constructed (`try` in field init) | — | — | ✓ initialized fields dropped p13 | — | — | ✗ | — | — |
| borrowed | loans end | loans end | loans end | loans end | loans end | — | op's loans end | scoped thread loans end at scope end |
| `own FnOnce` never called | ✓ captures dropped once (manual 18:436) | ✓ | ✓ | ✓ | ✓ | ✗ | ✓ | ✓ |

Explicit destroy = `discard move x` (drops now; p11). `discard x` without `move` = E0205. Replace = `memory::replace`
(caller owns old; p11). Assignment drops old first (p11 "drop 7" before "assigned").

### 2.3 Resource examples (how each is written today → gap)

| Resource | Today | Gap / recommendation |
|---|---|---|
| File | owner `drop fn` closes; fallible flush is an explicit `finish() fails` | make `BufWriter` linear (forces `finish`) or document loss; `process::exit` loses buffered bytes |
| Socket | drop closes; async cancel = drop op | — |
| DB transaction | `linear struct Txn` + rollback `drop fn` + commit via destructuring (X2) | fine once consumer may opt out: allow `consume self` / destructuring as the documented "commit" idiom; async commit waits L10 |
| GPU resource | rhift: 26 `linear struct` (`packages/rhift/src/core.cx:559+`) consumed by `abandon` / device destroy | works; heavy `(move x).f()` noise (below) |
| Lock | guard `drop` unlocks; panic aborts → no poisoning | keep |
| Buffer / temp alloc | arena scope; `ArenaList` sealed op | — |
| Partially constructed | fieldwise cleanup ✓ (p13) | keep |
| Foreign resource | `drop fn` calling C free; `UserData<T: Share>` for callbacks | generic trampolines (§1.4e) |
| Deferred cleanup of in-use resource | `defer` rejected (X6) | redesign defer (§2.4) |

Consuming-call noise (cross-lane with ownership): `(move x).method(..)` = 14,496 sites in vortex, 1,124 packages,
619 rhift — dominated by `(move h).join()`, `(move txn).commit()`, `(move b).build()`. Flag to ownership investigator.

### 2.4 `defer` — recommend: redesign to lazy (Swift / Zig) semantics

- Current (spec l.552): eager args, borrows held to block end, call only; no blocks.
- Why it exists: Go-style eager capture avoids "value changed before exit" surprises; borrow tracking keeps it safe.
- Cost: the most common pattern fails (X6); users avoid defer entirely (0 uses in 4 of 5 codebases).
- Options:
  1. Keep + doc (status quo; feature stays unused).
  2. Lazy: `defer stmt;` / `defer { .. }` = the statement is checked and emitted at each exit of the block, using values
     current at exit; no captures, no loans held between registration and exit (the borrow checker treats it as a use at
     each exit edge). Body: no `return` / `break` / `try` out, no `await`; results must be handled (`discard` ok).
     Teach as "paste this code at every exit". Zero runtime cost (inlined at exits; code size = N exits, same as today's
     lowering which already emits per exit).
  3. Hybrid: lazy receiver / place args, eager value args — two rules to learn; rejected.
- Recommendation: option 2 (redesign; breaking: eager-arg semantics change — migrate the 23 Thoth sites, behavior
  equal for them). Also unblocks async (`defer` slots no longer need arg storage across awaits: D1134 simplifies).

### 2.5 Linear types — keep, two improvements

- Keep the model (E0208 on success exits, destructor on error exits).
- Add "consumer that skips the destructor" without destructuring every field: e.g. a `consume self;` statement legal only
  in the type's module (spells X2 explicitly). Today's rollback-destructor + commit pattern needs `let T { .. } = move self`.
- Document cancellation as an error-like exit (X7) in manual 07 + 26 and the L7.6 table.

---

## 3. Errors

### 3.1 Current (verified)

`T fails E` = `Result<T, E>`; `ok()/err()`; `try` (exact type or one-step `wraps`); must-handle E0301; `discard`;
`Option.ok_or` the only optional→result step; no Result methods at all (std has no `result` module; `Result.m` methods
are rejected: `p31` → `unknown type 'Self'`, the parser's sealed-owner list is Slice/SliceMut/Option, `parser.cpp:5556`).
Spec l.505 still says "explicit mapping, for example `.map_error(convert_error)`" while manual 09:229 says "there is no
`map_err`" → contradiction. Error-return traces: specified (spec l.512, `std::debug::error_trace()`) but **not implemented**
(no symbol in `src/`, `runtime/`, `stdlib/`).

### 3.2 Friction evidence

- Error-mapping arms (`err(e) => err(..)` / `=> { return err(..) }`), classified (`scan/errmap.py`, 1,712 arms):
  fn(e) mapping 32 %, constant variant dropping cause 28 %, fresh value dropping cause 21 %, mapping with extra args 13 %,
  variant with cause + context 5 %, identity rethrow 2 % (could be `try`).
  → **49 % of mappings throw the cause away**: `wraps` allows one variant per source type (E0304), so two variants from the
  same source (e.g. `library_load_failed` / `symbol_lookup_failed` from one `DylibError`,
  `rhift/samples/common/src/win32_window.cx:107,120`) cannot both keep it.
- Exact `let v = match f() { ok(v) => v, err(e) => { return err(g(e)); } };` shape: vortex 114, std 196, thoth 57, packages 12.
- Result→optional by hand (`err(_) => null`): packages 88, vortex 75, std 12; ignored err arm `err(_) => {}`: packages 676,
  vortex 282, std 115.
- `discard` 57,593 in vortex (1.4 / 100 lines): top targets `cli.poll`, `fs::remove_file`, `io::println` — results ignored
  on purpose. Must-handle stays (safety of intent), but L8.2 lint + a `Result.ignore()`-free model is right.
- `wraps` use is low (26 packages, 157 vortex): the one-variant restriction pushes users to manual mapping.

### 3.3 Options

**(a) Library adapters (L7.5) — recommend: do it, but it needs two enablers**
- Probe `p30`: a free generic `map_err<T, E, F, G: FnOnce(E): F>(r: Result<T, E>, g: G): T fails F` works today with
  `try map_err(parse(raw), fn(e: ParseError): LoadError => .parse { line: line, cause: e })`.
- Enabler 1 (compiler, tiny): admit `Result` as a sealed std owner like `Option` → methods `r.map_err(f)`, `r.ok()`
  (→ `T?`), `r.err()`, `r.is_ok()`, `r.unwrap_or(v)`, `r.or_err(e)` (replace error, drop cause — the 49 % case).
- Enabler 2: L7.3 contextual typing; without it the closure annotation erases the gain.
- Proposed spelling: `let v = try parse(raw).map_err(fn(e) => .parse { line, cause: e });`
  `let lib = try dylib::open(p).or_err(.library_load_failed);`  `let m = build_scene_mesh().ok();`
- `context(msg)`: only with a std error-with-context type (no mandatory dyn); keep as a typed variant field instead
  (`.parse { line, cause }`) — rejected as generic API (would need dyn or allocation).
- No syntax, no implicit conversion; C programmers read it as a function call.

**(b) `wraps` — keep exact, allow named selection**
- Keep: one implicit wrap per type (predictable). Add nothing implicit. Multi-variant same-cause → explicit
  `.map_err(fn(e) => .symbol_lookup_failed { cause: e })` (needs (a)). Classification: keep.

**(c) Error-return traces — implement or delete from spec (L6.2)**
- Spec promises them; absent. Recommend implement (debug/fast-dev default, per-thread ring, zero cost on success path):
  biggest debuggability win for a no-exceptions language (Zig precedent). Else remove the paragraph.

**(d) Errors in closures / async / cleanup**
- Closures: `try` returns from the closure (keep); fix B1, B2.
- Async: `try await` works (manual 26:75). Keep.
- Fallible cleanup: destructors / defers cannot fail (keep); the pattern is linear + explicit `finish() fails`.
  With lazy defer (§2.4), `defer { discard f.flush(); }` is the explicit-ignore form.
- C interop: C status → enum via `ok_or` / explicit match; keep. Panic across C: `--deny-panic-from` (L9.5).
- Borrowed errors: `fails &E` / views in errors — not probed; out of time; open question.

---

## 4. Ranked top findings

1. **`defer` is effectively unusable for its main job** (X6: receiver loan held → E0202); 0 uses in 4/5 codebases.
   Redesign to lazy `defer stmt|block` (§2.4).
2. **Closure annotation load**: 100 % params + 74–79 % returns written; >85 % of literals have an expected type → L7.3
   is high value, local, zero runtime cost. Also fixes silent-void `=>` closures (B3).
3. **Capture lists are mostly redundant**: body-move (M1) + copyable-in-owning-context (M2) inference removes them
   without hidden transfer (17-name × 3 case in vortex).
4. **Error mapping noise is real and half of it discards causes**; L7.5 needs Result methods (compiler sealed owner) +
   L7.3 to pay off. Spec/manual contradict on `map_err`; error-return traces specified but missing.
5. **Bugs**: B1 false E0301 through `&mut FnMut(..): Result<..>`; B2 `fails` unparseable in callable types;
   B4 internal `$closure0$env` in diagnostics; defer E0202 note says "shared loan" for `&mut` receiver.
6. **`&mut FnOnce` (L7.4)** replaces the only unsafe closure eraser in std with a safe, alloc-free form.
7. **Generic fn values / generic C trampolines** missing → closure-to-C callbacks need per-type hand code.
8. **Cancellation waives linear obligations silently** and `defer` is banned in async fns — document now, fix in L10.
9. Std callback kinds inconsistent (`retain` Fn vs FnMut, `sort_by` Fn); 57 redundant `ref` on Fn bounds.

## 5. Proposed roadmap tasks (rows: change L7.3, L7.4, L7.5, L7.6; add L7.7–L7.11; add to L3 / L6 / L10)

- **L7.3 (expand) Contextual closure typing + `=>` return inference.** Files: `src/parser.cpp` (closure_literal, untyped
  params), `src/checker.cpp` (call-arg inference order, closure param fill), `compiler/src/syntax/grammar.cx`,
  `compiler/src/check/body.cx` (closure_value expected). Steps: grammar → checker fill from bound / `&Fn` / `own Fn` / fn
  ptr / field / typed let → return from `=>` → error code for no-context. Tests: each context kind; generic `U` from body
  (`Iter.map`); untyped `let` rejected; `=>` without return type and no context → error (B3 regression); both frontends
  agree. Accept: std + packages sweep drops annotations at ≥80 % of literals; build-time delta on vortex edit bench ≤1 %.
  Deps: L2 parity for closures. Risk: medium (inference order).
- **L7.4 (concretize) `&mut FnOnce(A): R [+ Transfer]`.** Files: checker call-interface conformance, lowering vtable
  `call_once` + drop flag. Tests: call once / twice (E0201) / never (caller drops) / cross-thread scoped / loans held.
  Accept: `erase_borrowed_once` deleted. Risk: medium (drop flag + vtable).
- **L7.5 (expand) Result methods.** Compiler: `Result` sealed std owner (`parser.cpp:5556` list + Clynx grammar). Std:
  `std/result.cx` `map_err, or_err, ok, err, is_ok, is_err, unwrap_or, unwrap_or_else`. Fix spec l.505 + manual 09:229.
  Tests: try + map_err chain, wraps unchanged, no implicit conversion. Deps: L7.3. Risk: low.
- **L7.6 (inputs ready)** Use §2.2 matrix + §1.1 table; back every cell by a trace test (p10–p16 are ready seeds).
- **L7.7 (new) Lazy `defer`.** Spec §9 rewrite, parser (block form), borrow check as use-at-exit, lowering emits body at
  exits. Tests: `defer b.flush(); b.push(4);` accepted; value seen at exit; no control transfer out (error); results
  handled; async after L10.1. Migrate 23 Thoth sites. Risk: medium.
- **L7.8 (new) Move-capture inference M1 + M2.** checker `scan_closure` (`consumed` → moved), owning-context detection.
  Tests: E0205 cases become accepted; E0201 note; mutation of inferred copy rejected. Risk: low-medium.
- **L7.9 (new) Generic fn values + generic `export C fn` (non-header) + `ffi::callback`.** Tests: pointer to instance,
  C trampoline per closure type, ABI unchanged (`--emit-llvm` diff). Risk: medium (symbol naming, incremental keys).
- **L7.10 (new) Callable bound hygiene.** `fails` in callable types (B2); bare `f: FnMut(..)` anonymous bound; lint
  "bound stricter than needed"; lint redundant `ref`; std sweep (`retain`, `sort_by`). Risk: low.
- **L7.11 (new) Linear `consume self`** statement (skip destructor, type's module only); doc X5 and X7.
- **L3.x (new bug) B1** false E0301 via `&mut FnMut(..): Result` (`p26f` minimal repro); **B4** closure env names in
  E0414; defer E0202 note wording.
- **L6.2 (add)** spec destructor block shows `drop File { .. }` with owned `self` (spec l.528-539) vs real
  `drop fn T(self: &mut T)`; `.map_error` mention; error-return traces implement (new L7 row) or delete.
- **L10 (add)** defer in async fn (D1134) simplified by L7.7; cancellation × linear rule decided + tested (async.md
  phase A cancel tests should include a live linear).

## 6. Rejected ideas

- `|x|` closure syntax: second spelling; `fn(x) =>` with inference covers it.
- Inferring Fn-kind of a *callee's* parameter from its body: breaks API stability / separate compilation.
- Implicit `new` / boxing of escaping closures: hidden allocation.
- Implicit capture-by-move of noncopyable values in escaping contexts: hidden ownership transfer.
- Closure → `fn(A): R` / `extern C fn` conversion via hidden thunks + globals: hidden state, ABI surprise.
- `errdefer`: already rejected (D-C307); linear + owner drop covers it, lazy defer + success flag covers the rest.
- Implicit error conversion graph / `From`-style `try`: violates "no implicit conversions"; `wraps` + `map_err` suffice.
- Mandatory `dyn Error` / `context()` with allocation: violates no-hidden-alloc; context lives in typed variants.
- Unwinding panics to run cleanup: keeps abort model (simpler, smaller code, C-compatible).

## 7. Open questions

- Untyped `let f = fn(x) => ..` with later use: infer from first use (Rust) or require annotation (recommended)?
- Make `ref` explicit on every borrowing closure bound vs keep "Fn implies ref unless Transfer"?
- Lending `Fn` vs separate `AsyncFn*` family (D1139)?
- BufWriter: linear (forces `finish`) vs drop-flush-ignore-error?
- Borrowed error payloads (`fails &E`, view fields) — not probed.
