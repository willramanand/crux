# 06 — Build performance, incremental reuse, compiler architecture, build identity

Investigator area: user prompt §13 (fast builds) + §14 (compiler architecture). Base: cairn `main` = 16a3fbaf5.
Own Release build: worktree `C:/repos/cairn/.claude/worktrees/lr-perf` (`scripts/build.ps1 -Configuration Release
-SkipTests`, clang 23 + Ninja, ok). Probes + raw JSON: `C:/repos/tmp/lang-review/buildperf/`.

**User directive (2026-12-11): breaking changes allowed** → summary format v4, snapshot schema, surface-hash
split, ID scheme change freely; migration = work item only, never a reason to keep the current design.

**Host caveat (applies to every ms below).** Host was saturated the whole session: `Win32_Processor.LoadPercentage
= 100`, 32 logical CPUs, other investigators' `ctest` + up to 36 `cruxc` + 27 `lld-link` processes + Defender
(`MsMpEng` ~60%). benchmark_builds.py flagged every block `CONTENDED`. Times = upper bounds, not baselines; same
10k edit link step ranged 92 → 2,168 ms between consecutive samples. **Conclusions rest on work counters**
(`borrow_work`, `units_summarized`, `bodies_unparsed`, `modules_checked`, `instances`, `cgus_built`), which are
deterministic and matched the audit's Linux numbers exactly.

---

## 1. Why work survives a private edit (the headline)

### 1.1 Current

- Reuse unit = P2 b4 *module summary* (`src/summary.hpp:1-26`). Unit takes its summary iff `predict` matches:
  keyed BLAKE3 over check context + `unit_input_digest` (`src/build_cache.cpp:360-405`: unit path, package,
  source text hash, embeds, condition inputs, symbol-import identities, **deep import interface surfaces**).
  Taken → its *plain* bodies skip type check (`checker.cpp:24143-24147`), borrow check (`borrowing.cpp:9373-9376`)
  and even parsing (lazy body spans, `BodySummaries::skips`). Stale prediction → `SummaryStale` → full rerun
  (`summary.hpp:21-26`), so a wrong summary costs time, never output.
- Eligibility = `summary_plain_function` (`src/summary.cpp:149-160`): excludes generics, owner generics, instances,
  const fn, async, generators, closures, bodiless, bodies with `const for`, single-`return` bodies (inline
  projection shape, D787).
- **Taint** (the part the audit under-weighted): a unit is written to the summary file only if *no* plain body
  in it "reported or had an effect" (`collect_summaries`, `summary.cpp:641`). Effect = `body_effect_mark`
  (`checker.cpp:140-160`) changed while checking the body: `program.body_effects` + sizes of ~20 program-wide
  registries (instances, conformances, closure envs, tuples, result shapes, async polls, const fns, ...).
  `++program.body_effects` sits on **every** `make_instance` call (lookup or creation, `checker.cpp:4532`), every
  generic call that records an `instance_call` (`checker.cpp:11816`), `make_tuple` (4899), `result_shape` (5462),
  vtable cast (11243), capturing `closure_value` (13499), async op / poll (17550, 17774, 17815), write instances
  (18411). Taint flag set at `checker.cpp:24159-24162` and `borrowing.cpp:9378-9381`.
- Consequence: **one plain body that calls any generic fn or names any generic type instance taints its whole
  unit forever** (re-tainted on every build). Generic std types (`ArrayList<T>`, `HashMap`, ...) count.

### 1.2 Evidence (measured, own build, counters exact)

Feature probe (`buildperf/taint/run_taint.py`): project = `main` + control unit `ctl` (arith) + unit `cat` with
one plain fn using the feature; build, edit only `main`'s body, rebuild. `units_summarized` = 1 → only `ctl`
reused (cat tainted); 2 → cat reused too.

| cat.cx plain fn uses | units_summarized | verdict |
|---|---:|---|
| arithmetic only | 2 | reused |
| call of own `id<T>(x)` | 1 | **tainted** |
| `ArrayList<u64>.new()` + push | 1 | **tainted** |
| `P<u64> { a: x }` (generic struct literal) | 1 | **tainted** |
| non-capturing closure literal | 2 | reused |
| tuple `(x, x+1)` | 2 | reused (tuple type already existed) |
| interface method call on concrete struct | 2 | reused |

Classic vs Vortex shape (seed 1, `--debug=none`, `CLYNX_DAEMON=off`, own build; scripts `classic_edit.py`,
`vortex_run.py`; JSON in `buildperf/ce/`, `buildperf/v1/`):

