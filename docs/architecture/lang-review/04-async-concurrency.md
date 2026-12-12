# 04 — Async + concurrency review

Scope: async fn / await / `task::Operation` model, executors, reactors, cancellation, `std::context`, cleanup,
frame stability (E0209, D1058/D1088, draft D1127 pinning), structured concurrency, threads, Transfer/Share of
operations. Base: cairn main `16a3fbaf5`; prebuilt `build-release/clynxc.exe` (Dec 10, close to main). Async v2
draft: branch `refs/heads/docs/async-v2`, `C:/repos/cairn/.claude/worktrees/async-v2/docs/architecture/async.md` (cited
"draft §x"). Probes: `C:/repos/tmp/lang-review/async/pNN_*/main.cx`, run via `sh run.sh <dir> run|check|build`
(same dir; output in `<dir>/out.txt`). User directive 2026-12-11: breaking changes allowed → migration is a work
item, never a reason to keep a worse design.

## 0. Probe ledger (what works today)

| Probe | Shape | Result |
| --- | --- | --- |
| p01 | `try await` chain, `task::block_on` | runs (exit 42) |
| p02 | frame-local `u8[64]` view passed to awaited child (`pump`) | **E0209** |
| p09 | `var b = Buf{}; await read_into(c, &mut b)` (lend local to child op) | **E0209** (check + build) |
| p18 | target shape `let r = try await get(url); return ok(try await r.text());` | **E0209** at `r.text()` |
| p17a-d | E0209 bypass attempts: closure capturing local, `if let r = &mut local`, sync fn returning ref struct of local, `match &mut local` binding | all **E0209** — the check is robust |
| p10 | poll op once, `move` it, `memory::swap` with another op, poll again | runs (42) — D1088 "ops move between polls" is real; sound only because E0209 bans self-borrows |
| p03 | `async fn` requirement in an `interface` | **E0003** parse error ("expected 'fn', found 'async'") — not a "not yet" diag |
| p05 | `async fn [k](x) {..}` closure | **E0003** "expected identifier" |
| p04 | recursive `async fn` | **E0901** "needs the recursive call boxed" — no boxing facility exists (dead-end hint) |
| p06 | `async fn main` | **E0901** good message ("write fn main() that runs block_on(run())") |
| p07 | `await` in `gen fn` | **E0920** |
| p08 | `async gen fn` | **E0003** parse error |
| p12 | `defer` in an `async fn` that awaits | **E0901** (`async_transform.cpp:803-805`) |
| p15 | user-written generic `join(a, b)` op over two borrowed-param ops | runs (44) — join/select are library-expressible today (when children borrow params, not locals) |
| p16 | `ex.spawn_in(&mut slot)` without `unsafe` | **E0830** (spawn_in is `unsafe`, `local.cx:130`) |
| p11 | `task::block_on` on a leaf completed by another thread after 500 ms | **>1,000,000 polls in 500 ms** (exit bucket 3): busy spin, 1 core at 100 % |
| p13 | `let g = m.lock(); await ...; use g` (std Mutex guard across await) | **accepted** (spec §12 says guards cannot cross await) |
| p13b | poll once on main holding guard, finish on scoped thread | runs (42): unlock on another thread; memory-safe (futex mutex, no owner) but spec rule unenforced |
| **p14b** | `async fn holds(s: Shared<u32>)` (non-Transfer Cell-counted rc) → op moved into `thread::start` | **accepted, runs** — **soundness hole** (see C4) |
| p14c | control: closure moving `Shared<u32>` into `thread::start` | E0863 (correct) |
| p14d | op with `&Shared` borrowed param → scoped thread | E0863 (borrowed params ARE fields at check time) |

## C1. Core model: `Operation` / `poll` / `Context` / `Waker`

**Current.** `task.cx:206-212` `interface Operation { type Output; fn poll(self: &mut Self, cx: &mut Context):
Poll<Output>; }`. `Waker` = data word + 3-fn vtable by value (`task.cx:51-54`, D1080), `Share + Transfer`
(D1062). `Context` = ref struct {waker, optional `&mut Reactor`} (`task.cx:114-117`). `async fn` call → noncopyable
`<f>$op` struct (`checker.cpp:17549-17604`), ref struct iff a param borrows; body → state machine
(`async_transform.cpp`, lowering `lowering/async.cpp`). No runtime, no alloc, nothing linked without `import
std::task` (rule 11b) — matches the non-negotiables.