| shape | units | units_summarized on body edit | bodies_unparsed | borrow_work edit / cold |
|---|---:|---:|---:|---|
| classic 10k | 21 | 20 | 342 | 19,223 / 384,429 = **5.0%** |
| classic 100k | 201 | 200 | 3,537 | 20,201 / 3,908,268 = **0.5%** |
| Vortex 772k (3 edits) | 1,501 checked (+29 std hydrated) | **0, 1, 1** | 0 | 20,520,836 / 20,921,897 = **98.1%** |
| audit Vortex, Linux (`rss/vortex/body.json`) | 1,530 | 24 (std cache off) | 7 | 20,881,031 / 20,921,897 = 99.8% |
| audit Vortex default (`rss/vortexdev/sample1.json`) | 1,501 | 0 | 0 | 20,532,896 (98.1%) |

`instances` = 5,825 on every Vortex build (cold and edit) — identical to the audit. Our 98.1% reproduces the
audit's figure exactly; the counters are host-independent.

Source scan of the generated Vortex tree (`buildperf/scan_exclusions.py`, regex over the regular generator output;
heuristic, ± a few %):

| body class | bodies | lines | share of body lines | excluded by `summary_plain_function`? |
|---|---:|---:|---:|---|
| plain fn, no generic use | 11,518 | 232,815 | 37.9% | no |
| plain fn requesting an instance (`vortex{k}`, calls `mix`) | 1,500 | 11,812 | 1.9% | no → **taints unit** |
| plain fn with capturing closure (`gather{k}`, + `ArrayList<u64>`) | 1,500 | 19,500 | 3.2% | closure itself yes; parent **taints unit** |
| single-return fns (projection shape) | 5,635 | 16,905 | 2.8% | yes (D787) |
| generic fns (`slot`, `mix`, `apply`) | 4,500 | 40,125 | 6.5% | yes |
| test blocks, no generic use | 24,386 | 73,158 | 11.9% | no |
| test blocks calling generics (`mix`, `slot`, `vortex`) | 36,533 | 219,457 | 35.8% | no → **taint unit** |
| **units with ≥1 tainting plain body** | **1,500 of 1,512** | | | |

So in Vortex the `summary_plain_function` exclusion list costs only ~9% of body lines (generic + projection);
**the per-unit taint rule disqualifies the other ~90%**. The audit's narrative ("generics, closures, async ...
excluded") is true but points at the smaller lever. The 24 / 1 units that do get summarized are units without a
vortex layer (main, std leftovers).

Real code: 261 / 325 `.cx` files in `clynx-packages/packages` and 242 / 308 in `stdlib/std` spell a generic type
instance (`[A-Z]\w*<\w` grep; upper bound — some only in signatures). Expect real projects to look like Vortex,
not classic.

### 1.3 Why it exists

P2 b4 (comment `checker.cpp:142-145`): skipping a body that *registered* an instance or supplied a fact later
consumers need would be unsound (missing instance → link error or, worse, a missing check of the instance body;
missing closure env / tuple struct → lowering crash). Counting every lookup was the cheapest conservative
detector: "Memos are left out: they hold the same answer whoever fills them" — i.e. the authors knew lookups are
idempotent but had no record of *which* lookups a body did, so they could not replay them.

### 1.4 Other surviving work on the Vortex edit (stage view, audit Linux ms; ours contended)

| stage | audit edit ms | what it is | survives because |
|---|---:|---|---|
| resolve_and_typecheck (.bodies 2,214) | 2,532 | serial body check, every unit (`Phases::bodies`, `checker.cpp:30829`) | taint (§1.1) + generic/instance re-check |
| partition | 835 | whole-program reachability + instance placement (`main.cpp:2920`) | no per-unit partition memo; 5,825 instances re-placed |
| load_modules (.prefetch 478) | 609 | read + lex + parse all 1,512 files | lazy bodies only for summarized units → 0 |
| reference_loans | 300 | C++ borrow check | taint |
| link | 268 | lld | inherent (classic too) |
| artifact_validation + summary_verify | 239 | re-hashing every unit's input digest, store probes | whole-program recompute per edit |
| cgu_codegen | 26 | 1 CGU | — (already minimal) |

Classic benchmark, own build (`scripts/benchmark_builds.py --opts O0 --tools crux --samples 3`, `CLYNX_DAEMON=off`;
`buildperf/classic-O0.{json,log}`), every block flagged CONTENDED by the harness — medians ms, audit Linux O0 in
parentheses: 10k noop 98 (13), link-only 325 (53), one-body 2,925 (68), public 2,695 (72), cold 5,408 (166);
100k noop 256 (24), link-only 4,893 (147), one-body 3,771 (166), public 5,281 (201), cold 8,974 (1,010). Breakdown
(`classic_edit.py`) puts the excess in `link` (10k edit: 92 → 682 → 2,168 ms on three identical-work samples) —
contention, not compiler work; counters equal Linux. O2 not run (host never quiet; would add no signal).