**Why.** Rust-style poll model = zero-alloc, executor-agnostic, freestanding-capable; the right base for systems
code. Third-party review agrees (review md:261).

**Friction.** Ordinary users see `task::Context`, `Poll`, `Waker` only when writing leaves; `async fn` users only see
`block_on`. Name clash `task::Context` vs `std::context::Context` (draft §1 #2; 152 std + 72 test sites).

**Options.** (a) keep; (b) rename `task::Context` → `task::Cx` + split `task::waker` (draft D1126/D1131); (c) hide
poll entirely behind a trait users never implement (impossible: custom leaves/executors are a stated goal).

**Recommendation: keep + (b).** Classification: keep / consolidate (name). Breaking OK → do the rename in one sweep.

## C2. `task::block_on` busy-poll

**Current.** `task.cx:216-227`: `Waker.noop()`, `while(true) poll`. `OsReactor.block_on` (`reactor.cx:460-472`)
waits in the poller. Leaves without a reactor *block inside poll* (`timer.cx:57-66` Sleep; rhift
`async_wait.cx:198` FenceWait); `context.cx:720-737` Done deadline progresses "only under a busy-polling executor".

**Evidence.** p11: >1 M polls / 500 ms on a cross-thread-completed leaf = full core burn. Two "block_on"s with
opposite idle behavior (review md:261 confirms). 25 `block_on` sites in rhift (9 `task::`, 16 reactor).

**Options.**
1. Keep, document. Cheapest; still a CPU trap for the most-reached-for API.
2. **Parking `block_on`**: waker = per-thread parker (`sys::futex_wait/_wake` already exist, `thread.cx:490-500`;
   Windows `WaitOnAddress`). Parker lives in a per-thread record with stable address for program life (slot table
   + generation; wake on stale = no-op, as D1062 requires; never a stack address — a stack parker would be woken
   after `block_on` returned = UAF). Cx gets a minimal timer capability (inline min-heap in `block_on`'s own
   storage, bounded) so `Sleep` / deadlines work by parking with timeout instead of blocking in poll.
   Spin version kept, renamed `task::block_on_spin` (freestanding / tests) + `task::block_on_with(&mut P: Park,
   op)` for embedded (WFI / interrupt park).
3. Make `block_on` = `OsReactor.block_on` (hidden OS poller per call: hidden resource; rejected).

**Recommendation: 2.** Leaves never block inside `poll`: an IO leaf under a non-IO executor returns
`io::ErrorKind.unsupported` immediately (predictable) instead of blocking silently. Cost: one futex word per
thread, 0 alloc per call. Classification: redesign. Tests: p11 shape → ≤ 3 polls; cross-thread wake; stale wake
after return (ASan); Sleep under block_on parks (CPU time ≈ 0); freestanding target links no futex.

## C3. Frame stability: E0209 today, flow-based pinning (draft D1127)

**Current.** E0209 is enforced in the shared post-frontend pass `async_transform.cpp:720-789` (`frame_loans`;
`held_by_await` + `last_use` across `suspensions`), not in the borrow checker, so both frontends get it. Ops may
move between polls (D1088; p10 proves `move` + `memory::swap` of a suspended op is accepted and runs). Sound today
because no frame value may hold a loan on the frame across an await (p17a-d: closure, `if let`, ref-struct
return, `match &mut` all caught). Executors already poll in place (`task.cx:216`, `reactor.cx:460`,
`local.cx:130-150` unsafe raw address). OS-facing state (AFD `IoStatusBlock`) lives in the poller
(`poll.cx:165,442`), not in ops → leaves are address-independent today.

**Why it exists.** No moved-after-poll checker yet (spec:794). E0209 is the conservative safe subset.

**Friction (decisive).** The *ordinary* async shapes fail: lend a local buffer to a child (p02, p09), call an async
method on a local you just awaited (p18 = the review's own target example), `join` children borrowing locals.
Std workaround in `std/sql/async_sql.cx`: every primitive takes `AtomicShared<AsyncConnBox>` "-> zero E0209"
(`async_sql.cx:509`), 92 `AtomicShared<AsyncConnBox>` + 90 `.lock()` on single-thread code: atomic refcount + mutex
+ busy flag purely to dodge E0209 — the opposite of "no hidden cost". 159 `async fn` in std (8 files).

**Draft D1127 in one line.** `fixed` trait on every async op (structural); first pinning use (`await p`,
`p.poll(cx)`, `&mut p` to a `pin` param) sets flow fact `pinned(p)` until overwrite / storage end; moves of
pinned places and handing them to non-`pin` `&mut` rejected (draft E0210); `Operation.poll(pin self)`.

### Soundness audit of D1127 (scenario → draft → gap → fix)

| # | Scenario | Draft covers? | Fix needed |
| --- | --- | --- | --- |
| 1 | `move p` after poll | yes (move site) | — |
| 2 | move of containing struct / prefix | yes (prefix lookup as `moved_at`) | — |
| 3 | `memory::replace/swap(&mut p, ..)` | yes: pinned place → non-`pin` `&mut` = error at call site; generic bodies stay free | — |
| 4 | field projection | structural: Fixed fields stay pin-ref, others plain `&mut` | — |
| 5 | `if let` / `match` bindings into pinned place | inherit | — |
| 6 | nested child op in frame slot | structural Fixed | — |
| 7 | generic `O: Operation` | maybe-Fixed, conservative; checks at caller of non-pin params → separate-compilation friendly | — |
| 8 | **pinning use through non-tracked places**: `list[i].poll(cx)` (index op returns `&mut`), `*cell.get_mut()`, raw ptr deref; then `list.push()` reallocates → moved self-ref frame | **no** (draft names only "reached through a non-pin reference param") | Rule P1: a pinning use is legal only on a *tracked place* = local / by-value param + structural projections (fields, enum payloads, fixed-array elements as whole array) + `*b` of an `own` held in a tracked place + `*r` of a pin-ref. Anything else = error. Heap collections of ops then go through std types with `pin` methods (Group, slab) whose unsafe is audited once |
| 9 | **`own` box escape**: pin `*b`, `consume(move b)` (box move allowed), callee does `move *b` | **no** (flow fact can't follow the box into callee) | Rule P2: moving a Fixed value out of an `own` box is always an error (drop / replace-in-place only). Box move stays free |
| 10 | **pin-ref returned**: `fn Task.op_mut(pin self): &mut O from self` → caller gets plain `&mut O` → `replace` | **no** | Rule P3: a reference returned `from` a `pin` param whose referent is Fixed is a pin-ref at the call site (inherit through `from`) |
| 11 | **pin-ref stored**: into a ref-struct field, closure capture, `Cx`, generic `T = &mut Op` (Select over `&mut fut`) | **no** | Rule P4: a pin-ref may not be stored (field init, capture, generic arg by value) — error. `select` takes ops by value. `pin` field modifier = later, on evidence |
| 12 | bitwise copy | **no** | Rule P5: Fixed ⇒ not `Copy` / `Plain` / transmutable in safe code (structural) |
| 13 | **frame drop order** with self-borrows (guard borrowing frame-local mutex; child op holding `&mut buf`) | not mentioned | `drop_async_frame` drops slots in reverse slot order (`lowering/async.cpp:282-292`). Today harmless (no self-borrow). After lifting E0209 it is safety-critical: slot order must = declaration order incl. `$await` child slots, and D1085 layout overlap must not reorder drops. Add ASan tests per state |
| 14 | leak / `memory::forget` | `forget(move p)` = move → rejected; leaked box never reused | drop guarantee holds → `@task::fixed` OS-address leaves sound iff their drop cancels + waits for the kernel |
| 15 | scope exit, loop re-init, reassign `p = new` | old dropped in place, fact cleared | — |
| 16 | repeated poll after ready | P0012 panic (`lowering`, observed p13 first version) | — |
| 17 | cancellation (drop mid-state) | drop in place | — |
| 18 | thread move of pinned op (`fn [move op]`) | move rule | — |
| 19 | interface methods other than `poll` on Fixed types taking `&mut self` (`Task.take`) | inherit only for `poll` | std audit: every `&mut self` method of a type that can hold a Fixed value by value gets `pin self` or `&self`; the check lists them (draft A1.4 "list leaves it flags") |
| 20 | unsafe executors (raw address thunks) | contract | debug-only address stamp assert in poll thunks (`P0008`-class, off in release) |

### Alternatives

| Option | Safety | Runtime | Build / incremental | Teach | Verdict |
| --- | --- | --- | --- | --- | --- |
| A. Keep E0209 | sound (p17) | hidden costs pushed to users (AtomicShared + Mutex in async_sql) | none | simple rule, blocks ordinary code (p18) | reject as end state |
| B. Rust `Pin<P>` + `Unpin` | sound | 0 | types only | wrapper noise, projection crates | reject |
| C. Explicit pinned places (`let pin mut x`, `&pin mut T` ref kind; Rust "pinned places" / pin-ergonomics) | sound | 0 | local | one keyword per place users must write | partial: adopt the **ref-kind** idea for params (`pin`), keep places inferred |
| D. **D1127 flow-inferred pinning + P1-P5** | sound with the audit fixes | 0 (no word, no check at runtime) | local, per function; facts beside `moved_fields` | users of `async fn` see nothing; leaf / executor authors see `pin self` | **recommend** |
| E. Heap frames (Swift/Kotlin/.NET) | sound | hidden alloc per call | — | simple | reject (rule 11a) |
| F. Address stamp: frame stores `&self` at first poll, each poll compares, mismatch panics | sound if drop glue also checks (mismatch → leak frame, never run drops through stale self-refs) | +1 word/frame, +1 cmp/poll | 0 | nothing to learn | reject as primary (runtime failure where a compile error is possible); **keep as debug assert** for unsafe executors |
| G. Self-relative offsets | unsound: refs escape into sync callees / C (draft §2.1) | — | — | — | reject |

**Where to implement.** Pinning uses occur in *sync* code too (executors, combinators), so it cannot live only in
`async_transform`. Today two borrow checkers exist (`src/borrowing.cpp`, `compiler/src/borrow/flow.cx`; L2 parity
debt: 12 borrow diffs). Recommend a **single shared post-check pass** (like `async_transform`, after the bridge) that
walks every function for pin facts: one implementation, no parity drift. If that pass cannot see moves precisely,
implement in both and add to L2 parity corpus.

**E0210 collision.** Taken: `diagnostic_index.inc:216` "invalid destructor result or effect"; emitted
`parser.cpp:5694,5706`, `borrowing.cpp:9554`. Free (checked: not in the index, not emitted in `src/` or
`compiler/src/`): **E0211**, E0865, E0922, E0923. Proposal: pin violation = **E0211**; keep E0210 = destructor;
E0209 stays (gen fn + text loses the "D1088" ledger ref → note). Register via L1.3 before any code lands.

**Recommendation.** D1127 + P1-P5 + drop-order guarantee + E0211, shared pass. Classification: redesign (frame
model) / improve inference. Then lift E0209 for `async fn`.

```crux
// today: E0209 (p18)                         // proposed: compiles, nothing new to write
async fn download(url: StringView): String fails HttpError {
    let r = try await http::get(url);
    return ok(try await r.text());           // r is a frame local; r.text() borrows it across await
}
```

**Open.** P4 bans `select(&mut a, &mut b)` loops (Rust `&mut fut` idiom); revisit with a `pin` field modifier
only on server evidence. Pinned-fact join is union (maybe-pinned = pinned): fine for ops, could surprise for
`Task` slots reused in loops (reassign works).

## C4. Operation Transfer/Share inference — soundness hole (NEW)

**Evidence.** p14b compiles and runs: `async fn holds(s: Shared<u32>)` (Shared = Cell-counted, contains raw
`Block*`, not Transfer — control p14c gets E0863) yields an op that `thread::start` accepts. Cause:
`checker.cpp:17583-17595` gives the op struct, at check time, **only the borrowed parameters as fields**; by-value
params and locals are added later by `async_transform` (`op.fields.clear()` then re-filled,
`async_transform.cpp:822-830`), after Transfer / Share bounds were checked. So the structural marker check sees a
near-empty struct. Same for any local live across an await (e.g. a `Shared` clone, a thread-affine handle,
`MainThread`-guarded values). Moving such an op to another thread while the original rc lives on → non-atomic
refcount race. Applies to every executor that will ever run ops on another thread and to `thread::start(fn [move
op] ...)` today.

**Options.**
1. Compute op markers from the transformed frame (Rust auto-trait leakage): body change flips a caller's verdict →
   body → interface dependency, breaks per-function incremental reasoning.
2. **Signature-determined + body-checked**: op is `Transfer` iff every param type is Transfer; the transform (it
   knows every slot type, `async_transform.cpp:822`) then errors if any frame slot (local live across an await,
   child op) is not Transfer: new code **E0865** "`s: Shared<u32>` is kept across `await` in a Transfer
   operation; mark `@task::local async fn` to make the op non-Transfer". `@task::local` (or similar) = op never
   Transfer. Same for Share (rarely matters: ops polled via `&mut`). Local reasoning, no body leak, no new
   incremental edge.
3. Ops never Transfer (only thread-local executors). Kills future MT executors / `blocking::Pool` handoff.

**Recommendation: 2**, before any other L10 work (independent, small). Classification: fix (safety). Tests: p14b
→ E0865; same with `@task::local` → E0863 at `thread::start`; Transfer local live only between awaits → ok;
generic instance with non-Transfer T → per-instance check.

## C5. Structured concurrency, spawn

**Current.** No `spawn` / `spawn_local` / `spawn_blocking` / `join` / `select` in std (grep). Only `unsafe
LocalExecutor.spawn_in(&mut Task)` (`local.cx:130`), caller storage, O(capacity) scan per tick (`local.cx:167`).
Spec §12 promises `tasks { spawn }` + 7 scope rules (spec:773-805). p15: a library `join` works today over
param-borrowing children.

**Target.** `let m = task::spawn(load_models()); ...; try await m;` — start early, await later, borrow-safe, no
alloc, no global runtime.

**Options.**
1. Global `task::spawn` (tokio): needs ambient executor + heap frame + `'static`-like Transfer → violates 3
   non-negotiables. Reject.
2. Draft: inline `join/select` leaves + `Group` (executor-linked, fixed-capacity slot table, linear) (D1135/1136).
   Good for dynamic counts (servers). Does not give "start now, await later" for a few children without a Group.
3. **`async let` (Swift SE-0317 shape), in-frame children**: `async let m = load_models();` places the child op in
   a slot of the *parent frame* (size known statically, 0 alloc), polls it at every parent suspension point and on
   `await m`; scope exit (any path) drops unawaited children (abort, sound) — graceful via `defer await` (C7). Wake
   = parent's waker (same task). Fallible child Output not awaited = compile error (spec rule 2). Borrow-safe by
   ordinary loans (child holds its args' loans until awaited/dropped → E0202 on conflicting parent use). Needs
   pinning (child frames live in pinned parent frame; children borrowing locals). Replaces spec `tasks { spawn }`
   (D1146 already drops the block).

**Recommendation.** 2 + 3: `join/select` library (ship early, p15 proves it), `async let` for static fan-out
(compiler: frame slots + poll-set at suspensions), `Group` for dynamic fan-out; `spawn_in` becomes safe (`pin
slot`). No global spawn. `spawn_blocking` = explicit `task::blocking::Pool` value (D1145, agree).

```crux
async fn prepare_scene(a: &Assets) fails LoadError {     // proposed
    async let stone = load_texture(a, "stone.png");     // starts at the next suspension, in this frame
    async let wood = load_texture(a, "wood.png");
    let s = try await stone;
    let w = try await wood;
    use_textures(&s, &w);
    return ok();
}
```

Classification: generalize (spec `tasks{}` → `async let`), move to std (join/select/Group).
**Order fix for L10:** roadmap row lists "3 structured concurrency → 4 lift E0209". Borrowing children = frame-local
borrow across await = E0209 (p09 shape). So pinning must land before borrow-capable `async let` / `Group`; only the
param-borrow `join/select` can go first.

## C6. Cancellation, `std::context`, deadlines

**Current.** Drop = cancel (abort): `lowering/async.cpp:282-292` drops live slots via flags. Graceful cancel only by
explicit `&context::Context` threading; `Done` op (`context.cx:747`); each deadline = one OS timer; Windows
`OsReactor` caps at 63 handles → 64th deadline silently gets no wake (`context.cx:728-733`, `reactor.cx:511-516`);
drop-thread rule on `Done` (`context.cx:734-737`).

**Draft.** Ambient ctx in `Cx.scope` (D1129), std leaves check `cx.reason()` per pending poll, `timeout / shield /
cancel_scope` wrappers, `checkpoint` for CPU loops; `block_on(&ctx, op)` (D1130); timer heap (D1143).

**Assessment.** Agree D1129 (no compiler insertion at await, errors flow through `try`), D1143 (heap; fixes the
63-cap correctness bug — schedule early, it is a bug not a feature). Adjust D1130: `block_on(op)` with root ctx =
`Context.none()` plus `block_on_ctx(&ctx, op)` — ordinary devs should not pass a ctx to run a toy. Leaf rule cost
(1 acquire load/poll) must be measured (draft bench 1, ≤ 1 %).

**Required trace tests (row 5):** cancel before first poll; at each suspension state; after a partial move (today
partial moves across await are refused, `async_transform.cpp:806-808` → keep refused or test); during `try`
propagation; after completion (drop of a ready op); cancel of a pinned child inside `async let`; graceful vs abort
counters. Classification: keep model, improve (timer heap, ergonomics).

## C7. Async cleanup

**Current.** `defer` refused in awaiting `async fn` (p12, E0901). No async drop.

**Draft.** D1134 sync `defer` across awaits (agree). D1132 `async drop fn`: implicit awaits at every scope exit,
shielded with 5 s grace; collections / sync code / `gen fn` get only the sync drop. D1133 no `async defer`.

**Concerns with D1132.** (1) Hidden suspension points: an `async fn` gains awaits that are not in the text → local
reasoning and latency predictability suffer (a cancelled request may sit 5 s in invisible cleanup). (2) Context-
dependent semantics: the same `AsyncTlsStream` sends close_notify in a frame but not inside an `ArrayList` or a
sync fn → two meanings for one type. (3) Soundness does not need it: sync drop (abort) already keeps every scope
rule (children dropped before borrows end).

**Options.** (a) D1132 as drafted; (b) **`defer await expr;`** (visible suspension, shielded under executor grace,
same lowering as D1132's exit-edge awaits, no new item kind); linear types can force a consuming
`await x.close()` on success paths; (c) both.

**Recommendation: (b) first, (a) only on G5.1 evidence.** Inverts D1133. Classification: simplify. Group / `async
let` graceful join = `defer await g.close()` or default abort.

## C8. Guards and thread-affine values across await

**Evidence.** p13 accepts a `MutexGuard` live across await; spec §12 says ordinary guards cannot. p13b: unlock
on another thread runs (futex mutex, no owner → memory-safe), so the risk is deadlock on single-thread executors
(task A holds lock, suspends; task B on same thread blocks in `lock()` → executor stuck), not UB.

**Recommendation.** General mechanism, not a MutexGuard special case: type attribute `@task::not_across_await`
(Rust `must_not_suspend` precedent) checked by the transform (it already knows live-across slots) → **E0923**.
Apply to `MutexGuard`, `RwLock` guards, cell borrow guards, `MainThread` access tokens. Async-aware lock
(`task::Mutex`) later, separate type. Classification: improve (enforce spec).

## C9. Syntax not-yets

| Feature | Today | Draft | Assessment |
| --- | --- | --- | --- |
| async fn in interfaces | E0003 parse (p03) | D1138 static only, `H.m.Op`, `ErasedOp` into caller storage | agree; meanwhile parse it and emit E0901 "not yet" (diag quality) |
| async closures | E0003 (p05) | D1139 `AsyncFn*` | agree, after interfaces |
| recursion | E0901 hint "box it" with no box (p04) | D1141 `task::boxed` | agree; fix hint now (name the workaround that exists: hand state machine) |
| async gen / streams | E0920 / E0003 (p07/p08) | D1140 | agree, last |
| async fn main | E0901, good text | D1142 `OsReactor` + LocalExecutor, signal-cancel | agree; only linked when used |
| `.Op` type path | — | D1137 | needed by Group / `async let` typing; agree |

## C10. Executors, reactors, game / desktop / embedded

- **Game frame loop.** `LocalExecutor.run_until_stalled` (poll each woken once) fits; add budgeted
  `run_for(budget: Duration)` / `run_polls(max)` and O(1) ready queue (draft A2.4). Long CPU ops must
  `yield_now()` (cooperative, spec rule 4).
- **Asset streaming.** Blocking file IO → explicit `blocking::Pool` (D1145). Missing bridge: `jobs::Handle` /
  `blocking` result as an `Operation` (wake on completion) so CPU jobs and IO compose; async channel / `Notify`
  for UI-thread posting (desktop) — none exist today (`sync/mpsc.cx` is blocking only).
- **HTTP / DB.** Per-core `OsReactor + LocalExecutor` shards (draft §3) fit "no hidden threads". DNS blocks inside
  poll (`async_tcp.cx:795`) → pool.
- **Embedded / freestanding.** `Operation` + `block_on_with(park)` + `LocalExecutor.using(cap, alloc)` need no OS;
  must stay linkable without `std::task::reactor` (size gate, draft bench 7).

## C11. Threads (`std/thread.cx`, `std/jobs.cx`)

`thread::scope` (`thread.cx:483`) + `jobs::Pool.scope` give scoped borrowing threads with compiler rules S1-S4
(manual 23:279-293), Transfer/Share via E0863 (p14c works). Keep. Note the only unsafe step is the type erasure in
`Scope.start` (`thread.cx:512-530`), already reviewed (R8.8). The async Transfer hole (C4) is the gap, not threads.

## Ranked top findings

1. **Soundness hole: async op Transfer/Share ignores by-value params and frame locals** (p14b;
   `checker.cpp:17583-17595` vs `async_transform.cpp:822`). Fix first (C4, E0865).
2. **E0209 blocks the ordinary async shapes** (p02, p09, p18 = review's target example) and drives hidden-cost
   workarounds in std (async_sql: 92 AtomicShared + 90 mutex locks on single-thread code). Pinning is the
   critical-path language item.
3. **D1127 is the right direction but has 5 holes as drafted**: non-tracked places (index / returned refs), `own`
   box escape, pin-ref returns, pin-ref storage, bitwise copy; plus drop order becomes safety-critical (C3 table
   #8-13). Add P1-P5 + tests before implementation.
4. **E0210 collision** confirmed → pin error = E0211.
5. **`task::block_on` busy-spins** (p11 >1 M polls/500 ms); leaves silently block inside poll without reactor.
   Parking `block_on` + timer capability + `block_on_spin` for freestanding.
6. **Roadmap order bug**: L10 puts structured concurrency before lifting E0209; borrowing children need pinning.
7. **`async let` in-frame children** deliver the target `spawn ... await` ergonomics with 0 alloc, no runtime;
   replaces spec `tasks { spawn }`.
8. Spec rule "guards can't cross await" unenforced (p13) → general `@task::not_across_await` (E0923).
9. Async drop (D1132) adds invisible awaits + context-dependent semantics → start with visible `defer await`.
10. Diag quality: `async` in interface / closure / `async gen` = raw E0003 parse errors; recursion hint names a
    facility that does not exist.

## Proposed roadmap tasks (refines L10; replaces its 8-item list)

Dependency order: L10.0 → L10.1 → (L10.2 ∥ L10.3 ∥ L10.11a) → L10.4 → L10.5 → L10.6 → L10.7 → L10.8 → L10.9 →
L10.10 → L10.11b-d. Changed rows: L1.3 (add E0211/E0865/E0922/E0923, drop E0210 plan), L10 (full rewrite below);
draft async.md calls D1127 (amend P1-P5, E0211), D1130 (amend), D1132/D1133 (invert), D1146 (→ `async let`).

- **L10.0 Op marker soundness** — objective: op Transfer/Share sound. Files: `src/async_transform.cpp` (slot
  marker check), `src/checker.cpp:17549-17604` (signature markers), parser ×2 (`@task::local`), manual 26 + 13,
  `diagnostic_index.inc`. Steps: params-only marker rule; transform checks every frame slot; attribute. Tests:
  p14b → E0865; `@task::local` op → E0863 at `thread::start`; Transfer-only frames pass; generic instance.
  Accept: p14b rejected, std + rhift build (fix flagged sites). Deps: L1.3. Risk: std ops keeping `Shared` across
  awaits need `@task::local` (migration rows). Security review: yes (safety).
- **L10.1 Diag registry + quality** — reserve E0211, E0865, E0922, E0923; parse `async` in interface / closure /
  `async gen` and emit E0901 "not yet"; recursion hint text. Tests: p03/p05/p08 → E0901; registry test (L1.3).
- **L10.2 Parking `block_on`** — `task.cx` + per-thread parker (`thread.cx` / `sys` futex), Cx timer capability,
  `block_on_spin`, `block_on_with(park)`; leaves return `unsupported` instead of blocking in poll (`timer.cx`,
  `context.cx` Done, rhift `async_wait.cx` migration). Tests: p11 ≤ 3 polls + CPU time ~0; stale wake ASan; Sleep
  under block_on; freestanding link. Deps: none.
- **L10.3 `Cx` rename + `task::waker` split** (draft A1.1-A1.2), one sweep (breaking OK). Mechanical.
- **L10.4 Pinning** — `pin` param modifier (parser ×2, AST, CxfAbi bump), `fixed` trait, pin facts with P1-P5,
  E0211, implemented as one shared post-check pass (or both checkers + L2 parity corpus). `Operation.poll(pin
  self)`; std `&mut self` audit for Fixed holders; safe `spawn_in(pin slot)`. Tests: ≥ 25-case adversarial matrix
  = C3 table rows 1-20 each accept + reject, incl. index-op poll then push, box escape via callee, pin-ref return,
  pin-ref in ref struct / closure, generic `O`, Task reuse in loop. Accept: matrix green debug + release, std
  builds, new guards fail on old compiler. Deps: L10.1, L10.3. Risk: high (memory safety) → reviewer high +
  verifier; written proof sketch in impl notes.
- **L10.5 Lift E0209 for `async fn`** + frame drop-order guarantee + sync `defer` across await (D1134). Files:
  `async_transform.cpp:720-817`, `lowering/async.cpp:282`. Tests: p02/p09/p18 run under ASan; drop order per
  state with a guard borrowing a frame-local mutex; defer on every exit + abort. Then remove the async_sql
  AtomicShared/Mutex dodge (A/B bench: expect fewer atomics / locks per query).
- **L10.6 Structured concurrency** — (a) `join/join3/select/Either` library (can ship right after L10.0; p15
  shape); (b) `async let` (parser ×2, transform: frame slots + poll-set at each suspension, unawaited fallible =
  error, scope-exit drop); (c) `Group` + `.Op` path + LocalExecutor ready queue / `running` state. Tests: borrow
  matrix E0202; children borrowing locals (needs L10.4-5); drop at every state; alloc counter flat; TSan
  cross-thread wake. Deps: (a) L10.0; (b)(c) L10.5.
- **L10.7 Cancellation** — ambient `Cx.scope`, leaf rule, `timeout/shield/cancel_scope/checkpoint/yield_now`,
  `block_on` default root ctx; trace tests (before first poll, each suspension, partial move, during `try`, after
  completion, inside `async let`). Bench: leaf check ≤ 1 % on `tcp_1000_echo`.
- **L10.8 Async cleanup** — `defer await expr` shielded under executor grace; `AsyncTlsStream` close_notify via it.
  `async drop fn` deferred to evidence.
- **L10.9 `@task::not_across_await`** (E0923) on guards / thread-affine tokens. Tests: p13 → E0923.
- **L10.10 Syntax** — async fn in interfaces (static, `H.m.Op`, `ErasedOp` caller storage), async closures,
  `task::boxed` recursion, `async fn main`, streams / `async gen` last.
- **L10.11 Runtime** — (a) reactor timer heap (fixes Windows 63-cap correctness bug; parallel lane, early);
  (b) `blocking::Pool` + DNS off the executor; (c) async channel / `Notify` / jobs-handle-as-Operation;
  (d) `LocalExecutor.run_for(budget)` for frame loops.

## Rejected ideas

- Global `task::spawn` / ambient runtime (tokio): mandatory runtime + heap frame per spawn + unstructured.
- Heap-allocated frames (Swift/Kotlin/.NET/async-trait): hidden alloc.
- Rust `Pin<P>`: wrapper noise for every user.
- Address-stamp runtime pinning as the main mechanism: runtime panic where a compile error is available (kept as
  debug assert only).
- Auto-trait leakage for op Transfer (compute from body): body → caller dependency, hurts incremental + API
  stability.
- `block_on` creating a hidden `OsReactor`: hidden OS resource per call.
- Spec `tasks { spawn }` block: `async let` covers it with no new block form.
- `async drop fn` first: invisible suspension points; revisit after `defer await` evidence.
- Keeping E0209 as the end state: forces atomics + mutexes into single-thread std code.