Our Windows edits (contended): link 58–133 **s** (!) per Vortex edit; 1.0–2.2 s for 10k classic. Same work
counts as Linux → this is host contention + Defender on 85 MB of objects, not a compiler regression; still worth
a quiet-host Windows baseline (L4.8) because Windows link of 1,570 objects is the first thing a user would hit.

### 1.5 Options

| option | safety | runtime | build / incremental | diagnostics | migration |
|---|---|---|---|---|---|
| A. keep (per-unit taint) | sound | — | Vortex-like code never reuses checked bodies | — | — |
| B. per-function taint (skip untainted fns of a tainted unit) | sound (same rule, finer) | — | small: tainting fns are ~41% of lines in Vortex (tests calling generics) | — | small, summary format v4 |
| **C. effect log + replay** (record each plain body's canonical effect requests; on skip, replay them through the same idempotent APIs) | sound iff every effect is recorded (enforce: `body_effect_mark` stays as an *assertion* in verify builds: mark delta must equal replayed-effect count) | — | Vortex: ~90% of body lines become skippable; borrow work → template + instance work only | unchanged (diagnostic → unit not summarized, as today) | summary v4; effect enum per registry |
| D. persist checked typed bodies per unit (generalize the std snapshot `.cxmod` to every unit / package) | sound if hydration = exact replay; std snapshot already does it for std (`std_snapshot.cpp`, per-unit BLAKE3 freshness `:5254-5275`) | — | largest: no re-parse, no re-check, instances clone hydrated templates | — | big: snapshot schema for user code, versioned field inventory |

### 1.6 Recommendation — **redesign** (C now, D as the end state)

1. **C first.** Every `++program.body_effects` site becomes `record_effect(Effect{kind, canonical key})`; the
   summary stores, per skipped fn, its effect list (instance key = template link name + canonical arg type
   names; tuple = element types; result shape = `T fails E`; vtable = concrete + interface; closure env = parent
   fn + ordinal; async op = fn). Replay before the importer bodies run, in recorded order. Lookups that hit an
   existing registry entry are recorded too (cheap, makes replay order-exact).
2. Effects must be **content-keyed, never ordinal across units**. Today `$closure<N>` is a per-module ordinal
   (`checker.cpp:13469`) — fine at unit granularity (a skipped unit replays all its closures), must not leak into
   cross-unit keys.
3. Keep `body_effect_mark` as the verifier: under `--verify-incremental` / clean-shadow CI, a replayed unit's
   registry deltas must equal a fresh check's. That turns the current conservative detector into the test oracle.
4. Then B is subsumed. Then L4.3 (instance verdict cache) — instances are the next cost after taint is gone.
5. End state D: per-package checked snapshots for path / registry dependencies (Vortex edit touches pkg6; 11 of
   12 packages are unchanged — hydrate, don't check).

Example (effect record in summary v4):

```text
current  : unit <predict> <input> <source> 3   ; written only if no fn in unit had an effect
           fn 12 - 4210:4388 15:unit1375.vortex1375
proposed : fn 12 - 4210:4388 15:unit1375.vortex1375
           fx inst 28:unit1375.mix1375<Unit1375,Gauge1375,Unit1375,Gauge1375,Unit1375,Gauge1375>
           fx inst 24:unit6.mix6<Unit1375,Gauge1375,Unit1375,Gauge1375,Unit1375>
```

Open: exact share of instance-check vs template-check vs plain-body cost in the 2.2 s `.bodies` stage — needs the
L4.1 counters (no per-reason counter exists today; `units_summarized` is the only one).

---

## 2. Reusable semantic summaries + early cutoff (design)

### 2.1 What a unit's semantic summary must hold

Rule: a summary holds exactly the facts some *other* unit's check, lowering or link consumes; each fact has a
canonical serialization; the **interface fingerprint** = hash of the exported subset; the **body record** = the
rest. Today's `interface_text` (`checker.cpp:33545`) already mixes in body-derived facts: `replaces_parameters`
(33995), const-fn bodies (33911, D1079), projection bodies (34024, D787) — precedent that inferred facts are
interface.

| fact | producer | consumer | interface? | today |
|---|---|---|---|---|
| signatures, generics, bounds, visibility | declare / signatures | importers' check | yes | in `interface_text` |
| layout (size, align, field offsets, private fields) | layouts | importers' lowering | yes (`D693`) | yes |
| copy / transfer / destructor presence ("destruction reqs") | traits | callers' cleanup lowering + borrow | yes | yes (traits) |
| impls / conformances / sealed methods | declare / traits | dispatch, coherence | yes | yes |
| borrow exports: param replacement bits | borrow check of body | callers' borrow check | yes | `replaces_parameters` in interface + summary |
| return-origin deps (`from p`, which params a returned ref borrows) | signature (explicit) / body (inferred) | callers' borrow check | yes | signature-level |
| receiver access (which fields `self` reads / writes = receiver view) | body | callers' borrow check (L1.2) | **must be yes** if inferred | not serialized across bridge (L1.2) |
| closure captures (by ref / mut ref / move) | body | same body only (env is fn-local) | no, unless a closure type escapes in a signature | body-local |
| generic instance requests | bodies | instance placement, CGU keys | no (body record → effect log, §1.6) | taint |
| generic instance verdicts (checked OK, diagnostics none) | instance check | reuse | no | rechecked |
| capabilities / effects (`@unsafe`, panics, alloc, I/O caps) | body / annotations | capability report, panic gate | yes if a public query (`crux capabilities`) reads them | partly |
| async frame layout (size, fields) | async transform | callers storing the op by value | **yes** (size is layout) | async units excluded |
| const deps (const fn bodies, const values) | const eval | importers' const eval | yes | yes (D1079) |
| inline bodies (projection, xpkg inline) | lowering | importers' CGUs | yes | yes (D787, xpkg-inline.md) |

### 2.2 Early cutoff

Current cutoff point = interface surface hash (deep, `interface_surface_hash`, `checker.cpp:34412`): a body edit
that leaves the surface unchanged already keeps every importer's prediction. Gaps:

1. **The edited unit itself** is rechecked whole (fine) but its *effects* may change (new instance requested) →
   instance placement + partition redo whole-program (835 ms). Cutoff rule: diff the unit's new effect set vs the
   recorded one; equal → reuse previous partition / placement for all other units (persist partition keyed by the
   multiset of instance keys per unit).
2. **Interface hash is computed after checking** the unit's bodies (replace bits come from borrow check). Cutoff
   must compare the *recomputed* surface to the recorded one before deciding importers' fate; today importers'
   predictions are computed in `enter_unit` order, which already sees the fresh surface — keep that ordering
   invariant explicit (test: body edit that flips a replace bit must re-key importers; one that doesn't must not).
3. Red-green per fact, not per file: when a fact changes, only consumers of *that fact* re-key. Practical first
   cut: split the surface hash into {decl surface, layout surface, borrow-export surface, inline-body surface};
   importer key = only the parts it uses (an importer that never calls `f` doesn't care about `f`'s replace bits).
   This is the salsa / rust-analyzer model restricted to 4 coarse queries — no fine-grained dependency graph
   (keeps "no whole-program analysis", keeps memory flat).

### 2.3 Implementation order (feeds roadmap L4)

Effect log (§1.6 C) → instance verdict cache (key: template body fingerprint + canonical substitution + arg
layouts + resolved impl identities + referenced consts) → per-unit partition memo → split surface hashes → checked
snapshots for unchanged packages. Each step gated by clean-vs-incremental equality on Vortex + classic + the
`incremental_fuzz.py` harness.

---

## 3. Language-simplification proposals: incremental rules

General rule (**Inference-Publication Rule**): *an inferred property that a consumer outside the defining body
reads is part of the defining item's interface fingerprint; a private edit that changes such a property is an
interface change and re-keys exactly the consumers of that property. Inference never reads another unit's body,
only its published interface. Inference over recursive items runs as a deterministic fixpoint inside one SCC of
the import graph (no cross-module SCCs exist: import cycles are rejected, `interface_surface_hash` throws on cycle).*

| proposal | inferred from | incremental effect | rule it must follow | verdict |
|---|---|---|---|---|
| inferred ref structs (struct holding a ref is a ref struct without `ref` keyword) | field types (declaration) | neutral: fields already in interface (private fields too, D693) | infer in declare / layouts phase from fields only, never from bodies; bit published in surface | **helps / neutral** |
| inferred receiver contracts (method's `self` access / field view inferred from body) | body | **hurts** if public: body edit → caller re-key; cascades | pub API: explicit contract (or inferred but *published* + an `api` diff gate flags the change as breaking); private / module-internal fns: infer freely (callers are in the same unit, rechecked anyway) | **improve inference, scope-limited** |
| default-borrowable generics (`T` may be instantiated with a reference / ref struct by default) | bounds | risk: per-instance borrow re-check multiplies work (5,825 instances in Vortex) | template borrow-checked once parametrically, treating `T` as "may hold loans" (Rust model); instances never re-run borrow analysis except the D115 verification recheck (`borrowing.cpp:9573`); instance verdict = substitution of template verdict | **helps only with that rule** |
| inferred closure captures (by-ref / by-mut / move inferred) | body | neutral: env is body-local (`checker.cpp:13469-13499`); already inferred today | capture inference stays inside the enclosing body; a closure type that escapes (returned / stored in a pub field) needs a nameable or boxed env so its layout is in the surface | **keep (already)** |
| inferred return origins (`from p` elided) | body | hurts like receiver contracts if pub | same as receiver contracts; signature elision rules (Rust-style: one ref param ⇒ origin) are syntactic → free | elision rules: **helps**; body inference for pub: no |
| inferred `async`-ness / frame size | body | frame size is layout → any body edit re-keys every holder of the op by value | publish frame size; opt-in boxing for pub async fns across package boundaries | design-dependent (async investigator) |

Diagnostics rule for all: when an inferred public fact changes, `crux build --explain-cache` must name the item and
the fact ("`Conn.write` receiver view gained field `buf` → 41 units re-keyed").

---

## 4. Compiler architecture: responsibility map + decision-based boundaries

### 4.1 Map (physical lines at 16a3fbaf5)

| file | lines | responsibilities (observed) | authority |
|---|---:|---|---|
| `src/checker.cpp` | 34,594 | `CheckIndex` (33-), pattern exhaustiveness `Space` (912-), instance creation `make_instance` (3790, 4530), `Checker` class 7331-24888 (expression / statement / call resolution / closure / async op / write instances **and** registry mutation interleaved), `Phases` 24888-31413 (prepare, declare, constants, signatures, layouts, propagate, traits, annotations, bodies), root recheck (31840-), item paths, const-fn speller (33285), interface text + surface hash (33545-34440) | production |
| `src/borrowing.cpp` | 9,693 | loan / region engine (dense + sparse, D182), fixpoint over replace bits, summary taint (9373-9476), instance recheck D115 (9573), borrow facts sink | production |
| `src/main.cpp` | 5,522 | option parsing, identity / contexts (1314, 1560), daemon warm program, std snapshot, summaries enable rule (2032-2060), frontend path choice (2288-2440), partition / CGU store / backend / link orchestration (2920-4900), summary + std publish | production |
| `src/std_snapshot.cpp` | 7,142 | checked-std serialization (`.cxmod`), MAC + manifest digest, per-unit BLAKE3 freshness, hydration, merge publish | production |
| `src/summary.cpp` | 780 | summary file format, MAC, predict / take / collect | production |
| `compiler/src/check/declare.cx` | 24,885 | Clynx port of `Phases::prepare/declare` (shadow, D-P3.33) | **shadow** (dump only) except standalone path |
| `compiler/src/check/body.cx` | 28,076 | Clynx port of `Checker::body` scalar subset (shadow, D-P3.70) | shadow |
| `compiler/src/borrow/flow.cx` | 11,209 | Clynx port of the borrow forward pass, ≤64 loans / body (D-P3.234) | shadow (dump only) |
| `src/frontend_cx/*.cpp` | 9 TUs | bridge: tokens, AST export / import, resolve, check, program_import (standalone rehydration), borrow hook | mixed |
| `tests/test_compiler.py` | 82,911 | 1,265 test methods in one `CompilerTests` class; 94 mention `--frontend` | — |

### 4.2 Which implementation is authoritative per phase (verified in code)

| phase | default `--frontend=crux` (default for check/build/run when linked, `main.cpp:612-624`) | `--frontend=cxx` |
|---|---|---|
| lex | Clynx (`lex_hook`, `parser.cpp:443-470`) — **production** | C++ |
| parse | Clynx (`parse_hook`, `parser.cpp:6182`; C++ only for layout / type-scan modes) — **production** | C++ |
| resolve | C++; Clynx `names/resolve.cx` only under `CRUX_INTERNAL_DUMP=resolve` (`resolve_dump.cpp:107`) | C++ |
| type check | C++ `check()`; Clynx `cx.check`+`cx.import` only if `standalone_eligible` (`main.cpp:2299-2309`): no std snapshot hit, not library / test / bench / lint / doc / layout / panic-gate, has `main`, and `can_potentially_rehydrate_standalone` (`program_import.cpp:4562`): no interfaces, conformances, associated defs, generic structs / enums, non-primitive aliases, c_enum, backed enums ... ⇒ **practically no program that imports std**; otherwise Clynx checker runs only for the types dump | C++ |
| borrow | **always C++** `check_borrows` (`main.cpp:2450`); Clynx borrow only inside `write_borrow_dump` (`borrow_dump.cpp:251-262`) | C++ |
| summaries | C++ format; Clynx reader / writer hooks round-trip under dump (`summary.cpp:752`) | C++ |

Fallbacks: standalone rehydration failure → C++ `check()` (`main.cpp:2345`); std snapshot parametric mismatch →
full reload + C++ check (`main.cpp:2374-2405`); parse hook `nullopt` → C++ parser; `SummaryStale` → rerun without
summaries. Run frequency: lex / parse Clynx on every build; every semantic verdict that ships comes from C++
(Vortex timings show no `cx.check` stage key).

So: the "two large implementations" risk (audit §5A) is real for *maintenance*, but **no production verdict comes
from the Clynx checker or borrow checker today** — the 233 / 12 diffs are shadow-only. That bounds their safety
impact to zero today and makes the authority-switch decision the real hazard.

### 4.3 Frontend diff classification

Ran on own build (Windows, `--jobs 4`, contended): `frontend_diff.py <cruxc> --mode borrow` / `--mode types`
(logs `buildperf/fdiff-{borrow,types}.log`). Audit (Linux) in parentheses.

| mode | compared | new diffs | exits | skips / coverage |
|---|---:|---:|---|---|
| borrow | 550 | **12** (12) | all 12 both exit 0 | 534,080 fns checked, 7,502 `fn:local` unsupported (7,440) |
| types | 550 | **236** (233) | 234 both 0, 2 both 1 | bodies **354,465 same of 584,180 = 60.7%** (62.6%); 2,109 units unsupported |

Classification (deduplicated to the responsible fn; corpus ids repeat because many entries import the same std
module — 220 / 236 type diffs are `stdlib/std/*` entries):

| class | count (unique fns) | example | production impact |
|---|---:|---|---|
| **wrong reject (shadow)** — borrow | 12 corpus diffs → 1 family, 24 fn sites in 4 units (`std.sql.pg.conn` 11, `async_sql.mysql` 5, `async_sql.pg`, `tds.conn`) | `PgConn.execute`: crux `E0202 access conflicts with shared loan`, cxx clean (`fdiff_one.py`, `buildperf/fd1/`) | none (C++ authoritative); = L1.2 receiver field-view family |
| **wrong reject / missing fact (shadow)** — types `failed` | 41 diffs → 26 fns (`ArrayList.iter` ×7 entries, `main`, `fill_sockaddr*`, `constant_time_eq`, `args`) | crux body `failed`, cxx ok | none today |
| **unsupported not counted (accounting)** — types `skipped` | 195 diffs → 140 fns (`OsString.to_string_lossy` 17, `read_to_end` 10, `StringView.eq` 5, `data_ptr` 5) | crux `skipped` where it should report a counted `unsupported <reason>` | none; inflates "diff" count |
| unsupported (counted) | 7,502 borrow fns; 230k type bodies by reason (`result-type` 52k, `parameter-type` 25k, `method-instance-bound` 9k) | | coverage gap = authority-switch blocker |
| wrong accept | 0 observed | | — |
| diagnostic / span / serialization / intentional | 0 observed at this granularity | | — |

Read: 1 real borrow family + 26 type fns behind 248 "diffs"; ~83% of type diffs are accounting. L2.1's grouping
should key on (module, fn, class) — the corpus-id view overcounts ~10×.

### 4.4 Decision-based boundaries (recommendation: **redesign**, checker effects first)

1. **Body checking returns a value.** `check_body(fn) -> BodyResult { typed_body, diagnostics, effects[],
   exports{replace_bits, receiver_view, return_origins}, verdict }`. Registries are mutated only by an
   `apply(effects)` step owned by `Phases::bodies`. This is the same seam §1.6 needs; it also makes bodies
   parallelizable (today serial: `Phases::bodies` loops `order` single-threaded, `checker.cpp:30829-30960`) —
   effects from parallel workers are merged in unit order, deterministic.
2. Split `checker.cpp` along decisions, not size: `declare/*` (item namespace, generics), `resolve_call` (overload +
   method + interface dispatch), `instances` (make_instance + instance cache), `body` (pure: returns BodyResult),
   `interface` (interface_text / surface / projection speller). `borrowing.cpp`: facts construction / propagation
   (fixpoint) / diagnostic rendering (audit table agrees).
3. `main.cpp`: extract `plan` (what to check / reuse: summaries, std snapshot, warm program, standalone choice — the
   ~15 boolean eligibility conditions at 2039-2044 and 2299-2305 become one `BuildPlan` struct with a printed
   reason per decision, `--explain-cache`), `reuse` (store, manifest), `publish`.
4. Clynx frontend: same BodyResult contract → diff **structured** results (effects + exports + verdict), not
   text dumps; that is what L2.1 needs.
5. `tests/test_compiler.py`: split by feature into modules with stable IDs (`test_<feature>.py`), shared runner;
   prerequisite for a feature manifest (L2.3).

---

## 5. Build identity

### 5.1 Confirmed (code at `CMakeLists.txt:124-164`, `scripts/build_id.cmake`)

`CRUX_IDENTITY_INPUTS` = non-recursive globs `src/*.{cpp,hpp,h,in}`, `src/lowering/*`, `src/codegen/*.{cpp,hpp,def}`,
tomlplusplus, plus a hand list (CMakeLists, runtime `panic.c args.c stdout.c crash.c`, 2 cmake scripts, natvis,
llvm MANIFEST). **Missing** (verified by `ls`): `compiler/**/*.cx` (Clynx lexer + parser = production, §4.2),
`src/frontend_cx/*.cpp` (bridge), `runtime/{cpu.c, os_random.c, math.cpp}`, `src/*.inc` incl.
`src/diagnostic_index.inc`, `src/codegen/*.inc` (`arch_intrinsics*.inc` — semantic), `src/doc/*`, `src/lsp/*`,
`src/bind_c/*`, and the std modules compiled *into* `cxfront.lib`. The builder survey is right.

### 5.2 stdlib/** in the final ID? — **No.**

- std is a *program input*, already content-keyed per unit: `unit_input_digest` hashes text
  (`build_cache.cpp:369`); std snapshot freshness = per-unit BLAKE3 (`std_snapshot.cpp:5254-5275`); std summary
  predictions include unit digests (`summary.cpp:498-514`). Std is not embedded in cruxc (only natvis + runtime
  objects are, `CMakeLists.txt:346`); found at run time via `CRUX_STDLIB_DIR`.
- Putting `stdlib/**` in the ID makes every std edit (incl. doc comments) a cold cache for every project, daemon
  restart, CGU store miss — pure cost, no soundness gain.
- The one real dependency: std modules the Clynx frontend imports are compiled into `cxfront.lib` (rule at
  `CMakeLists.txt:426-431`, `DEPENDS ... ${CRUX_CXFRONT_STD}` = whole stdlib glob). Those affect cruxc behavior →
  must reach the final ID, but via the **built artifact**, not the source tree: final ID = H(bootstrap ID,
  BLAKE3(cxfront.lib), BLAKE3(bridge objects)). Deterministic build (cruxc's own invariant) gives early cutoff for
  free: a std comment edit rebuilds cxfront but yields identical bytes → identical ID → caches survive.

### 5.3 `cruxc --emit-deps <file>` — **yes, adopt**

Make-style depfile (`out: in1 in2 ...`) of every file the compiler read: sources, embeds, manifests / lock,
std units, vendored C inputs. Source of truth = the input manifest the no-op fast path already validates
(`noop.cpp`) — one list, no second tracker to drift. Uses: (1) `add_custom_command(... DEPFILE ...)` for cxfront →
exact rebuild set instead of the whole-stdlib glob; (2) the final-ID input closure (§5.2) can be computed from it
if artifact hashing is rejected; (3) external build systems (CMake / Meson / Bazel) integrating Clynx; (4) a CI
completeness test: `ninja -t inputs cruxc` ∪ depfile ⊆ identity inputs. Security: paths only, no content; written
atomically.

---

## 6. Ranked top findings

1. **Per-unit taint, not the exclusion list, kills reuse on generic code.** Any plain body calling a generic fn or
   naming a generic type instance (incl. `ArrayList<u64>`) taints its whole unit (`checker.cpp:140-160`, 4532,
   11816; probe §1.2). Vortex: 1,500 / 1,512 units tainted, `units_summarized` 0–1, borrow work 98.1% of cold
   (reproduced exactly). Classic (no generics): 200 / 201 units reused, 0.5% borrow work. Real packages: ~80% of
   files spell generic instances → behave like Vortex.
2. Fix order: effect log + replay (C) first (~90% of Vortex body lines), *then* generic-instance verdict cache.
   The audit / roadmap L4.3 order (generic slices first) attacks ~6.5%.
3. No shipped semantic verdict comes from the Clynx checker / borrow checker; only lex + parse are Clynx in
   production. Frontend diffs are shadow-only → zero current safety impact; real risk = switching authority.
4. Build ID misses production code (Clynx lexer / parser, bridge, `.inc` tables, 3 runtime files). Don't add
   stdlib; hash built cxfront.lib instead. Add `--emit-deps`.
5. Partition / placement / input-digest recompute is whole-program per edit (~1.1 s of 5 s on Vortex Linux); needs
   per-unit memo keyed by effect sets.
6. Inference proposals are compatible with fast builds only under the Inference-Publication Rule (§3); body-inferred
   facts on `pub` items (receiver views, return origins) are the risky ones.

## 7. Proposed roadmap tasks (reshape L4; amend L1.1, L2.1)

| id | objective | files | steps | tests | acceptance | deps | risk |
|---|---|---|---|---|---|---|---|
| **L4.1 (amend)** | measure taint by effect kind, not only exclusion reason | `checker.cpp` (effect sites), `summary.cpp`, `noop.cpp` counters, `benchmark_builds.py` | counter per `body_effects` site kind + `units_tainted`, `fns_tainted`; `--explain-cache` prints first tainting effect per unit | taint probe (this note's 7 cases) as regression test | Vortex report shows tainted units by kind | — | low |
| **L4.2 (promote to first)** | checker effects as data + replay | `checker.cpp` (all `++body_effects` sites → `record_effect`), `summary.hpp/.cpp` (format v4 `fx` lines, bounds), `borrowing.cpp` taint | enum Effect; record; serialize (bounded, MAC'd as today); replay in `take_summary`; keep mark as assertion in verify mode | clean == incremental on Vortex / classic / incremental_fuzz; probe: unit with `ArrayList<u64>` reused; tampered `fx` line → SummaryStale (security: untrusted file) | Vortex edit `units_summarized` ≥ 1,400, borrow work ≤ 30% of cold, outputs identical | L4.1 | med (soundness: missed effect kind = missing instance → verify mode catches) |
| L4.2b | per-unit partition / instance placement memo | `codegen/cgu.cpp`, `instances.cpp`, `main.cpp:2920` | key = unit effect multiset; reuse placement when unchanged | new-generic-instance bench row (spec §17) | Vortex partition ≤ 20% of today | L4.2 | med |
| L4.3 (reorder after L4.2) | instance verdict cache | `instances.cpp`, `checker.cpp` instance clone path | key per §2.3 | instance with changed arg layout re-checks; unchanged reused | instance checks on edit ≈ new instances only | L4.2 | med |
| L4.4 (amend) | split surface hash into decl / layout / borrow-export / inline parts | `checker.cpp:33545-34440`, `build_cache.cpp` | importer key uses only parts it consumes | flip replace bit re-keys callers only | — | L4.2 | med |
| L4.9 (new) | checked snapshots for unchanged packages | generalize `std_snapshot.cpp` | per-package `.cxmod`, versioned field inventory, round-trip tests one field at a time | hydrate == check | Vortex edit checks only the edited package | L4.2–L4.4 | high (schema) |
| L4.10 (new) | parallel body checking | `Phases::bodies` | workers return BodyResult, merge effects in unit order | determinism: byte-identical outputs at 1 / N workers | cold `.bodies` scales | L4.2 | med (threading) |
| **L1.1 (amend)** | build ID | `CMakeLists.txt`, `build_id.cmake`, final-link object | bootstrap ID (C++ sources from target `SOURCES` + `.inc` / `.def` via `ninja -t inputs`); final ID = H(bootstrap, cxfront.lib bytes, bridge objs); **exclude stdlib/** sources** | completeness test; std comment edit keeps final ID; lexer edit changes it | — | — | low |
| L1.4 (new) | `cruxc --emit-deps` | `main.cpp`, `noop.cpp` (reuse input manifest) | depfile writer; cxfront rule uses `DEPFILE` | depfile ⊇ every opened file (strace-free: compare with input manifest) | ninja rebuilds cxfront only on imported-std edits | — | low |
| L2.1 (amend) | classify diffs by authority impact | `frontend_diff.py` | add class column (§4.3) + "production path?" flag | — | table in frontend-parity.md | — | low |
| L4.8 (amend) | quiet-host Windows baseline incl. link of 1,570 objects | bench scripts | exclusive host lease (`host_lease.py`), Defender exclusion for build dirs documented | — | Windows numbers with spread | — | low |

## 8. Rejected ideas

- **stdlib/** in compiler identity** — std is content-keyed per unit already; would cold every cache on any std edit
  (§5.2).
- **Generic-slice caching before effect replay** — attacks ~6.5% of Vortex body lines while taint blocks ~90%.
- **Per-function taint as the fix** — finer but tests / vortex fns that call generics (41% of lines) stay tainted;
  subsumed by replay.
- **Switch borrow / type authority to the Clynx checker on exit-code parity** — shadow covers ~63% of bodies
  (audit `types bodies: 359,407 same of 574,273`); verdicts would change silently.
- **Faster backend / linker as the edit-loop fix for generic code** — codegen 26 ms of 4.9 s on Vortex (audit +
  ours: `cgu_codegen` 7–8 ms on our edits).
- **Whole-program fine-grained dependency graph (full salsa)** — violates "no whole-program analysis", memory heavy;
  4 coarse surface parts (§2.2) get most of the cutoff.
- **Body-inferred receiver contracts on `pub` items without publication** — breaks separate compilation + API
  stability (§3).
