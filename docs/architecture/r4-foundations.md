# R4 compiler foundations (R4a-R4d)

ROADMAP.md:231-258, lane A after stopgap S2 (0.3.14). Seams cite main @b44ba6e (R3a merged). Calls D102-D119
(D100-D101 left to S2). Generic semantics live in step a1's own doc `generics-borrowing.md`; this doc = phase plan +
seams. One builder per step, each <= 2 commits; exit gate G1 G8 G2 G7 per commit, G3 G4 on the step tip.

## Problem
- 10 rows (the unsafe row moved to H2) = 30 steps -> 4 sub-phases of 6-8 steps (D102).
- The borrow engine walks the AST: loop fixpoint borrowing.cpp:1913-1997 + `loop_heads` memo (:612), liveness
  :109-216 + `LoopHeads` :86-94. `State` copies whole (:452-486), `unite` walks all locals (:507-569), `unknown()`
  lists every result position (:666). S1 table (borrow-stopgap.md:78-85): ~1.1M units per 15-byte `while` over
  `L16`, chain + nloops3 cubic. Audit #4: depth 15 -> E0002 on valid code. Generic bodies are checked once
  (step-0 guarantee) -> the engine comes first.
- E0202 / E0902 mixed: a may-conflict gives E0902 (:962, audit #7). M2 holes give E0902: partial moves :1381,
  results through owners / refs at checker.cpp:391-406 and :2019-2047.
- Frontend: `pub fn leak(): Private` is accepted (audit #10, docs/archive/spec/Crux_Arrays_Text_Amendment.md:59). A 257-term flat
  sum hits the depth bound (parser.cpp:473, #12). A 400k-segment `::` path takes 15-28 s.
- No generics: E0901 at parser.cpp:433 / :1030 / :1102. `Type` has no args (crux.hpp:349-462). `interface_text`
  (checker.cpp:3369) carries no bodies. The CGU key (build_cache.cpp:148) assumes a CGU's code comes from its unit.
- Surface rows not built: `=>` (spec §4), `wraps` (§8), `drop T { }` / defaults / `errdefer` / `linear`
  (§9 Construction, destruction, and defer), `ref struct` (§6 Borrowed structs (`ref struct`)). Destructor today = `drop fn T(self: &mut T)` (parser.cpp:1063,
  checker.cpp:3063-3083).
- R5 needs more than the rows: `sort_by`, iterator adaptors and stored handlers need closures + `&Interface` (D103).

## Approach
- R4a engine: a per-function CFG over the existing AST. Backward liveness and forward loan dataflow run as RPO
  worklists: a block re-runs only when its entry grows. State is copy-on-write, joins skip shared nodes, and result
  positions stay per-type summaries until projected (D104-D105). A Python reference model checks verdicts
  differentially (D108). Then the M2 holes and the E0202 / E0902 split, on the new engine.
- R4b surface (no generics): frontend nits, `=>`, `wraps`, `drop T { }` + defaults, `errdefer` + `linear`,
  `ref struct`. Every syntax step ships parser + formatter + tree-sitter + TextMate + corpus cases.
- R4c generics: parse + represent, interfaces, generic fns checked once (params opaque, only bounds count),
  instances by clone + substitute, emitted in the CGUs that use them (D114-D117); structs / enums / associated
  types / const generics; `std::ops`.
- R4d: `&Interface`, closure stages 1-4 (spec §13 Closure implementation staging), paper code from a1 compiled as tests (dogfood).
- Lane B seams (R3 rest edits these; R4 never restructures them): checker.cpp:2581-2877 (resolution record
  helpers), `src/resolution.cpp`, `src/lsp_*.cpp`, modules.cpp overlay (`Loader::overlay`), crux.hpp:928-985.
  A new declaration kind adds exactly: one `SymbolReference::Kind` value (appended), one `describe()` overload in
  resolution.cpp, one `record` call at its lookup site. New checker logic lives in new files. crux.hpp additions
  go before `struct Module` (:712) or at the end of its members. CMakeLists.txt:213 source list is append-only.
  Parser additions stay inside declaration branches, so R3's recovery work does not conflict.

## File map (main @b44ba6e)
- `src/borrowing.cpp`: the sites above + E-sites :850-1150, Defer :1849, `run` :2027-2059, `check_borrows` :2063.
  New `src/borrow_cfg.{hpp,cpp}` (blocks, edges, RPO, worklists).
- `src/checker.cpp`: `type_nesting_limit` :238, `resolve_type` :484, E0902 :391-406 / :2019-2047, `find_method`
  :1229, unary / binary :2312 / :2332, `Checker::run` :2878, `check()` declare pass :2907-2980, signatures
  :2998-3100 (E0204 :3011, destructor :3063-3083), `interface_text` :3369, `crux-deep-1` :3489.
- `src/parser.cpp`: `path` :311, `type_atom` :383, `type` :418, `tree_limit` :473, enum :984, struct :1018,
  drop :1063, fn params :1104, body :1133. `src/formatter.cpp`, `tests/formatter/*.cx`.
- `src/crux.hpp`: `TypeTraits` :223, `Type` :349, `Expr` :503, `Function` :627, `Field` :660, `Structure` :666,
  `Variant` :675, `Module` :712, `Program` :785.
- Lowering: `lowering/module.cpp` drop :62, `linkage` :113-119; `lowering/statements.cpp` Defer :243;
  `codegen/cgu.cpp` `partition` :14-68; `codegen/llvm_api.def` append-only (linkonce_odr + comdat);
  `build_cache.cpp:148` `crux-cgu-1`; `noop.hpp:24` Counters; `scripts/perf_gate.py:57` COUNTERS.
- New: `src/generics.{hpp,cpp}` (substitute, clone, instance worklist), `src/interfaces.cpp` (impl table,
  coherence, bounds), `src/std_ops.cx` (embedded, D118), `tests/borrow_model/{model,gen}.py` +
  `tests/test_borrow_model.py`, `tests/r4_paper/*.cx`, `scripts/gen_project.py --generics`.
- Editors: `editors/tree-sitter-crux/grammar.js` + `test/corpus/`, `editors/vscode/syntaxes/crux.tmLanguage.json`,
  `scripts/check-editor-grammars.py`. Docs: IMPLEMENTATION.md code table; the `docs/manual/` chapter once M has it.

## Calls (planner defaults; user may overrule)
102. D102: order R4a engine -> R4b surface -> R4c generics -> R4d closures; each sub-phase ends with gates + a bump.
     Generics come last because `Linear` / ref-struct bounds and the check-once guarantee need the final engine and
     types. Alt: generics right after R4a (earlier on the R5 path; the surface rows then rebase on generic code).
103. D103: R4d is not in the rows: `&Interface` + closure stages 1-4, needed by R5 `sort_by`, adaptors and
     handlers. Range-`for` syntax is unspecified (spec §7) -> open question for the user, not built; std loops
     use `while` + `match it.next()`. Alt: closures as R5 step 0. Range-`for` decided 2026-11-21 -> phase L1
     (`core-ergonomics.md` D627-D632).
104. D104: CFG = blocks of pointers into the existing AST (no new IR). Transfer = today's `statement` / `evaluate`
     per node; `live_before` / `live_after` filled as now. Alt: a MIR-style IR (P2 may want one; it doubles the
     rule surface now).
105. D105: State copy-on-write (persistent locals map, shared values: copy O(1), `unite` / `==` skip identical
     nodes). Result positions kept as per-type "all pending" summaries, expanded on projection. Alt: delta sets per
     edge.
106. D106: linear gate `test_borrow_scaling`: each S1 probe, the audit #4 depth case and the 260-chain, at n and
     4n -> units ratio <= 4.4, units / source byte <= 9 (D52 k), Release CPU ratio <= 6. Fast tier at small n,
     `slow` label at S1 sizes. G9 only at the c8 / d6 ends (in R4a / R4b the perf-gate counters prove codegen is
     unchanged).
107. D107: after a4, keep the meter + per-body budget (linear in source; guards against lattice-height worst
     cases), recalibrate F / k, and drop `--borrow-work-scale 0` from tests that now fit. Alt: delete budget + flag
     (ROADMAP "if no longer needed").
108. D108: the model is Python, independent of the C++ (bugs not correlated). Core rules only: init, move,
     `&` / `&mut`, last use, `from`, if / while / break / return; extensible for H2's provenance model (spec
     §15 `### Raw memory`). Verdict classes: agree / imprecise (model ok, compiler E0902) / over-strict (model ok, compiler
     E0202) / unsound (compiler accepts, model rejects). Gate: unsound = 0; the other two never above the a2
     baseline. Alt: a C++ model on the shared parser.
109. D109: E0202 = any may-conflict, with two messages: certain ("conflicts with loan at <span>") and path ("may
     conflict: loan live on a path through <span>"). E0902 only when alias identity is lost. Capabilities
     `conservative_analysis_diagnostic` stays E0902.
110. D110: partial moves are allowed out of aggregates without a custom destructor. Reinitializing the field
     restores the aggregate; a whole use names the moved field (E0206); destructor types are rejected (spec §9).
     Optional / result rules exactly as spec §7 / §8; no new syntax.
111. D111: `errdefer` runs on every error exit, including `return call()` / `return r` whose value is `err` at run
     time (tag test), not only a spelled `err(...)` or a failing `try`. Alt: syntactic only (spec §9 reads
     both ways; ask the user at b5 review).
112. D112: `drop fn` is removed with no compat: the old spelling -> E0003 "write `drop T { }`". Examples + tests
     (~40 uses) migrated by a scratch script (not committed). `self` is passed by address, no copy (spec §9).
113. D113: `ref struct` = `TypeTraits::borrowed` + loans held in the value's reference set (as views work today);
     `Function::borrow_from` becomes a field path. Generic containers of ref structs: rejected by default unless
     generics-borrowing.md says otherwise (spec §6 Borrowed structs (`ref struct`)).
114. D114: `Type` gains `args` (shared) + `Form::Parameter`. Canonical name = `module.Name<arg,arg>`, so the
     name-keyed maps (`program.structures`, `nominal_layouts`, `type_facts`, interning) need no rekey; instances
     register under that name.
115. D115: generic bodies are checked and borrow-checked once (params opaque; only bounds give methods / `Copy`).
     Instances = AST clone + substitution, never re-checked. `CRUX_INTERNAL_RECHECK_INSTANCES=1` re-checks every
     instance; any diagnostic = ICE (guarantee test, full suite at c8 / d6). Type arguments are inferred from the
     call's arguments + expected type only; otherwise explicit args (E0401).
116. D116: instances are lowered in each CGU that uses them: O0 `linkonce_odr hidden` + comdat, O2 `internal`.
     Private items a public generic body reaches become `external hidden`. Link name = base + `$g` + 32 hex of
     BLAKE3(canonical args); debug / display keep the spelling. The CGU key folds the source fingerprint of each
     unit whose generics it instantiates (coarse; a body hash -> P2). Alt: instances in the provider's CGU (the
     provider then rebuilds on every new use).
117. D117: instantiation is bounded only by the existing representation limits: depth <= `type_nesting_limit`
     (checker.cpp:238), new type text inside `type_name_budget` (crux.hpp:803-809) -> E0002. No instance-count
     cap. New counter `instances` (timings 0.2, additive).
118. D118: one method name per receiver type across inherent methods + all impls (spec §4) -> E0404. Two bounds
     giving `T` the same method name -> E0405 (rename; no qualified-call syntax yet). `Copy`, `Linear` and
     `std::ops` are declared in `src/std_ops.cx` (Crux, embedded like the runtime), so R4 does not depend on R2's
     `stdlib/`. Alt: wait for R2's std package.
119. D119: each sub-phase end takes the next free patch at merge (CMakeLists.txt:2). Lane B's planned numbers
     (debug-sanitizers.md:89, int128.md) shift; the merging lead edits both docs. R4d end = 0.4.0 (spec M4 entry).
     Codes: E04xx generics / interfaces / closures, E0116 private type in a pub interface, E0206-E0209 partial
     move / ref struct / linear, E0211 drop form, E0304-E0305 wraps.
140. D140 (a2): verdict classes widen D108's "over-strict = E0202" to any E02xx (E0203 / E0204 / E0205 on a
     model-accepted program count too); both-reject is agree whatever the codes. `move` on a copyable shared
     reference stays out of the generated subset: cruxc treats it as a copy (source stays usable), the spec
     leaves the spelling open. Alt: model `move r` as moving `r` (would flag today's copy as unsound).
141. D141 (a3): the liveness meter site charges |head set| per loop-head visit of the worklist (old: per
     fixpoint round). gen 10k `accumulate` loops converge in one head visit, not two rounds -> `borrow_work`
     re-recorded at a3 (cold 191574 -> 191554, one-body 191578 -> 191558, Win + Linux), not only at a4; other
     counters exact. Alt: charge a fake confirming round to keep the old number until a4.
142. D142 (a4, lead decision, user review): a4 lands the engine; nloops2 / nloops3 / chain / depth stay
     superlinear (dense fact sets, lattice height n: Notes a4) and bounded by the work budget (D107);
     `test_borrow_scaling` pins them (u/B at n, 2n, 4n: each doubling <= 4.4, quadratic + D106 margin; D143);
     whiles / seqloops / discards stay linear gates. Sparse def-use + loan interning per place + loop-forest
     liveness -> phase R4a+ (sparse borrow engine, goal: all D106 shapes linear), after R4a. Alt: a4b inside R4a.
143. D143 (a4): the D142 growth pin also caps u/B at 4n at 1.5x the a4 value (fast 15 -> 60: 39 / 149 / 990 /
     21; slow 30 -> 120: 128 / 366 / 3773 / 38), so the a3 engine fails it on nloops2 / nloops3 / depth (46 / 3750
     / 372 at 60), not only a worse exponent; chain's a3 value (654) sits under the ceiling, the doubling ratio
     holds it. Budget fixtures move to nloops2 (refused ~1.3 s Debug) + nloops3 240 (~2 s) + 3000 live borrowers;
     a chain over the floor takes ~10 s Debug to refuse (D87 edge, a5). Alt: ratio-only pin (passes on the a3
     engine).
144. D144 (a5): recalibration keeps F = 5.2e6 and sets k = 7 (16 x 0.378, the legit corpus max after a4: lowering_mix
     100 KB). D52's "slowest Release rate x 0.5 s" now gives ~20M (superlinear shapes 40-240M units/s Release),
     which breaks D87 (Debug 1.4-9.7M units/s on the same shapes -> up to ~15 s); D87 binds, so F stays where every
     over-budget shape refuses in <= 3.8 s Debug / ~0.13 s Release. No weight change: the a4 "chain refuses in ~10 s
     Debug" did not reproduce (2.1 s CPU, 3 runs). Linear shapes (0.25-0.4M units/s Debug) stay far under k
     (<= 1.8 u/B). Alt: F = 6.8M (D87 with 2x margin) -> moves every budget fixture for 30% headroom.
145. D145 (a5): D109 applied in `access()`: may-conflict = a loan live on some path only, or a place reached through
     a reference with several targets -> E0202 "access may conflict: <kind> loan live on a path through L:C"; a
     certain conflict -> E0202 "access conflicts with <kind> loan at L:C"; both carry a related note "<kind> loan
     taken here". A conflict with a loan taken at the same borrow site (any of its `identities`: one id stands
     for every loop iteration's loan there; `m = m.slice(1, n)` in a loop hits it through the shared base
     reservation) is lost alias identity -> E0902 "loop-carried reborrow identity ...". Other path-insensitive
     may-conflicts become E0202 errors even where the model accepts (slow tier: 18 seeds E0902 -> E0202, baseline
     imprecise 69 -> 51, over-strict 32 -> 48, sum 101 -> 99). Alt: E0202 at the site too (model: `r = &mut *r`
     in a loop is sound, so K4 / K5 / seed 128 would count over-strict).
146. D146 (a6): D110 scope = `move x.f.g` where every base is a struct value on a chain from a local / parameter /
     binding Name. Through a reference, an `own` allocation or an index -> E0902 "partial moves through references or
     owned allocations are not implemented"; a struct with a custom destructor on the chain -> E0206 (spec §9).
     The checker records each moved field path per local (`Function::partial_moves`, unreachable code included);
     lowering gives each path an i1 "moved" flag (false at entry, reset at every (re)initialisation) and drops the
     rest field by field in reverse declaration order. `--trace-resources` notes no `crux.drop` for an aggregate
     with a recorded partial move (its drop function never runs, even on paths where it is whole). E0206 also
     names whole uses of a partly moved value ("field 'a' was moved; reinitialise it ..."). Alt: E0201 / E0203
     for whole uses (no new code); per-path dynamic note when every flag is clear.
147. D147 (a6): "optional matching" = `if let v = &o` / `&mut o` (spec §7, binds `&T` / `&mut T` to the payload
     in place); the loan is the optional's path + the payload projection, both branches stay possible. No optional
     `match` patterns exist in the grammar (`match` is enum-only); they stay with R4b surface. K2 / K3 optional
     forms were already accepted (`return move p`), so they get no new seed.
148. D148 (a7): results through owners / refs. A reference type carries no obligation (`contains_result()` is
     false for `&T`); an `own T` does, summarized behind `owner_deref` (`result_paths`), so the owner path keeps
     it: unhandled -> E0301 at exit, `move p` / `move *p` / `discard move p` / a match of `p.r` discharge. A match
     through a local reference with one target (`match &r`, `match q`, `.a{r} => match r`) discharges the
     referent's top position only; nested results stay with the owner, per-arm narrowing drops positions under
     other variants. A reference parameter's referent belongs to the caller (the callee's match discharges
     nothing; the caller still handles its value); copying out through a reference (`let s = *q`) moves the
     local referent's obligation into the copy. Two possible referents or a returned borrow (`match pick(&r)`)
     -> E0902 "the result this reference designates could not be identified"; the same for a copy / match
     through a place (`match *q`, `let s = *q`, `match q.r`) with two possible referents when one holds a
     pending result (no obligation may be cleared on a guess). Borrowed `match` arms with `_`
     result fields stop raising E0301 at the arm; the owner's exit does. Alt: per-target discharge on joins.
149. D149 (a7): writes through `&mut` reinstate. A call taking `&mut` to result-bearing storage (`fill(&mut r)`,
     `b.bump()` with `&mut self`) makes every result position under that path pending again with unknown
     variants (over-strict for methods that never store a result; a summary of written fields is R4a+). A
     deferred call with such an argument -> E0902 (no exit order for the new obligation). A store through a
     returned borrow (`*pick(&mut r) = ok(..)`) widens to the referent prefix: E0301 when it was pending.
     A `&mut` argument whose referent still has a pending result under it -> E0301 "may be overwritten by
     the callee before it is handled" (the callee could store over it, like a direct `*q = ok(..)`).
150. D150 (a7): `move *p` of a non-copyable payload through an owner stays E0902 (D146 scope: partial / deref
     moves out of owned allocations); a copyable payload moves out with its obligations (`let b = move *p`).
151. D151 (a8): the phase-end libFuzzer borrow run = `scripts/run-libfuzzer.sh 600000 borrow <frozen suite corpus>`
     (D96 style: a run count, not a time). Seeds: examples/, tests/fuzz/regressions, the conformance fixtures
     frozen by `ir_snapshot.py freeze`, each <= 16 KiB; `-max_len=16384` (the suite's scaling probes run at ~36
     exec/s and starve mutation; their bounds have own tests). Measured at a8 (WSL, 16 KiB max_len): ~280 exec/s
     -> 600000 runs = 36 min (the ~500-900 exec/s first estimate was too high). R4b / R4c ends reuse it. Alt: the
     P1c count (28.2M) = ~28 h at this rate.
152. D152 (a8, lead call; same class as lane C D193): the TSan build (CMake `CRUX_SANITIZE_THREAD`) gives every
     ctest `CRUX_SANITIZER_CPU_FACTOR=3`; `test_compiler.py` multiplies its absolute CPU-time bounds (4 / 5 / 10 s
     and the additive slack of its CPU ratios) by it and drops the `borrow_scaling` CPU-ratio check, where the
     units ratio <= 4.4 already gates linearity. Unset elsewhere (= 1): no bound moves outside TSan. Evidence:
     G10 `seqloops` 1000 -> 4000 CPU 0.52 -> 4.18 s (8.0 > 6) under parallel ctest, 0.39 -> 1.52 s (3.9) alone;
     units 35004 -> 140004 (4.0). Alt: per-test TSan skips (lose coverage) or a host-load retry (masks regressions).
454. D454 (c3 slice 1): a type parameter is a `Type::Parameter` leaf named after the parameter (D114's form),
     opaque: not copyable (explicit `move`), no cleanup, empty layout (never lowered). Names resolve through a
     `Program::type_parameters` scope set for the fn's signature and body, before module lookup; a parameter
     spelled like a builtin type or `Self` = E0102. `Copy` / `Linear` from bounds wait for `src/std_ops.cx` (D118,
     slice 2). Alt: a Named type with a reserved name (every name-keyed map lookup would need a guard).
455. D455 (c3 slice 1): `x.m(..)` on `T` / `&T` / `own T` = the one bound interface requirement named `m`, its
     signature with Self = T, synthesized once per (parameter, name) in the unit's Checker (link name
     `crux_bound$..`, never emitted). No bound declares it -> E0102 "add a bound"; two bounds declare it -> E0101
     (D118's E0405 is not indexed yet, D568 pattern); `Self.Name` in the requirement -> E0901 (c5). Bounds resolve
     like impl interfaces (local or `alias::I`, private E0111, unknown E0102, duplicate E0101).
456. D456 (c3 slice 1): every call to a generic fn is E0901 until slice 2 (inference, explicit args, arity,
     bound satisfaction); the definition alone is checked, so a body error is reported once however many calls.
     Generic fns are skipped by `codegen::partition`, so a program defining (not calling) one builds. A generic
     `main` = E0107.
457. D457 (c3 slice 1): only free fns check; generic methods (`fn S.m<T>`), impl methods with params and const
     params stay E0901 (slice 2 / c6), so the declaration is poisoned and its uses stay quiet.
458. D458 (c3 slice 2): `Copy` / `Linear` are builtin marker bounds matched by name before interface lookup
     (a local interface named `Copy` cannot be a bound); `src/std_ops.cx` (D118) lands with the operator
     interfaces in c7. `T: Copy` gives the parameter leaf its own copyable traits (composites intern per leaf,
     so `T?` of another fn's unbounded `T` stays opaque) and requires a copyable argument. `Linear` is accepted
     and inert until linear types exist (spec 9; not implemented); `Copy + Linear` = E0102. Alt: std_ops.cx now
     (an embedded module every program imports, for two markers).
459. D459 (c3 slice 2): binding order = explicit `f<..>` args, then the expected result type (a clash is left
     to the ordinary result check), then the arguments left to right (a name / borrow / typed literal by its
     hint, else checked alone first, then coerced). Wrong type-arg arity, an unbound parameter (D115's E0401),
     `f<T>` on a non-generic fn and an argument shape that cannot fit = E0102 until the E04xx rows are indexed
     (D568 pattern). Explicit args on a qualified path (`m::f<T>()`, `Type<T>.m()`) stay E0901.
460. D460 (c3 slice 2): bound satisfaction = a checked `impl I for X` (`Program::conformances`, filled by
     `check_implementations` once the impl's interface / target / duplicate checks pass; its method errors are
     reported there, not at each call), or for a type parameter of the calling generic fn its own bound naming
     `I`. Unmet = E0102 (spec E0704 meaning, not indexed yet).
461. D461 (c3 slice 2): `cruxc check` and the LSP accept a checked generic call; a build (`executable`) reports
     E0901 at each call until c4 lowers instances. Alt: E0901 everywhere (hides every slice 2 result from the
     editor). Lifted by c4 slice 1 for free generic fns.
462. D462 (c4 slice 1): the CGU key folds the whole source fingerprint (`unit_input`) of each provider unit
     (the generic's unit + units of fns its instance bodies call), prefix `crux-cgu-3` (was already 2, so the
     plan's bump lands at 3). Coarse per D116: any provider edit rebuilds its users. Alt: per-body hash (P2).
463. D463 (c4 slice 1): every non-generic fn of a unit that declares a generic fn is `external hidden` at O0
     (D116's "private items a generic body reaches"), decided from that unit alone so the provider's object
     never depends on who uses it (key-safe). Alt: only fns reached by instances (needs the users in the key).
464. D464 (c4 slice 1): polymorphic recursion = an expanding cycle (ECMA-335 II.9.2) over (fn, type
     param) -> E0002 at the first instance of such a fn (14 s -> 0.04 s vs cloning to the 4096 type nesting
     limit, which stays the backstop); instances over a type with cleanup -> E0901 until slice 2 (generic
     bodies are checked with T opaque = no cleanup). Mangling: `$g` + 32 hex BLAKE3 of a length-prefixed
     canonical arg text (`crux-instance-1`); no demangler exists yet (debt).
465. D465 (c4 slice 2): instances over types with cleanup lower with no instance-side facts: lowering
     drops / moves by the substituted types (runtime live + moved flags), and the generic body's borrow
     check already treats an unbounded parameter as move-only. E0901 lifted. Alt: per-instance move facts.
466. D466 (c4 slice 2): `CRUX_INTERNAL_RECHECK_INSTANCES=1` = D115's consistency check: each instance fully
     substituted (no `Type::Parameter` in signature / expr types) + borrow check of the substituted body;
     failure -> E9000 (ICE). `fault` breaks one substitution for the test; ctest `generic-recheck` (fast).
     Not a type re-check (the checked AST cannot be re-typed). Alt: re-run the checker on the source body.
467. D467 (c4 slice 2): a bound call in an instance over an enum / primitive links the impl method under
     `crux_fn_<module>$<T>.<m>` (type's or interface's module) whose receiver is that type.
468. D468 (c3 slice 3): inherent methods (`fn S.m<T>`) check once and lower like free generic fns; the
     receiver never binds a method parameter. Explicit args are checked wherever the call resolves its
     callee: `m::f<T>()`, `S.m<T>()`, `v.m<T>()`; args written before a member (`Pair<u8>.make()`) belong
     to the type (`Expr::type_args_on_type`) and stay E0901 until c5. Method hints skip results that
     mention the method's parameters (as free calls, D459).
469. D469 (c3 slice 3): interface requirements with type params and impl methods with type params stay
     E0901: a generic requirement has no `&Interface` dispatch (R4d decides object safety), and an impl
     method can only match its requirement. Alt: allow generic requirements for static bounds only now.
470. D470 (c3 slice 3): LSP type-parameter uses = word tokens spelling the name after its declaration up
     to the fn body's end, not after a `.`; a value named like the parameter also matches (rare). Alt:
     checker-recorded reference spans per Type leaf (types carry no spans yet).
471. D471 (c5 slice 1): a generic struct / enum instance is its own nominal type named by its canonical
     args (`mod.Pair<u8, u64>`), registered beside the templates in `program.structures` /
     `enumerations` (owned by `Program::structure_instances` / `enumeration_instances`). Its fields are
     re-resolved from the template's written field types with the params bound to the args, so layout,
     copy / linear / cleanup traits, drop glue and field access reuse the non-generic paths unchanged.
     Alt: one generic type with substituted field views (every layout / trait / drop site learns args).
472. D472 (c5 slice 1): args come from the literal / variant path (`Pair<u8, u64> { .. }`,
     `Opt<u8>.some { .. }`) or from the expected type (`let q: Pair<i32, bool> = Pair { .. }`, `.none`
     where an `Opt<u8>` is expected); otherwise E0102 "needs type arguments" (no inference from field
     values yet). A bare template name in a type is E0102. Alt: infer args from field values.
473. D473 (c5 slice 1): inside generic code `Pair<T, u8>` is a check-only parametric shape
     (`TypeTraits::parametric`, Parameter leaves size 0); unify / substitute see through its args and the
     codegen clone maps it to the concrete instance (`substitute_instance_type`). The LSP root recheck
     keeps the instances made while a phase visited another unit (`root_made` false, from
     `Program::checking_unit`: a root use through a lib alias is the root's); one the root made
     (or naming the root module) drops them all and falls back to a full check
     (`instances_forgotten`), as does a recheck reusing a kept parametric one (its parameter
     leaves are another unit's). The cache key needs no new shape: `interface_text` now spells the template's param names, and instance layouts come from
     the template's fields (already in the interface). Alt: per-root instance ownership.
474. D474 (c5 slice 2): a generic alias `type Twin<T> = Pair<T, T>;` checks its target once with
     the params opaque (cycles, unknown names) and expands per use: the written target re-resolves in
     the alias's unit with the params bound (`Twin<u8>` IS `Pair<u8, u8>`, budgets spent as that
     spelling). Bare use / wrong arity = E0102; bounds / const params stay E0901. Interface text spells
     the params (`type Flip<A,B>=..`) since a swap keeps the parametric target name. Alt: memoize one
     resolved type per (alias, args).
475. D475 (c5 slice 2): `T.Name` (T bounded by an interface declaring `type Name;`) is an opaque
     projection leaf (`Type::Parameter` named `T.Name`, move-only); a bound method's `Self.Name` on T
     is `T.Name`. Generic calls and codegen clones map it through the argument's impl
     (`Program::associated_types`), or to the caller's own projection in a generic body; it binds
     nothing during inference. Unknown name / unbounded T = E0100. The parser takes `X.Name` in a type
     only when X is a type param of the fn being parsed (else E0003 as before). Impl lines in interface
     text spell their resolved associated types. Alt: `T::Name` / `<T as I>.Name` (explicit interface).
476. D476 (c5 slice 3): a method of a generic struct `fn Pair.m(..)` has the template's params in scope
     (copied as its leading generics at declare, bounds included, `Function::owner_generics`); `Self`
     in its signature (only) is `Pair<A, B>`. Receiver instance binds them (`p.m()`), args on the
     type bind them (`Pair<u8, u64>.make()`, count = template arity), method args bind the method's
     own (`p.pick<i64>()`), else inference from args. Spec note §11 pending review. Alt: `impl<A, B>
     Pair<A, B> { .. }` blocks / `fn Pair<A, B>.m` repeating the params.
477. D477 (c5 slice 3): a generic alias in a literal / variant path (`Twin<u8> { .. }`,
     `OptA<u8>.some { .. }`) names the expanded instance; method calls through an alias
     (`Twin<u8>.make()`) stay E0901. Alt: aliases only in type positions.
478. D478 (c5 slice 3): bounds on struct / enum params resolve before any field / signature (all
     units); each instance with a use site checks its args: concrete -> conformance (E0414) / Copy
     (E0102), after every impl is known (instances written earlier queue in
     `Program::instance_bound_checks`); a param arg needs the same bound on its declaration;
     parametric composites (`Holder<Opt<T>>`) unchecked (clone instances inherit the generic call's
     bound checks). Alias param bounds stay E0901. Alt: check bounds only at literals.
479. D479 (c5 slice 4): `impl I for Holder` on a local generic struct / enum names the template bare;
     its params are implicit (as D476), so one impl covers every instance: the target is the
     parametric `Holder<T>`, `Self` = `Holder<T>`, template bounds hold in the bodies, and the
     conformance is recorded for the template (an instance satisfies `T: I` through it). Args
     on the target (`impl I for Holder<u8>`, one instance) stay the parser's E0901; impls for
     another module's generic type E0901. Inherent `fn Opt.m` on any enum (generic or not)
     works like a struct's. Alt: `impl<T> I for Holder<T>` (explicit params, per-instance /
     conditional impls).
480. D480 (c5 slice 5): `drop fn Holder(self: &mut Self)` on a local generic struct names the
     template bare; its params are implicit (as D476), the receiver is the parametric
     `&mut Holder<T>` (written `Self` or `Holder<T>` with the template's params in order), and one
     destructor covers every instance: each instance is not Copy, needs cleanup, and its drop
     glue calls the destructor's instance for its args. A bare `Holder` written in an impl
     method (not `Self`) is the bare template (E0102), not the instance. Enum destructors
     (generic or not) stay unsupported. Alt: `drop fn Holder<T>(..)` with explicit params.
481. D481 (c5 slice 6): an instance nests at most 256 levels of generic type arguments
     (`Holder<Tag<Holder<..>>>`, counted per instance through its args, composites included);
     past it make_instance fails E0002. Self-growing instantiation (generic fn calling
     itself with `Holder<T>`, destructor building `Holder<Tag<T>>`) stops in ~0.1 s, not at the
     name budget (4 s / 20 s). Alt: the 4096-level type nesting limit (slow: quadratic names).
482. D482 (c5 slice 6): `Self` in a generic struct / enum method's or destructor's body is
     the parametric instance `Pair<A, B>` (annotations, casts, type args, `Self { .. }`,
     `Self.make()`, `Self.some { .. }`), rewritten at declare like the signature. A
     non-generic owner's body still has no `Self` (E0100). Alt: resolve `Self` per lookup.
483. D483 (c5 slice 6): `Twin<u8>.make()` through a generic alias calls the target
     template's method with the expanded instance's args (`Pair<u8, u8>.make()`); an alias
     whose target template lives in another module keeps E0901. Alt: alias methods.
484. D484 (c5 slice 7): `const N: T` (T any integer type) on a generic struct / enum takes an
     integer literal (optionally `-`, folded like an array length, range-checked against T) or an
     enclosing const param of the same type; an instance keeps the value as an arg spelled by its
     decimal (`Buf<u8, 4>`), so each value is a distinct instance with its own layout. The
     template's own field check folds `N` as 1. Const params on aliases / fns and methods / impls
     / destructors on const-generic types stay E0901 (c6). Alt: a separate const-arg vector.
485. D485 (c5 slice 7): a bare generic literal / variant payload (`Pair { a: 1 as u8, b: 2 }`,
     `Opt.some { v: x }`) with no expected instance infers the template's args from its field
     values like a generic call (hinted values first, others checked alone: `2` -> i32); an
     unbound param is E0102; templates with const params need written args. Alt: require args.
486. D486 (c5 slice 7): `drop fn E(self: &mut E)` / `drop fn Opt(self: &mut Self)` declares an
     enum destructor (generic or not): not Copy, needs cleanup, runs before the payload drops. A
     variant arm of an owned match is E0206 (it would take the value apart and skip it); a
     wildcard-only owned match drops the whole value. Alt: owned match runs the destructor on a
     copy first (Rust forbids moving out of Drop types too).
559. D559 (c1): a type argument is a type, or an integer / char literal (optionally `-`) for a `const` parameter
     (`Mat<3, -4>`); a bare name (`Mat<R, C>`) parses as a type and the checker decides later whether it names a
     const parameter. Braced `{ expr }` const arguments wait for c6. Bounds are `+`-joined paths; no `where`.
     `Type::args` / `Expr::type_args` are shared, null when absent, so non-generic trees pay one pointer.
     Alt: an expression grammar for const arguments now (formatter / ambiguity work with no checker to use it).
560. D560 (c1): the spec §11 expression rule runs as a token scan before parsing: from `<` to its matching `>`
     only type tokens may appear (names, `::`, `,`, `&`, `mut`, `own`, `?`, `[ ]`, literals, `-` before a number
     after `<` / `,`, `(` only where a type starts), `>>` closes two lists, `>=` / `>>=` close none; the list is
     generic iff that `>` is followed by `(`, `.`, `::` or `{`. So `g(a < b, c > (a))` is one generic call
     (spec-deterministic) and `a < h(a) > (a)` stays a comparison chain (E0004). No backtracking parse.
     Alt: speculative parse + rewind (needs parser state + layout rollback).
564. D564 (c2): impl methods are ordinary `T.m` functions in the impl's module (`Function::implementation`), so
     `find_method` finds them unchanged; no separate impl table yet. Alt: per-type impl table (needed for slice 2).
565. D565 (c2): an impl method or associated type the interface does not declare = E0703 (spec names no code).
566. D566 (c2): a method name is one per type: an impl method clashing with an inherent method or another impl's
     = E0706, even when the signatures agree (spec: no implementation chosen). Alt: share one compatible method.
     Superseded (user 2026-11-22, IS1): an inherent `fn T.m` IS the implementation; no name-taken error (docs/architecture/interface-syntax-revert.md Approach, D706).
567. D567 (c2 slice 1): interface text gains `interface` / `impl` lines (modules without them keep their bytes);
     the `crux-deep-3` prefix bump waits for slice 2 with generic signatures. `Self.Name` parses only after `Self`.
568. D568 (c2): E0701-E0708 belong to the doc check (D391), and every code needs a manual ch. 13 row (lane C,
     `test_every_source_code_is_indexed`), so slice 1 emits indexed codes with rule-specific messages: missing /
     mismatch / extra = E0102, duplicate impl / method clash = E0101, coherence / `pub` visibility = E0111. The
     E07xx names in D565 / D566 / the c2 notes are the spec table's meanings. Proposed real block (lane C rows,
     then a lane B swap): E0411 legacy form, E0412 missing, E0413 mismatch, E0414 undeclared conformance (c3),
     E0415 coherence, E0416 shared name, E0417 visibility, E0418 duplicate.
569. D569 (c2 slice 2): a method from an impl in the interface's module (foreign target) is callable only from
     modules importing that module (else E0102 naming it), so the caller's deep interface hash covers the impl.
     Alt: callable everywhere + fold every impl-providing module into dependents' keys (wider rebuilds).
570. D570 (c2 slice 4): impls for enums + primitive scalars (ints, floats, bool, char). A primitive has no module,
     so only the interface's module impls for it (generic interfaces later: also a type argument's module, spec 11
     `impl Mul<Vec3> for f32`). Their methods have no table: lookup scans impl fns of this module, the enum's module
     and this module's imports; two matches = E0101. Composite targets (`i32?`, `&T`, arrays) stay E0901.
     Alt: per-type method table on Program (stale across editor root rechecks).
     Superseded (user 2026-11-22, IS1): statement `T impl I;` in a module defining T, I or a type in I's args, any target (D700).
571. D571 (c2 slice 4): `interface I<T, ..>` takes unbounded type params (bounds / const params E0901); an impl
     must give exactly that many type args (E0102), each resolved in the impl's unit and substituted for the
     param in requirement compares; one impl per (interface, args, type). A primitive target may also live in a
     type argument's module (spec 11 operator rule `impl Mul<Vec3> for f32`). Two instances on one type that
     share a method name still clash (E0101) until operator dispatch by argument type (c2 leftover).
     Superseded (user 2026-11-22, IS1): placement = D700 for every target; two instances sharing a name -> qualified `fn T.I<A>.m` (D701).
     Alt: allow the type-argument module exception for every target, not only primitives.
593. D593 (c2 slice 5): the E0411-E0418 swap (D568) gives E0414 to an unmet interface bound only; an unmet `Copy`
     bound stays E0102 (Copy is a property, never an `impl`). `syntax_adjustment_cases.json` interface fixtures move
     to `impl` form + E041x and run as supported; `multiple_compatible_interfaces` flips from run to E0416 (spec 11:
     one method name per type). Alt: E0414 for Copy too.
     Superseded (user 2026-11-22, IS1): one method may satisfy several conformances; `multiple_compatible_interfaces` runs again (docs/architecture/interface-syntax-revert.md A4).
594. D594 (c2 slice 5): an interface named where a type goes (`value: &Scored`) is E0901 "used as a type (dynamic
     dispatch) is not implemented" until R4d d1, not E0100 unknown type; the `&Scored` seed case carries
     `pending_step: "R4d d1"` and stays unsupported.
- D-C132 (b3): D-C210 (type-parameter wrap not the sole `wraps` variant) reports E0304, the duplicate-wrap code,
  since it is the "could wrap one type twice" case; E0305 = bad target form + use-site chain. Alt: own code.
- D-C133 (b3): `wraps` is contextual (only after a variant name), not a reserved word, so existing `wraps`
  identifiers keep working. Alt: reserve it (spec keyword list).
728. D728 (c7): interface generic params take a trailing default (`interface Add<Rhs = Self>`, spec grammar
     `generic_param [ "=" type ]`); an omitted argument fills from it, `Self` = the conformance target. A default on a
     fn / struct / enum param -> E0102. Alt: write `Add<Vec3>` always.
729. D729 (c7): operator dispatch = the left operand's (hinted) type is a user struct / enum -> its `std::ops`
     conformance methods for the operator (Program::conformance_methods); one -> it; several (`Mul<f32>`, `Mul<V>`)
     -> the right operand's hint picks, an untyped literal picks the only integer / floating Rhs; none / several ->
     E0102. `!=` = `!a.eq(&b)` (Eq's `other: &Self` auto-borrowed). `a op= b` on a user type = `a = a.op(b)`, left
     must be copyable (E0102), lowered through the assignment target (no double evaluation). Alt: E0405-style
     explicit method calls for mixed Rhs.
730. D730 (c7): non-overloadable operators on a user type (`&&`, `||`, `+%`, `-%`, `*%`, unary `-%`) -> E0102
     "cannot be overloaded" (no new code). Ordering operators on a user type -> E0901 until `ops::Order` (slice 2).
731. D731 (c7): user code names the interfaces module-qualified (`import std::ops;` + `impl ops::Add`,
     `fn V.ops::Mul<f32>.mul`, `type V.ops::Add.Output`): symbol imports (`import std::ops::Add;`) cover structs /
     enums / fns / constants / aliases, not interfaces (modules.cpp `symbol`). Alt: extend symbol imports (slice 2).
732. D732 (c7 slice 2): spec 11 "Order requires Eq" is checked at each ordering operator on the type (E0102
     "Order requires Eq"), not at the conformance declaration (no interface inheritance, D-spec 11). Alt: E0102 at
     the `impl ops::Order` / statement once all conformances are known.
733. D733 (c7 slice 2): symbol imports cover interfaces (`import std::ops::Add;`, `as` aliases); an interface the
     importing module declares itself wins over an imported one of the same name. Replaces D731's "not interfaces".
734. D734 [L] (c7 slice 2): `std::ops::Ordering` = `enum { less, equal, greater }` with `Eq` and the tests
     `is_lt` / `is_le` / `is_gt` / `is_ge` / `is_eq`; `a < b` lowers to `a.compare(&b).is_lt()`. Alt: a
     `c enum Ordering: i8 { less = -1, .. }` compared by value (cheaper at O0, exposes the representation).
735. D735 [L] (c7 slice 3): builtin scalars meet std::ops bounds through their operators: ints Eq, Order,
     arithmetic, bit ops (Neg signed only); floats Eq, `+ - * /`, Neg, never Order (spec 11) nor Rem (no float
     `%`); bool Eq only; char none yet. A scalar instance of a generic body lowers to the plain operator. A
     scalar left operand with a user right one (`2.0 * v`) dispatches to the scalar's statement conformance
     `f32 impl ops::Mul<V>;`, an untyped literal taking its scalar type. Alt: char Eq + Order; bool BitAnd ..;
     reversed lookup on the right operand's type (`V impl MulLeft<f32>`).
736. D736 [L] (c7 slice 4): `std::ops::Index<Idx = usize>` (`type Output; fn index(self: &Self, idx: Idx):
     &Self.Output`) and `IndexMut<Idx = usize>` (`type Output; fn index_mut(self: &mut Self, idx: Idx): &mut
     Self.Output`); `a[i]` on a user type = the place `*a.index(i)`; a mutable use (assignment, `op=`, `&mut`,
     `&raw mut`, `&mut self` receiver, through fields / nested indexes) = `*a.index_mut(i)`. One unqualified
     `type T.Output = X;` meets both (no E0416 for that pair); differing qualified Outputs -> E0102 at `a[i]`.
     Writing without IndexMut -> E0104. Several `Index<X>`: the index type picks, a literal picks `usize`. Alt:
     IndexMut without its own Output (needs interface inheritance); Rust-style `IndexMut: Index`.
737. D737 (c7 slice 5): bounds take interface args (`T: ops::Mul<f32>`, omitted ones = defaults, `Self` = the
     bound type); a bound is met by the conformance with exactly those args (conformance_homes key), so
     `T: ops::Mul` (= `Mul<T>`) is no longer met by a `Mul<i32>`-only type (E0414 names `Mul<f32>`). A scalar
     meets it when every arg is the scalar, else through its statement conformance (`f32 impl ops::Mul<V>;`;
     `T.Output` and the call then use that conformance, instances.cpp `statement_conformance`). Args are concrete types (one naming a type parameter -> E0901);
     no associated-type constraints (`Output = T`, spec 11 "no bounds on associated types"), so chains `a + b
     + c` on T stay unsupported. Operator methods declaring `fails` -> E0413 with the spec 11 reason (`async`
     fns do not parse yet). Alt: own code for the fails ban; bound args by parameter (`Mul<T>`) now.
738. D738 (c7 slice 5): the hint of an operator on a user type is its chosen std::ops method's result (the
     Output), not the left type; an operand with no hint (a generic call, result `T.Output`) beside an untyped
     number literal is checked first and types the literal (`sum(f, f) != 4.0`, f: f32). Alt: keep the f64
     literal fallback and require a typed `let`.
739. D739 (c8): G9 at the R4c end = paired, interleaved generic-vs-monomorphic CPU ratio (`gen_project.py
     --generics` vs `--generics mono`, Release crux, 10k O0 / O2 + 100k O0, cold + noop, 5 pairs, limit 1.10
     as D195) + exe bytes. The D43 wall budget rows and the CPU rows vs the cached R4a-end baseline
     (`phase_end.ps1` T2 / T3, Win + Linux, quiet host) are not run (FAST MODE) -> ROADMAP "Hardening debt (R4c
     phase end)". Alt: the full phase_end G9 now.
740. D740 [user 2026-11-22] (c7f): a bound on a std::ops interface with an associated `Output` (Add Sub Mul
     Div Rem Neg, BitAnd BitOr BitXor BitNot, Shl Shr; bare or with bound args, `T: ops::Mul<f32>`; not
     Index / IndexMut) implies `Output = T` in the generic body: `T.Output` resolves to T and the bound
     operator call returns T, so `a + b + c`, `-a * b`, `v * 2.0 * 3.0` chain on T. A conformance with
     Output != Self still conforms (non-generic use unchanged, D738 hint), but standing for such a T is
     E0420 at the instantiation site (generic call, generic type instance; also a scalar statement
     conformance, `f32 impl Mul<V>` with Output V). No `Output = X` bound syntax (maybe later, spec 11
     note). Alt (not taken): option 1 `T: ops::Add<Output = T>` assoc-type equality bounds.
741. D741 (d1; applies user D946): object safety is per method. A requirement with no `self` receiver, `self`
     by value, generic, or naming `Self` in a parameter / the result has a null vtable slot; calling it through
     `&I` is the new E0421 (at the call), while `&I` stays formable for the other methods. A `self: &mut Self`
     requirement through `&I` is E0102 (use `&mut I`). `&mut I` -> `&I` is not coerced yet (debt row). Alt:
     Rust-style whole-interface object safety (E0421 at `&I`) — rejected by D946.
742. D742 (d2 slice 1): `fn(A): R` result binds the rest of the type (`fn(): i32?` returns `i32?`); an optional /
     array of pointers is parenthesized (`(fn(i32): i32)[2]`). A field holding a pointer is called as
     `(s.f)(x)` (`s.f(x)` stays a method call); `t[i](x)` and a local `f(x)` call directly. A named fn in
     value position always has its exact pointer type (no generic instance coerce yet: E0901). Alt: `s.f(x)`
     falls back to a fn-pointer field when no method matches (ambiguous reading; rejected for now).
743. D743 (d2 review): a `?` / `[N]` / `*` suffix never applies to a `fn(..)` pointer directly: with a `:`
     result it binds the result (`fn(): i32[2]` returns `i32[2]`), without one it is E0003 (parenthesize:
     `(fn(&mut World))[4]`). One rule for both shapes; slice 1 read `fn(&mut World)[4]` as an array of
     pointers but `fn(): i32[2]` as an array result. Alt: suffix after a result-less `fn(..)` binds the
     pointer (shorter tables, asymmetric).
744. D744 (b6): a `ref struct` value is a borrowed aggregate in the engine: each borrowed field's loans sit at
     that field's projection (like `?&T` payloads), so field assignment replaces / adds that field's loans and the
     whole value keeps them through its last use. Storage limits are E0207 (field of a non-ref struct, enum
     payload, `new` / `own`, global); a type argument stays E0204 (D665: type args never hold borrows) until
     generics specify ref struct args. `&RefStruct` (and so `self: &Tokens` methods) stays E0902 "references to
     reference-containing storage" until the engine models two-level loans (b7). A ref struct parameter's
     loans root at their own field paths (distinct referents), so `*c.m += *c.v.p` is not a self-conflict.
     Alt: one summary loan per ref struct value (simpler, rejects every disjoint field use).
745. D745 (b7): `&R` / `&mut R` (R a ref struct) = two-level loans. `&t` merges the loans t carries into the
     new reference's permits (+ child edges), so they stay live while the reference does. A `&R` parameter
     gets one loan per borrowed field path at {param, [carried_loans, path]}, a child of the parameter's own
     loan; reading `self.p` yields it, `&R` (shared outer) makes `&mut` fields read-only (E0104). `from
     p.a.b` names a field path: callee loans must lie under it (E0204), caller reborrows what that field
     carried at the `&t` site (recorded per loan, since t may die right after). Limits (slice 1): `&R`
     only as a whole parameter type or a call argument (no local binding / result / field / nesting:
     E0902; field `&R` incl. self-reference E0207); storing a borrow through the reference is E0902.
746. D746 (d3 slice 1): a capturing closure literal = an initializer of an anonymous ref struct
     `mod.$closure<N>$env` (one `&x` / `&mut x` field per captured outer name), checked where the literal
     stands; the lifted fn gets a hidden first param `$env: &Env` (Fn) or `&mut Env` (FnMut) and each
     captured `x` in its body reads `*$env.x`. A capture is `&mut` when the body assigns it (place root),
     takes `&mut` of it, or calls a method on it whose struct method takes `self: &mut` (a `var` binding
     only; unknown receivers / deeper paths `x.f.m()` on a `var` are conservatively `&mut`). Calling an
     FnMut needs a `var` closure (E0104); a capturing closure to `fn(A): R` is E0102. FnOnce needs owned
     captures, so it arrives with d4. Alt: decide `&` / `&mut` from the checked body (needs the body
     checked before the enclosing fn) or Rust-style unique-immutable borrows.
     Alt: keep the referent local live while any reference to it is (liveness change; allows `let r =
     &t`, deferred to debt).
747. D747 (d3 slice 2): `F: Fn(A): R` / `FnMut(A): R` bound only a generic fn's own parameter,
     and F appears in its signature only as a whole parameter type (`F`, `&F`, `&mut F`; E0204
     otherwise), so a closure type argument (a ref struct holding loans) never outlives the call;
     its loans are the by-value argument's. Instances call the closure fn directly. A `fn(A): R`
     pointer meets the bound. F is noncopyable in the body (`move f`). Alt: Rust-style copyable
     F when every capture is shared, or letting F flow into results with the loans carried.
748. D748 (d3 slice 3): `&Fn(A): R` / `&mut FnMut(A): R` = a d1 fat ref whose vtable is
     `[call, drop, size, align]` (slot 0 = the closure fn, which takes the env pointer first);
     only `&c` / `&mut c` of a capturing closure coerces (a fn pointer keeps `fn(A): R`; a bounded
     `&F` waits, E0901). `&FnMut` must be `&mut` to call. A capture whose binding is a shared
     borrow (`&T`, `self: &S`, slices, StringView, `&I`) is copied into the env as-is (field type =
     the borrow, loans carried by the ref struct) instead of `&&T`; `&mut T` / ref struct captures
     stay E0901. Alt: a thunk so fn pointers coerce to `&Fn`; reborrowing `&mut T` captures.
749. D749 (d3 slice 4): a `&mut T` capture reborrows into the env, shared (`&*x`, Fn) when the
     body only reads through it, exclusive (`&mut *x`, FnMut) when it writes through it or calls
     a `self: &mut` method; assigning the captured reference itself is E0901 (no write-back to
     the outer binding). Copyable ref structs copy in like `&T`. A closure nested in a closure
     captures only the enclosing closure's own params / locals (beyond it: E0901). Alt: Rust's
     unique-immutable borrow for `&mut` captures (always exclusive); chaining nested captures
     through the outer `$env`.
750. D750 (d3 slice 5): a nested closure capturing a name from beyond its enclosing closure
     makes the enclosing closure capture it too (its scan takes the inner literal's captures
     with their flags, so an inner write makes both FnMut); the inner env borrows through the
     outer `$env` (`$env.x` / `&*$env.x` / `&mut *$env.x`). A `&Fn(A): R` meets `F: Fn(A): R`
     and `FnMut`, a `&mut FnMut` meets FnMut; instances call vtable slot 0. Alt: copy the
     outer field into the inner env only (no chained loan); `&Fn` meeting FnMut refused.
751. D751 (d4 slice 1): `fn [move x, ..](..)` lists only `move` entries (a name the enclosing
     fn / closure binds, once each; E0003 / E0100 otherwise). A listed capture is an owned env
     field of x's type, initialized by `move x` (a copy when copyable), read / written in the
     body as `$env.x`; an env of only owned captures is an ordinary struct (not a ref struct)
     with drop glue, so each capture drops once with the closure. A body that moves a
     noncopyable listed capture out (`move x`) makes the closure FnOnce: the closure fn takes
     the env by value, a call `c(a)` passes `move c` (second call E0201), and it meets no
     Fn / FnMut bound (E0414) nor `&Fn` (E0102). Moving out a borrowed capture is E0205 (hint
     `[move x]`); a nested closure moving a name its enclosing closure captures is E0901.
     Alt: Rust's `move` closure keyword (all captures by value); FnOnce chosen at the bound.
752. D752 (d4 slice 2): `F: FnOnce(A): R` on a generic fn's parameter is met by every closure
     (Fn / FnMut / FnOnce), `&Fn` / `&mut FnMut`, an Fn / FnMut / FnOnce-bounded parameter and a
     `fn(A): R`; an FnOnce-bounded parameter meets no Fn / FnMut bound (E0414). `f(a)` passes
     `move f` (second call E0201); `f: &F` with F FnOnce is E0102. Instances: an FnOnce env goes
     by value, an Fn / FnMut env by `&f` / `&mut f` (it then drops at the instance's scope end).
     `own Fn..` through `new` + the all-owned rule split to slice 3 (time box). Alt: refuse Fn /
     FnMut closures at FnOnce bounds; borrow-only FnOnce calls.
753. D753 (d4 slice 3): `own Fn(A): R` / `own FnMut` / `own FnOnce` = an owned fat {env box,
     vtable} (`Type::owned_closure`, 16 bytes), made by `new fn [move x](..) { .. }` (the parser's
     only `new` of a non-struct) coerced where one is expected; the vtable is d3's `&Fn` one
     `[call, drop, size, align]`. All-owned rule: a boxed env with any borrowed field is E0207
     naming the captures. `own Fn` / `own FnMut` calls go through `&f` / `&mut f` (FnMut needs a
     `var`, E0104); `own FnOnce` takes any non-consuming closure, its call moves f and frees the
     box after (drop slot, then free by size / align). A body-FnOnce closure as `own FnOnce` is
     E0901 (its fn takes the env by value -> needs a by-pointer thunk). An inner `[move x]` of an
     enclosing closure's capture consumes it there (outer FnOnce; E0205 when the outer borrows
     x). Box trace label = `closure` for every env. Alt: Rust `Box<dyn Fn>` with implicit
     unsizing of any `own Env`; a thunk per once closure now.
754. D754 (d3 slice 6): `&p` / `&mut p` of a native `fn(A): R` coerces to `&Fn(A): R` / `&mut
     FnMut(A): R`: data pointer = the pointer's slot, vtable slot 0 = a lowering thunk `(ptr env,
     A..): R` that loads the pointer and calls it (named after the IR signature, linkonce like
     drop glue); `extern C fn` pointers E0102. A bounded `&F` / `&mut F` coerces when the bound
     allows the target kind (FnMut bound -> `&mut FnMut` only, FnOnce bound never; E0102) and the
     signature matches; each instance fills the vtable (closure env -> its vtable, fn pointer ->
     thunk, F = the same `&Fn` -> `*f`, other `&Fn` kinds E0901). Alt: refuse fn pointers (users
     wrap them in a closure); Rust-style blanket `impl Fn for fn`.
755. D755 (d3 slice 7): a closure in a generic fn is generic over all of the enclosing fn's
     parameters (Rust: closures inherit the parent's generics): the parser gives a literal that
     names one of them those generics, the checker gives every capturing one them, and its env
     is a generic struct template typed by its identity parametric instance (`Env<T>`). Each fn
     instance substitutes the env (`make_instance` maps the resolved field types) and
     instantiates the closure fn with the env instance's args, so calls stay direct. A
     non-capturing one naming T is a generic fn (E0901 as a fn pointer); boxing one as
     `own Fn` E0901 (next slice). Alt: only the parameters the closure uses (smaller instance
     sets; needs a use scan of types).
756. D756 (d4 slice 4): an `own FnOnce(..)` call consumes the env through vtable slot 0, for
     every closure kind: slot 0 of a `crux_vt$<env>$FnOnce` table is a thunk
     (`crux_oncethunk$<closure fn>`, `(ptr env, A..): R`) that hands a body-FnOnce closure fn its
     env by value from the box (Direct leaves loaded, an Indirect env passes the box itself) and
     calls an Fn / FnMut closure fn with the pointer, then drops the env in place. The call site
     then frees the box by the size / align slots without the drop slot; dropping an uncalled
     owner still runs drop + free. Alt: a per-vtable flag word telling the call site whether
     slot 0 consumed (two call protocols; rejected: one protocol keeps the call site fixed).
     Captured closures called in a body: an FnMut one (`own FnMut`, FnMut closure, FnMut-bounded
     F, `&mut F`) makes the closure FnMut; an `own FnOnce` / FnOnce-bounded F one is consumed
     (owned capture -> FnOnce closure, borrowed -> E0205).
757. D757 (d5): a generic parameter's bound may name an EARLIER parameter of the same list and its
     associated type (`<I: Iterator, F: Fn(&I.Item): bool>`); a later one (`<F: Fn(I.Item), I: ..>`)
     stays E0003. Alt: any order (two-pass list; rejected for now: reading order = declaration order,
     like Rust's where-less bounds in practice). Lifting later accepts strictly more.
828. D828 (d1b builder) vtable release slots are trailing: `[req 0..N-1, drop, size, align]` (N = requirement
     count). Requirement slot indices stay as d1; `drop` = T's drop glue `crux_drop$T(ptr)` or null when T needs
     no cleanup; size / align = `ptr inttoptr (i64 w to ptr)` (LLVM alloc size / ABI align). One `[N+3 x ptr]`
     constant, no header struct. An instance vtable is named by the instance type
     (`crux_vt$<module>.<Tmpl><Args>$<module>.<I>`, quoted). Alt: header `{drop, size, align}` before the slots
     (Rust's order; would shift every slot index).

## Steps
### R4a borrow engine + M2
- a1 [O] `generics-borrowing.md` (ROADMAP row 1 in full): plain `T`, `Copy` / `Linear` bounds (later `ref`),
  closure + associated-type borrow rules, `from` defaults, the check-once guarantee (D115), an adversarial catalogue
  (Rust soundness issues, NLL / Polonius problem cases), paper code (iterators, Map, sort_by, Rhift GPU API, Ptah
  handlers) each tagged with the step that compiles it, restrictions that can be lifted later. Check: reviewer high.
- a2 [O] Reference model + generator (D108), ctest `borrow-model` (fast: 300 seeds; `slow`: 20k). Baseline class
  counts vs today's cruxc go in Notes. Check: unsound = 0 (else blocker -> report). Fail-on-old: a scratch build
  with one conflict check disabled -> the model flags it.
- a3 [O] `borrow_cfg`: blocks + edges for if / while / for / break / continue / return / match / try / defer exits;
  a backward liveness worklist replaces `liveness()` + `LoopHeads`. Check: verdicts unchanged across the suite; new
  live sets are a subset of the old on the corpus (temporary diff hook, removed in commit 2); unsound 0; liveness
  work linear at depth 15 / 60 for the nested shape; the loan chain within depth + 3 passes (Notes a3).
- a4 [O] Forward loan worklist + CoW State + result summaries (D105); delete `loop_heads`; remap the meter sites.
  Check: `test_borrow_scaling` (D106) RED on old (whiles, discards), green on new; chain / nloops2 / nloops3 /
  depth pinned by the growth bound, not linear (D142, D143; R4a+ aims at linear); every verdict the same
  or model-justified (listed in Notes); perf gate: `borrow_work` re-recorded with 10k cold <= 191574, other
  counters exact. Reviewer high. Stop if: a probe stays > 9 units/byte -> report data (the budget still bounds it).
- a5 [O] Recalibrate (D107; S1 probes rebuilt in `C:\repos\tmp\r4a\`) + borrow-stopgap.md Notes; E0202 / E0902
  split (D109). Check: one message test per case, RED on old (E0902 on may-conflict); D54 tests re-sorted.
- a6 [O] Partial moves + optional matching (D110; done: D146, D147, Notes a6). Check: one test per rule + model cases; RED on old (E0902 :1381).
- a7 [O] Results through owners / refs: the obligation follows the owner path; a deref-move or match discharges
  it (done: D148-D150, Notes a7). Check: tests; RED on old (E0902 at checker.cpp:391-406 / :2019-2047).
- a8 [S] Phase end: G1-G8 + G3 G4 G10 G5 G6, fuzz replay (borrow stage) + a libFuzzer borrow run by run count,
  model slow tier, IMPLEMENTATION.md codes, ROADMAP ticks (CFG row, M2 row), bump (D119).

### R4b surface
- b1 [S] Nits: #10 (pub signature / field / payload naming a non-pub type, aliases followed -> E0116); #12 (a flat
  chain = one tree level, checked + lowered iteratively); `::` path (profile, fix the quadratic site). Check: each
  RED on old (accepted / E0002 / > 10 s Debug at 400k segments).
- b2 [S] `=>` bodies (spec §4): the parser at :1133 builds `{ return e; }` / `{ e; }` and sets
  `Function::expression_body` for formatter round trip; `=> {` -> E0003 "use a block body". Formatter, grammars,
  corpus. Check: void / value / `fails` (`=> ok(v)`, `=> call()`) tests, fmt idempotent, grammar check.
- b3 [O] `wraps` (spec §8): parse in the enum loop :984; one-step wrap in `try` / `return call()`; E0304
  duplicate wrap; E0305 for chains and for optional / ref / Result targets; `match .io { cause }`; traces when H1
  has them; examples updated; `crux-deep-2`. Check: rejection tests, run tests O0 / O2. Simplicity review: wrap
  applies to any `Result<_, E>` expression at `return` / `=>` / `try`, not only calls (D-C211); generic `inner wraps
  E` (E a parameter) only as the sole `wraps` variant, checked at the declaration (D-C210).
- b4 [O] `drop T { }` + field defaults (D112): owned `self`; moved-out fields skipped, the rest dropped in reverse
  order; defaults = const exprs (constant folding), privacy per spec §9; interface text carries the defaults.
  Check: `trace_resources` tests for cleanup order, migration script run, G5 diff explained.
- b5 [O] `errdefer` (D111) + `linear struct`: error-only cleanup entries in the one cleanup list. A linear value
  must be consumed on every success exit (E0208 names the consumers); aggregates with linear fields are linear,
  never copyable; `discard` rejected. Check: trace tests on both exit kinds, rejection tests, model cases.
  Simplicity review: `errdefer` receiver / arguments copyable only (D-C212); a deferred action owns a linear value
  only when its call consumes it by value, `errdefer` never (D-C213).
- b6 [O] `ref struct` I (D113): marker; borrowed fields only there (E0204 :3011); storage limits (E0207);
  one-scope loans incl. field assignment; copyability; destructor runs before the loans end. Check: a rejection
  test per storage site; model cases.
- b7 [O] [x] `ref struct` II: `from self.field`; the spec's `Tokens` example runs; asset-packer + small Rhift-style API
  test (spec §6 Borrowed structs (`ref struct`)); self-reference rejected. Check: run tests O0 / O2, model differential.
- b8 [S] Phase end: the a8 set + fuzz seeds for the new syntax, manual chapter list, bump.

### R4c generics
- c1 [O] Parse + represent (D114): `<T: A + B, const N: usize>` on fn / struct / enum / interface / alias; type args
  in types; the expression rule of spec §11 with a parser test per ambiguous form; formatter, grammars. Any use
  past parsing -> E0901 "not checked yet". Check: parser tests, fmt idempotent, corpus, non-generic counters exact.
- c2 [O] Interfaces + impls on concrete types: `interface`, `impl I for T`, `Self`, associated `type Item = ..`,
  coherence (spec §11), one impl per (I, args, T), completeness, lookup in `find_method` (D118); interface text
  lists impls (`crux-deep-3`). Check: one rejection test per rule.
- c3 [O] Generic fns checked once (D115): opaque params, bound methods, `Copy` / `Linear` from bounds, inference,
  borrow check once. Calls stay E0901 in executables. Check: body errors reported once, at the definition.
- c4 [O] Monomorphize + lower (D116, D117): instance worklist, clone + substitute, mangling, linkonce + comdat;
  `partition` places instances in the CGUs that use them; the key folds providers; `crux-cgu-2`; counter
  `instances`. Check: run tests O0 / O2, Win + Linux. Incremental: editing a provider's generic body rebuilds the
  using CGU (RED with the fold removed in scratch). `incremental_fuzz.py` with generic edits, 500 seq. Polymorphic
  recursion -> fast E0002. Reviewer high + verifier (cache key).
- c5 [O] Generic structs / enums, associated types in generic code, generic aliases: per-instance layout / traits /
  drop. Check: `tests/layout_probe.cpp` vs clang (`Pair<u8, u64>` ..), drop traces.
- c6 [O] Const generics: `const N` params, `f32[N]` in signatures, `Mat<R, C>`, folded at instantiation. Check:
  tests incl. mismatch rejections.
- c7 [O] Operators: the `std::ops` table + spec §5 SIMD and numeric hardware (D118); binary / unary at
  checker.cpp:2332 / :2312 dispatch to impls for user types; compound assignment for copyable types; floats get no
  `Order`. Check: one test per operator incl. a trapping impl -> panic exit; non-overloadable operators rejected.
- c8 [O] Phase end: the a8 set + G9 with `gen_project.py --generics` (compile time + code size vs a monomorphic
  twin, spec §11 Operators), recheck-instances over the full suite, friction-log review, bump.

### R4d closures + dyn + dogfood
- d1 [x] `&I` / `&mut I`: object safety (spec §11 Object safety), fat ref {data, vtable}, linkonce vtables per (impl, I). Check:
  run tests, escape rejections.
  - d1b slice 1 [x] `&A` -> `&I` for a type param bounded by I (vtable per instance at mono), `&Generic<Args>` ->
    `&I` (per-instance vtable, deduped across CGUs), vtable release slots drop / size / align (D828).
  - d1b slice 2 [ ] call the drop slot through an erased `&I` (via d2 fn pointers or an intrinsic);
    trace test "drop through vtable runs dtor once".
- d2 [x] Closure stage 1: non-capturing `fn(..): R { }` / `=> e`, `fn(A): R` pointer type, named fns coerce. Check:
  tests, grammars.
- d3 [O] Stages 2-3: borrowing closures (anonymous ref struct), Fn / FnMut / FnOnce chosen by the body, static
  dispatch through bounds, `&Fn` through d1. Check: ownership rejections per stage (spec §13 Closure implementation staging), model cases.
  - d3 slice 1 [x] capturing closures as locals: anonymous ref struct env, Fn / FnMut by body, loans to last
    use, E0102 to `fn(A): R` (D746, notes `### d3 slice 1`).
  - d3 slice 2 [x] `F: Fn(A): R` / `FnMut(A): R` bounds on generic fns, static dispatch per closure type
    (D747, notes `### d3 slice 2`).
  - d3 slice 3 [x] `&Fn` / `&mut FnMut` through d1 fat refs, `f: &F` / `&mut F` bound calls, shared-borrow
    captures (`self`, slices, `&T`) (D748, notes `### d3 slice 3`).
  - d3 slice 4 [x] `&mut T` captures reborrow shared / exclusive by body, copyable ref struct captures,
    closures nested in closures (own params / locals) (D749, notes `### d3 slice 4`).
  - d3 slice 5 [x] nested captures beyond the enclosing closure (chained through its `$env`), `&Fn`
    meeting an Fn / FnMut bound (D750, notes `### d3 slice 5`).
  - d3 slice 6 [x] bounded `&F` as `&Fn` (per-instance vtable), fn ptr as `&Fn` (thunk), recheck
    leg (D754, notes `### d3 slice 6`).
  - d3 slice 7 [x] generic-fn captures (+ recheck-instances leg), model / differential cases for
    closure loans (D755, notes `### d3 slice 7`). d3 closed.
- d4 [x] Stage 4: `[move x]`, `own Fn..` through `new`, the all-owned rule. Check: trace tests (each capture dropped
  once).
  - d4 slice 1 [x] `[move x]` capture lists (owned env, dropped once), FnOnce by body (env by value,
    call consumes), E-codes for misuse (D751, notes `### d4 slice 1`).
  - d4 slice 2 [x] `F: FnOnce(A): R` bounds (any closure / fn pointer meets one, call by value in
    instances, each capture dropped once) (D752, notes `### d4 slice 2`).
  - d4 slice 3 [x] `own Fn..` / `own FnMut..` / `own FnOnce..` through `new fn` (owned fat
    pointer, vtable call / drop / free), the all-owned rule (E0207), nested `[move x]` of an
    enclosing capture, ASan (D753, notes `### d4 slice 3`).
  - d4 slice 4 [x] consuming (body-FnOnce) closure as `own FnOnce` via a by-pointer thunk; FnMut
    / FnOnce / bounded-F captures called inside a closure; a generic fn's closure as `own Fn`
    (D756, notes `### d4 slice 4`). d4 closed.
- d5 [x] Dogfood: a1's paper code as `tests/r4_paper/` run tests (iterators over Slice, sort_by, fixed-capacity Map
  with `Hash + Eq`, linear GPU command buffer, `own FnMut` handlers); each pain point -> a friction-log entry.
  Check: all compile + run O0 / O2. Done: 5 programs, ctest `r4-paper`, 21 friction entries, 1 parser fix
  (D757, notes `### d5`).
- d6 [x] R4 end: the c8 set + spec stage table / IMPLEMENTATION.md status, 0.4.0, ROADMAP R4 ticks, STATE.
  Done: notes `### d6` (security review, recheck leg, carries).

## Verification
- Per step: its named check + the exit gate per commit, G3 G4 on the tip. Fail-on-old shown in the commit body:
  a2 mutation, a4 scaling, a5 messages, a6 / a7 E0902 sites, b1 nits, c4 stale CGU.
- Simplicity-review negative cases (simplicity-review.md §5; exact codes at build time):
  - `neg_generic_wraps_not_sole` (D-C210, b3): `enum E<T> { inner wraps T, io wraps IoError }` -> error at the
    declaration (not at a use site).
  - `pos_wrap_any_result_expr` (D-C211, b3): `return r;` / `=> r` / `try r` with `r: Result<_, IoError>` local in a
    `fails Outer` function wraps into `Outer.io`; a non-wrapping `Outer` keeps the mismatch error.
  - `neg_errdefer_borrow_arg` / `neg_errdefer_owned_arg` (D-C212, b5): `errdefer undo(&x);` and
    `errdefer free(move buf);` -> errors naming "copyable arguments only".
  - `neg_defer_owns_linear` (D-C213, b5): a `defer` that takes linear `w` but whose call does not consume it by
    value -> error; `defer close(move w);` with `fn close(w: W)` (non-fallible, by value) accepted; the same in
    `errdefer` -> error.
- Spec §5 negative case `neg_wrapping_library_op` (D-C218): no `wrapping_add` integer method exists (unknown
  method, fix `+%`); saturating / checked library operations stay.
- Engine: model differential unsound = 0 at every step from a2; recheck-instances (D115) green from c4.
- Perf counters: a4 re-records `borrow_work` (<= old 10k cold). Every other step: perf-gate counters exact
  (gen_project uses none of the new syntax). c4 adds `instances` = 0 on gen 10k. G9 at c8 / d6: no D43 row
  regresses > 5% vs the cached R4a-end baseline; the `--generics` shape is reported.
- Debug-info rule (ROADMAP:13), once H1 is on main: instances + closures get DISubprograms + a debugger script test.

## Format bump + security
- Versions (D119): R4a, R4b, R4c ends -> next free patch; R4d end -> 0.4.0. Timings 0.2 additive (`instances`);
  expected.json re-recorded at a4 and c4. Diagnostics schema unchanged (new codes only).
- Key prefixes: `crux-deep-1` -> 2 at b3 (interface text gains wraps / defaults / linear / ref / drop form) -> 3 at
  c2 (generic signatures + impls); `crux-cgu-1` -> 2 at c4 (provider fingerprints). build_id already keeps
  compilers apart; the bumps record the format change. `crux-input-2`, `crux-cache-5` and the runtime are unchanged.
  Capabilities JSON (main.cpp:166) lists each new feature at its sub-phase end.
- Security review (untrusted source): the parser in every syntax step (fuzz seeds + replay, all stages);
  instantiation DoS (c4, D117 tests); CGU key correctness (c4, reviewer high + verifier: a stale object = wrong
  code); borrow soundness (a2-a4, the model = mitigation test, reviewer high); cleanup order (b4 / b5 trace tests).

## Notes (filled per step)
### a2 (branch `r4a-2-model`)
- Model `tests/borrow_model/model.py`: explicit-state, exact. Every trace (each `c` both ways) runs; a
  conflicting access kills the overlapping loans the accessor does not hold (write: all, read: exclusive);
  move / reassign / scope end of an owner or local kills loans into it; using a value that holds a killed loan,
  touching a moved place, or returning a borrow not from the `from` param = reject. Loop heads reach a fixpoint
  on canonical states (allocs renamed, unheld loans dropped, equal loans merged) -> finite, no unroll bound.
  `&mut` var as call arg = fresh reborrow loan. Generator `gen.py` (seeded, well-typed: any non-E02xx /
  non-E0902 diagnostic = `invalid`, gated 0); hand cases + K seeds `seeds.py` (28 self-test cases).
- ctest `borrow-model` (fast, 300 seeds, ~4 s ctest Debug, 8 threads), `borrow-model-slow` (slow, 20k, ~166 s
  ctest).
  Baseline `tests/borrow_model/baseline.json` (cruxc @6994072, `--borrow-work-scale 0`):
  fast agree 110 accept + 187 reject, imprecise 3, over-strict 0, unsound 0; slow agree 7929 + 11970,
  imprecise 69 (E0902: loop-carried reborrow identity, merged loans), over-strict 32 (mostly E0204 on a block
  local's loan held by an outer ref never used again; E0202 on a loan whose later use only lies on paths that
  return first), unsound 0. Verdict classes D140.
- Fail-on-old: scratch cruxc (`C:\repos\tmp\r4a2\mut`) with `(!write && !loan.mut)` -> `!write` in
  borrowing.cpp `access` (reads ignore exclusive loans) -> fast tier unsound 7, rc 1.
- K seeds, today's cruxc (subset analogues rendered from `seeds.py`; K7 / K8 raw text):
  K1 accept (target accept). K2 accept (target accept; `if` arm reborrow of `&mut` param, returned).
  K3 accept (target accept; the subset form: reborrow before the `if`, returned in the arm, `*p = 1` after —
  the `if let m.get_mut` form needs optionals + maps, a6). K4 E0902 (target accept a4). K5 E0902 (target
  accept a4). K6 E0202 (target E0202 + hint, D129; `g(&mut n1, &n1)`). K7 E0901 (cannot arise: no generics /
  fn types). K8 E0902 (target E0204, D128; `*x = y` through `&mut &i32`).
- K verdicts asserted since a3 prep (`seeds.RECORDED`; any change fails, the moving step updates it).

### a3 (branch `r4a-3-cfg`)
- `src/borrow_cfg.{hpp,cpp}`: `build(body)` -> blocks of `Instruction`s (Evaluate / Kill / Before / After /
  Arm) pointing into the AST, block 0 entry, 1 exit. Edges: if / if let / while / for (head block marked, no
  condition keeps the exit edge), break / continue, return, match stmt + expr arms, `try` failure -> exit. Code
  after a jump sits in a block with no predecessors that still flows on, so its sets equal the syntactic ones.
  `defer`: no edge (arguments evaluated at the `defer`; their loans live in the forward pass's deferred list).
- `liveness(graph, charge)`: sorted-vector sets, min-heap worklist on forward-graph postorder rank (reverse-graph
  RPO); a block re-runs only when a successor's entry set grew; a last pass writes `live_before` / `live_after`.
  Meter: |head set| per loop-head visit (D141). `CRUX_INTERNAL_LIVENESS_WORK=1` -> `liveness-work <fn> blocks=
  instructions= visits= transfers=` on stderr (test hook).
- Diff hook (commit 1 only, removed in commit 2): full Win ctest, 201041 bodies, 15.3M sets, 0 supersets, 1111
  strictly smaller (generated model bodies: the old `If` join kept the fall-through set when both arms
  return). Verdicts unchanged; borrow-model fast 110 / 187 / imprecise 3 / over-strict 0 / unsound 0 (= a2),
  slow passes (<= baseline 69 / 32, unsound 0).
- Work (transfers vs instructions; old = old walk node visits): nested shape d15 284 / 228, d60 1049 / 858
  (old 1240 -> 17080). Loan chain d15 1599 / 249, d60 21174 / 924 (old 914 -> 11714): its live sets grow with
  depth and one link crosses one back edge per pass, so the bound is depth + 2 passes, not linear; the forward
  pass (a4) has the same chain shape.
### a4 (branch `r4a-4-loans`; D142 decided: option 1, D143)
- `borrow_cfg::build_forward(body)`: statement-granular forward graph (Steps: Enter / Simple / Close / Prune / ClearHeld /
  ArmExpr / Return / End; static scope level per step; Close names the scope's declared symbols: bindings, `if let`
  and arm payloads, and the call temporaries (`Expr::Temporary`) of its statements). Own graph, not the
  a3 liveness `Graph` (that one splits at `try` + match-expression arms; expressions stay atomic here). `forward_rank` = RPO.
- `forward()`: min-heap worklist on RPO; a block re-runs only when its entry changed; entries accumulate (unite) only at
  loop heads. `loop_heads` / `loop_depth` / `Flow` deleted. CoW State (D105): 16-way persistent trie `Locals`, path
  copy on write; `merge` / `==` skip shared subtrees + leaves. Result summaries `{base.., every_result, k}`
  (`summary_types[k]`), expanded one level by `expand_toward`, projected by `type_at`. `close` is O(declared).
- Meter sites: State copy (1 + held + deferred facts; the borrower set is one vector copy), `unite(State)` (1 per
  shared-in subtree + leaf unites + the borrower set it takes in), `unite(Value)`, leaf `==`, `unknown()` summaries,
  statement / expression visits, `prune` (one unit per holder scanned), `close` (the borrower set once, when a closing
  local held references), liveness |head set| (D141).
  Test hook: `CRUX_INTERNAL_LIVENESS_WORK=1` also prints `forward-work <fn> runs= steps= scans= prune_scans=
  end_locals= units=`.
- Borrower set (`State::borrowers`): ids of the locals that may hold references (a superset), so `prune` visits those,
  not every local. `prune` drops an id once it cleared the local, so n unused borrowers cost n scans in all, not one
  per later statement. Before it was every local with a borrow type and its scans were off the meter: n unused
  `let b_i = &a;` then n `if (c) { }` ran 5.1 s (n = 2000) / 34 s (4000) / 130 s (8000) Debug with units linear (30k /
  60k / 120k), accepted at the default budget. Now 32k units and 1.0 s at n = 2000. A live holder is scanned at every
  prune: n borrowers used after n branches are 8 n^2 units (8.0M at 1000, 32M at 2000), refused at the floor from
  ~800; 3000 is refused in ~2 s (`test_borrow_work_budget` "live borrowers"). Gated by `test_borrower_scans_linear` (`prune_scans`) + the
  `borrowers` scaling probe. Temporaries: a4's first cut never closed them (the scope lists held only bindings,
  `if let` and arm symbols), so they stayed in the state for the rest of the body; `test_forward_temporaries_close`
  pins `end_locals`. An arm of a `match` expression closes its payload bindings only: its temporaries close with the
  enclosing statement's scope.
  Join reads each predecessor edge's out slot by (from, successor index): O(in-degree) per run, so a wide `match`
  (one block, N arms) stays linear; the scans are off the meter, gated by `test_forward_join_scans_linear` +
  the `widematch` scaling probe.
- Verdicts: borrow-model fast 110 / 187 / imprecise 3 / over-strict 0 / unsound 0 (= a3); fast ctest green.
- Units, n -> 4n (u/B at 4n; old in parens): whiles 15->60 281 -> 1091 0.81 (old 23628 u/B), seqloops 454 -> 1804 0.71
  (old 15.3), discards 115 -> 430 0.31 (old 53908): linear, gated. Open: nloops2 3539 -> 104594 25.7 (old 46), nloops3
  17917 -> 277462 99.4 (old 3750), chain 27575 -> 1229075 659 (old 654), depth 2938 -> 30568 13.5 (old 372).
- Why open (plan gap): chain = n + 1 rounds x n statements (lattice height n; block granular worklist cannot beat
  it, 7883 steps at 60); depth: one ref carries n distinct loans (fact sets size n at n points); nloops2/3: liveness
  live sets grow per nesting level + nested heads need depth + 2 passes (liveness visits 482 -> 7322). Dense sets ->
  output itself quadratic; D106 "<= 9 u/B, ratio <= 4.4" unreachable for these without sparse propagation.
- D142 decided (lead, option 1): budget bounds nloops2 / nloops3 / chain / depth; `test_borrow_scaling` pins them
  (`borrow_growth`: u/B at n, 2n, 4n, doubling <= 4.4 + ceiling 1.5x a4 at 4n, D143; fast 15, slow 30). Sparse
  engine -> phase R4a+. u/B at 15 / 30 / 60 / 120: nloops2 3.5 8.7 25.7 85.1, nloops3 23.4 45.6 99.4 244,
  chain 49.3 175 659 2515, depth 4.5 7.6 13.5 25.2. a3 engine at 60: 46 / 3750 / 654 / 372: it fails the pin on
  nloops2 / nloops3 / depth (chain's ceiling now sits above the a3 value: the metered prune scans raised a4's own
  units, so chain is held by the doubling ratio only).
- Time per unit differs ~8x by shape (Debug): nloops2 ~0.13 us (9.8M units 1.3 s), nloops3 ~0.9 us, chain
  ~0.6 us (9.2M 5.9 s at 120; 160 refused at 10.4 s = D87 edge). Budget fixtures -> nloops2 (refused 1.3 s) +
  nloops3 240 (2 s); just-over 260 (6.44M), fits 240 (5.11M); project + noop-key fixtures nloops2 260
  (project test 49 s -> 3 s). depth >= ~700 hits the stack-derived nesting limit (E0002) before the budget.
- a5 input: chain-like units cost most time; recalibrate weights so the floor maps to <= 10 s Debug on every shape.
- perf gate: `borrow_work` 191554 -> 98507 (cold), 191558 -> 98511 (one-body), Win + Linux, recorded once in the
  engine commit (the indexed join unites a block's incoming edges in edge order, +5% over the per-group scan; the
  borrower-set visits on the meter, +0.5%).
- a5 input (borrower scans): a live holder costs one unit per prune, so n live borrowers over n statements are 8 n^2
  units (budget at ~800). A sparse def-use set (R4a+) would visit only the holders whose liveness ends at the
  statement.

### a5 (branch `r4a-5-recal`; D144, D145)
- Recalibration: borrow-stopgap.md Notes `### R4a.5` (table). F 5.2e6 kept (D87 binds, D144), k 9 -> 7 (corpus max
  0.378 u/B); `test_borrow_scaling` u/B bound 9 -> 7 with it. Every over-budget shape refuses <= 2.1 s Debug CPU;
  the a4 chain-160 ~10.4 s did not reproduce. `test_borrow_work_budget` gains the 160-chain case.
- E0202 / E0902 split (D109, D145): `access()` -> `conflict()` (certain / path message + related note at the loan);
  `site` = the borrow expression: a conflict with a loan taken there -> E0902 loop-carried identity. `test_conflict_messages` (path,
  certain, identity): RED on old (path: E0902 "unsupported"). D54: `test_nested_loop_verdicts` at the default
  budget; `loop-rounds` lifted, expects E0202.
- borrow-model: fast 110 / 187 / imprecise 3 / over-strict 0 (unchanged; K4 / K5 stay E0902 via the site rule);
  slow 7931 / 11970 / imprecise 51 / over-strict 48 / unsound 0, re-recorded (was 69 / 32: 18 path conflicts moved
  E0902 -> E0202 per D109, 2 now agree). Conformance: `m = m.slice(1, n)` loop stays E0902 (site rule).
- Review nits (a4): `local_find` + `Locals::at() const` (reads no longer path-copy shared trie nodes: the result
  projection read, the E0301 / scope reads before `store`); close() `loaned` shortcut pinned by the test hook
  `CRUX_INTERNAL_CLOSE_CHECK=1` (full E0204 scan behind the shortcut, a skipped loan -> internal error E9000) +
  `test_close_shortcut_holds` (10 scope shapes, verdicts equal with and without the hook). Shown to fail with the
  shortcut forced on and store's escape check off (store's check reaches every holder first, so close's E0204 is
  the second line of defence).
- Backlog (R4a+ or P2): `resolve_and_typecheck` is quadratic on wide matches (32000 arms: 500 ms -> 5.8 s Debug for
  8000 -> 32000 arms, borrow pass linear: `reference_loans` 332 -> 1333 ms; seen in the a4 fix round).

### a6 (branch `r4a-6-partial`; D146, D147)
- Borrow engine: `Local::moved_fields` (path, certain, span; joins turn one-sided entries into "maybe");
  `places()` wraps `place_paths()` with `check_moved` (prefix of a moved path -> E0201 / E0203, strict prefix
  -> E0206 unless overwritten); `move_field` (D146 scope, E0206 destructor, E0902 through ref / own); Assign
  erases moved paths under the target, E0205 when a moved path is a strict prefix of the target.
  `if let v = &o / &mut o` (D147): checker types `&T` / `&mut T`; `branch_if` borrows `{optional_payload}` via
  `borrowed_payload()` (shared with `match_payload`), `scrutinee_value()` shared with `match_scrutinee`.
- Lowering: per-path "moved" flags (`moved_slots`, `moved_out`, `reset_moved`), `partial_drop` in
  `guarded_drop` and in Member assignment over a partly moved field. Tests: `test_partial_moves_execute` (13
  programs x Debug / Release, free order checked), `test_partial_move_rejections` (12, exact code),
  `test_borrowed_if_let` (5 run + 3 reject). RED on old: E0902 (partial move), E0102 (borrowed if let); the
  rejections test fails on its first case. `test_owned_rejections` keeps E0902 via `new Wrap` (owned allocation).
- Model: `pair` aggregate (two owners) + `pfield` / `pwhole` places, `take_field` / `assign_field`; seeds P1-P12
  are the same bodies as Crux text, RECORDED: model and cruxc agree on all 12 (accept 5, reject 7: E0206 x2,
  E0201, E0203 x2, E0202 x2). Generator unchanged: fast 110 / 187 / imprecise 3 / over 0; slow 7931 / 11970 /
  imprecise 51 / over-strict 48 / unsound 0 (= a5).
- a5 nits: `test_conflict_messages` identity case now `let w = &mut x; *v = 3; v = move w;` in a loop: access()'s
  site rule (with the rule off it is E0202 "error", shown); `identities.find` moved into the conflict branch;
  `borrow_scaling` comment rewrapped.

### a7 (branch `r4a-7-results`; D148, D149, D150)
- Checker: the E0902 sites go (reference / owner types, `validate_result_storage`, `new` / `&` of result-bearing
  values); `contains_result()` and `type_facts` stop at references; a borrowed `match` skips its three per-arm
  E0301 checks (the owner keeps the obligation).
- Borrow engine: `owner_deref` names the -1 step; `result_paths` / `type_at` follow owners. `discharge()` (match
  through a single-target local reference), `borrowed_referent()` + `narrow()` (per-arm variant refinement of
  the referent's pending set), `reinstate()` (D149 `&mut` call arguments, writes through returned borrows,
  `obligation_prefix()` truncates at a returned-origin marker). Place reads consume the already computed
  `accessed` paths (re-evaluating after `prune` lost the reference: E0902 "reference liveness"); `move *p` /
  `move p.f` consume via `consume_next`.
- Tests: `test_results_through_owners` (9 programs x Debug / Release under `--trace-resources` + 3 accepts),
  `test_results_through_references` (10 x Debug / Release + 3 accepts), `test_result_indirection_rejections`
  (19, exact code; E0902 cases also pin the new message) replace `test_result_aggregate_indirection_rejections`;
  `test_result_aggregate_modules` now pins E0301 for `own d::Holder`. RED on old: all 45 cases (old: E0902 "result
  handling through references is not implemented"; the 3 E0902 cases by message).
- Model: type `res` (pending flag), `handle` / `discard` / `fill` / `set_res`, 'unhandled' rejects at scope
  exit and overwrite; seeds R1-R15 as Crux text, RECORDED: agree on 13 (accept 6, E0301 7), R13 / R14 imprecise
  (two referents, E0902; R14 = `match *q`). The harness counts E0301 as a reject. Generator unchanged: fast 110 / 187 /
  imprecise 3 / over 0; slow 7931 / 11970 / imprecise 51 / over-strict 48 / unsound 0 (= a6).
- Over-strict, recorded: `&mut self` methods reinstate the receiver's results (D149); a match through a
  reference parameter does not discharge the caller's value.

### a8 (branch `r4a-8-phase-end`; D151-D152; 0.3.17)
- a7 nits: one `unidentified_referent` constant for the two E0902 sites; `test_result_indirection_rejections`
  pins reads through returned borrows (`match *pick(&r)`, `let s = *pick(&r)`, `match *getr(&b)`): E0301, the
  owner keeps the obligation (over-strict like a reference parameter); accepted once the owner handles it.
- Security review `docs/audits/2026-11-20-r4a-borrow-security.md` (10 rows). Finding fixed: partial-move
  bookkeeping scanned every moved field per access / assignment off the meter (2000 fields ~10 s Debug, 4000
  51 s; units linear). Now binary-search lookups, range erase, shifted entries charged (reverse-order 4000 ->
  E0002 in ~1 s), equal-list joins in place: 4000 fields 0.75 s. Tests `test_partial_move_bookkeeping_bounded`
  (RED on old: invoke timeout), probe `partialmoves` (fast 200, slow 1000, units; G3 on the stale a7 binary
  timed out at 4000 = RED), `test_borrow_stage_at_depth_limits` (limit 680 levels at 256 MiB, 19 at 8 MiB).
- borrow-model slow (new binary): agree 7931 / 11970, imprecise 51, over-strict 48, unsound 0 (= a7). G5 vs the
  a7 compiler (2297 frozen suite fixtures): 2772 IR files identical, 0 differ. libFuzzer borrow (D151): 600000
  runs, 0 findings, cov 22727 -> 23372, corpus 1224 -> 3362, 36 min WSL (~280 exec/s, 16 KiB max_len).
- G4 (Linux Release): the slow `partialmoves` CPU ratio failed at 6.4 > 6 because whole-compile CPU is
  resolve_and_typecheck, quadratic in struct width (43 -> 419 -> 4981 ms at 1000 / 4000 / 16000 fields;
  reference_loans 13.5 -> 63.5 -> 299 ms, linear). The probe drops the CPU ratio, as widematch; units and
  `test_partial_move_bookkeeping_bounded` gate the scans. Checker quadratic -> hardening debt.
- G10 (TSan): `seqloops` CPU ratio 8.0 > 6 (units 4.0; alone 3.9) and earlier the 10 s loan-chain bound at
  10.1 s: TSan CPU skew, not engine growth -> D152 (TSan-only CPU factor 3, units gate the scaling).
  G10 alone on head 43eced4 (D132, quiet host): run 1 45/46, `conformance` `test_large_aggregate_values` died with
  a TSan stack-overflow on the frontend thread (`main.cpp:515`, null-module pc; passes alone twice in the same
  build, 72 s / 85 s, so a load-dependent flake in a test D152 did not touch); run 2 PASS 46/46 (1165 s). The D152
  tests (seqloops, loan-chain bounds) passed in both runs. Unexplained TSan stack-overflow -> hardening debt.
- Debt collected: ROADMAP R4 "Hardening debt (R4a phase end)"; manual sign-off: ROADMAP "R4a sign-off".

### c1 (branch `r4c-1-parse`; D559, D560)
- Parser: `generic_params()` after the name of fn / struct / enum / `type` alias; `type_arguments()` after a type
  path (not `Result` / `Slice` / `SliceMut`, which keep their fixed forms), after `new Path`, and after an
  expression name when `type_arguments_follow()` (D560 scan) says so. `>>` splits through `close_angle`.
- AST: `GenericParam { name, span, bounds, const_type }` on `Function` / `Structure` / `Enumeration` /
  `TypeAlias` `generics`; `TypeArgument { type | value, span }` lists on `Type::args` / `Expr::type_args`.
- Checker: E0901 "parsed but not checked yet" at the first generic parameter (declaration registered, then
  poisoned, so uses stay quiet), at the first type argument (`resolve_type_shape`), at an expression with type
  arguments (`validate_qualification`, also run on `new` targets). Never a crash; the borrow seed K7 stays E0901.
- Formatter: no formatter code; `AngleOpen` / `AngleClose` marks give `insert<K: Hash + Eq, V>(..)`,
  `size_of<i32>()`, `Pair<u8, i32> { .. }`. Golden `tests/formatter/generics.*.cx` (idempotent via `stable`).
- Interface generic params: not in c1 (an `interface` declaration itself is still parse-time E0901 until c2,
  which designs the interface AST); debt line. Grammars / editors: lane C follow-up (debt line).
- Also in this branch: checker diagnostics show `StringView`, not `std.string.StringView` (`display()` ->
  `display_type`, r2-5 review carry). sp6k Linux G4 `test_char_cast_ir` failure was already fixed on main by
  4d2d544 (IR regex accepts function attributes) and the perf-gate Linux counters by the sp6k re-record. G4 on
  main 7fded95 still failed conformance + ir-sink-equivalence: `test_type_aliases` timeout (59ace31 made
  `stores_borrow` O(depth^2) per call -> 4000-deep alias 180 s Linux / 240 s Windows; one walk -> 2 s) and
  `test_unsupported_and_cli` listing `unsafe {}` / string literals, now implemented. Both fixed here.
### c2 slice 1 (branch `r4c-c2`; D564-D567)
- Parser: `[pub] interface I { fn m(..): R; type Name; }` (shared `signature()` helper), `impl I for T { type N = X; [pub] fn m(..) {..} }`;
  impl methods become `T.m` functions, `Self` / `Self.Name` in their signatures replaced by the target / its associated type.
- Checker: declare pass registers interfaces (dup members E0101), impl methods after inherent ones (clash E0706);
  `check_implementations` after a unit's signatures: interface lookup (local or `alias::I`, private E0111), coherence E0705,
  E0708 per (interface, target), associated types (missing E0702, extra E0703), methods (missing E0702, extra / mismatch
  E0703 after Self substitution, explicit `from` position, unsafe), public interface + type -> `pub` methods (E0707).
- Slice 2 (next): impl of a local interface for a foreign type (E0901 now; needs impl lookup in `find_method` from the
  interface module), `crux-deep-3` bump, impls for enums / primitives, `Self` in impl bodies, interface generics, requirement
  types validated without an impl, implicit `from` compare, `syntax_adjustment_cases.json` fixtures to `impl` form + E07xx
  (D390/D391; only the legacy-impl case renamed to `legacy_conformance_list_rejected` here), parser placeholders for interface /
  impl recovery, formatter golden, grammars (lane C).

### c2 slice 2 (branch `r4c-c2b`; D569)
- Slice 1 nit: alias vs qualified-path impl targets get distinct E0111 messages (`self path` case proves its branch).
- Foreign target: the signature pass resolves each impl target first (`Implementation::resolved_target`, reused by
  `check_implementations`); `implementation_structure` maps an impl method to its struct and, for a foreign struct (written
  as a module path), registers it in `Structure::interface_methods` (clash with an inherent method, field or other impl =
  E0101, D566). `find_method` falls back to that map: private = E0111, caller not importing the impl's module = E0102 (D569).
  Third-module impls stay E0111. Deep-hash prefix `crux-deep-3`.
- `Self` in impl bodies: the parser holds the impl target + associated types while a method body parses; `Self` as an
  expression name (literal, `Self.f()`) and `Self` / `Self.Name` as a type are substituted there.
- Slice 3 (next): impls for enums / primitives, interface generics, requirement types validated without an impl, implicit
  `from` compare, `syntax_adjustment_cases.json` fixtures to `impl` form + E07xx (D390/D391), parser placeholders for
  interface / impl recovery, formatter golden; lane C: grammars, manual rows E0411-E0418 (then lane B swaps codes).

### c2 slice 3 (branch `r4c-c2c`)
- Review carry: `names_struct` makes a foreign impl target the struct's own `module::Struct` path; a local alias
  (`type Al = q::Sq`) or a qualified one (`q::Al`) = E0111 "through an alias" in `check_implementations`, and
  `implementation_structure` poisons quietly (no `interface_methods` entry). SelfScope resets `self_types` too.
- Requirement types resolve in the signature pass for every interface (`requirement_type`): non-Self parts via
  `resolve_type` (unknown = E0100), `Self.Name` must name an interface associated type (E0102), arrays of Self E0901.
- Returned-borrow source compare: both sides use explicit `from` or the implicit rule (receiver, else first
  borrowed input) on written types, so impl `from self` matches an implicit requirement.
- Formatter golden `tests/formatter/interfaces.*.cx` (no formatter change needed: SyntaxLayout members).
- Slice 4 (next): impls for enums / primitives (needs `find_method` / method registration for non-struct types;
  spec 11 operator impls on `f32`), interface generics (`interface I<T>`, impl side only; lane A owns generic
  calls), `syntax_adjustment_cases.json` fixtures to `impl` form + E07xx swap (waits lane C manual rows
  E0411-E0418, D568), parser placeholders for interface / impl recovery.
### c2 slice 4 (branch `r4c-c2d`; D570-D571)
- Review carry: `requirement_parts` caches each non-Self requirement part's resolution (signature pass), so
  `requirement_matches` never resolves / reports twice (fallback only for an editor root recheck).
- Enum + primitive impls (D570): `impl_target` (enum or scalar), `implementation_other` sets `method_type` (one
  name per type per module, E0101), `impl_method` scans impl fns of this module + the enum's module + imports.
  Coherence: primitive = interface's module only (or a type arg's module, D571); alias target E0111.
- Generic interfaces impl side (D571): declare pass checks params; `Conformance::arguments` substitutes; arg
  count E0102; `declared` key = interface instance; interface text carries `<T,..>`.
- Parser: `recover_member` resyncs inside interface / impl blocks; placeholder methods / interfaces / impls.
- Tests: `test_interface_impl_enum_primitive`, `test_interface_generic_impl`, `test_syntax_recovery_interface_impl`,
  report-once case in `test_interface_impl_rules`.
- Leftovers (c2): `syntax_adjustment_cases.json` fixtures to `impl` form + E07xx swap (waits lane C rows
  E0411-E0418, D568); two instances of one generic interface on a type sharing a method name (operator dispatch
  by argument type, `impl Mul<f32> for V` + `impl Mul<V> for V`) = E0101 today; bounds / const params on interface
  params; `T.Name` / `Self.Name` of generic-interface params; static `i32.make()` call syntax on primitives
  untested; std ops interfaces (`std_ops.cx`) generic form waits lane A c3 slice 2.
### c2 slice 5 (branch `r4c-c2e`; D593-D594)
- H2.1a parser carries: `*=` after a type splits (`split_first`, shared with `>>`), `CastTypeScope` RAII for
  `in_cast_type` (cleared inside parenthesized types, so `x as (u8*)` hits the checker refusal).
- Codes: parser E0411; checker `check_implementations` E0412 / E0413 / E0415 / E0417 / E0418, `impl_method` +
  declare-pass clash E0416, `generic_call` unmet() E0414 (Copy E0102, D593); interface as type E0901 (D594).
  Manual ch. 13 fences + index rows flipped, `diagnostic_index.inc` regenerated.
- Seed fixtures in `impl` form, 11 M4 cases advertised in `crux capabilities`; test checks M1/M2/M4 minus
  `pending_step`.
- Review nits: `declared` key compares resolved type args structurally; an impl member failing before its name
  sets `Implementation::unnamed_failure` (no missing-requirement cascade).
- Leftovers: operator dispatch by argument type (`impl Mul<f32> for V` + `impl Mul<V> for V` = E0416 today);
  spec §11 table still E070x (debt); capabilities "interfaces" unsupported entry (debt).
### c3 (branch `r4c-c3`; D454-D457)
- Slice 1 done: free generic fns check once (D115). `declare_generics` (declare pass) gives each parameter its
  opaque `Type::Parameter` (D454); `resolve_bounds` (signature pass) binds bounds to interfaces;
  `TypeParameters` RAII sets `Program::type_parameters` for the signature and for `Checker::body`, so the body
  and its borrow check run once at the definition. `find_method` on a parameter -> `bound_method` (D455).
  Calls E0901 (D456); `codegen::partition` skips generic fns. Leaf handling for the new form: `Type::copyable`,
  `operator==`, `type_facts`, `result_positions`, `layout_step`, `display_type`.
- Tests: `test_generic_fn_checked_once` (accept + build/run with an uncalled generic, one rejection per rule:
  unbounded method, missing bound, unknown / duplicate bound, shared method name, duplicate param, builtin name,
  opaque arithmetic / mismatch, method arity, call, generic main, opaque use-after-move E0201, body error once).
  borrow-model K7 recorded E0901 -> E0205 (body checked; opaque `return a` needs `move`).
- Slice 2 done (branch `r4c-c3b`; D458-D461): `Checker::generic_call` binds each parameter (explicit args,
  expected type, arguments: `unify` / `substitute` over the Type tree, `&T` matches `&mut X`), checks bounds
  (`satisfies`: `Program::conformances` or the caller's own bound; `Copy` = copyable) and returns the
  substituted result; `hint` gives a generic call's result only when its outer shape is not a bare `T`.
  `validate_qualification` lets `f<T>()` through for a local generic fn. `Copy` / `Linear` markers in
  `resolve_bounds` (D458). Calls E0901 in builds only (D461). Fuzz-entry lookup skips generic fns.
- Tests: `test_generic_call_checked` (accepts: inferred from args / expected / explicit, `&T` from `&Sq`, a
  bound forwarded through a generic caller, `T: Copy` body copies, `T?` result; one rejection per rule:
  inference fail, wrong arity, unsatisfied interface / Copy bound, explicit arg mismatch, unforwarded bound,
  argument shape, explicit args on a non-generic fn, Copy + Linear; E0205 without Copy; per-leaf Copy;
  build = E0901 per call). `test_generic_fn_checked_once` body-error-once now sees only the one E0102.
- Slice 3 done (branch `r4c-c3c`; D468-D470): generic inherent methods (`declare_generics` no longer
  refuses `S.m`; `generic_call(.., instance)` checks the receiver as a receiver), explicit args on
  qualified / method paths (`validate_qualification` defers to the call's callee lookup; parser takes
  `<..>` after a dotted segment), `method_hint`, LSP hover + typeParameter tokens on parameter uses
  (`generic_uses`, src/lsp/features_navigation.cpp). First commits: debt BUG `first(&q, &r).v` (member
  hint over a parameter leaf -> no hint) and c4 slice 2 nits (recheck walks let annotations / cast
  targets; impl_method early E0901 for non-named; impl links keep a qualified target `sc$col.Color.m`,
  found by the new cross-module enum test). E04xx: lane B's c2e swapped the unmet bound to E0414; arity /
  inference stay E0102 (E0401 etc. not indexed).
- Tests: `test_generic_methods` (O0 + O2 exit 22, cross-module qualified + method explicit args exit 14,
  binding clash / E0414 / not generic / arity), `test_generic_member_on_call_result` (fails on old),
  `test_generic_instance_impl_bound` cross-module enum, `test_generics_parse_then_refused` now refuses an
  impl method with type params (D469), lsp `test_generic_parameter_uses_hover_and_tokens`.
- Left: `T.Name` associated types (c5), generic requirements / impl methods (D469, R4d), args on the type
  (`Pair<u8>.make()`, c5).
### c4 (branch `r4c-c4`; D462-D464)
- Slice 1 done: free generic fns with type params, called from non-generic code, build + run O0 / O2.
  Checker `generic_call` sets `Expr::instance_call` {generic, bound args} and, when concrete, the mangled
  `link_name` (`instance_link_name`, checker.cpp). `codegen::place_instances` (src/codegen/instances.cpp,
  called by `partition`) walks each CGU's bodies, clones + substitutes reached generics (worklist; nested
  calls re-mangled; bound `crux_bound$` calls -> concrete `crux_fn_<mod>$<S>.<m>`), appends them to the
  CGU (`Function::instance` -> `linkonce_odr hidden` + comdat / O2 `internal`), records `Cgu::providers`.
  Lowering: per-unit `@.source.<i>` + constants once per unit in a CGU. Counter `instances`.
- Tests: `test_generic_instances_lowered` (O0 + O2 exit 38, instances = 6, IR linkonce + comdat + `$g` hex,
  polymorphic recursion E0002 < 10 s, cleanup-type E0901), `test_generic_instance_cache` (dep generic body
  edit -> cgus (2, 0), exit 1 -> 2; RED with the fold removed: (1, 1), stale exit 1).
- Slice 2 (next): instances over cleanup types (drop / move facts per instance), CRUX_INTERNAL_RECHECK_INSTANCES
  (D115), `incremental_fuzz.py` generic edits 500 seq + Linux (G4) run, `expected.json` / perf_gate
  `instances` counter (0 on gen 10k), demangler / ABI doc for `$g`, bound methods on enums / primitives,
  debug-info DISubprogram names with type args. Then c3 slice 3 leftovers (generic methods, impl-method
  params, LSP on param uses, `T.Name`) after lane B's c2 slice 4.
- Slice 2 done (branch `r4c-c4b`; D465-D467): cleanup-type instances (E0901 lifted; test
  `test_generic_instances_cleanup` alloc / free order O0 + O2 + ASan run), recheck env (D466; tests
  `test_generic_instance_recheck` + ctest `generic-recheck`), enum / primitive bound calls
  (`test_generic_instance_impl_bound`), perf_gate `instances` (0 on gen 10k; main's G7 refused every build
  since slice 1 added the counter), `incremental_fuzz.py --generic` (gmix<T> overlay + `generic` op; Windows
  Debug run: see `tests/fuzz/incremental/2026-11-21-windows-generic.log`).
- Instance symbol ABI (`$g`): `<base link>$g<32 hex>`, hex = first 128 bits of BLAKE3 over
  `crux-instance-1\n<argc>;` + per arg `canonical_type_text` + `;` (form number, `N<len>:<name>` for named /
  parameter leaves, `A<len>:` for arrays, then element, then error). One-way: a demangler needs a side table
  (instance link -> generic + arg spellings), e.g. emitted beside the PDB / DWARF; none yet (debt). Version
  tag `crux-instance-1` bumps when the encoding changes (old caches then miss, never collide).
- Slice 3 (next, carried): DISubprogram names with type args (`id<i32>`; debug info shows base name),
  demangle side table, Linux G4 run of the generic fuzz, 500-seq generic fuzz on Release.

### c5 (branch `r4c-c5`; D471-D473)
- Slice 1 done: generic structs / enums declare + check once (fields = `Type::Parameter`), each arg set
  = own instance (D471): `make_instance` / `instantiate_type` / `settle_pending_instances` /
  `substitute_instance_type` (src/checker.cpp), fields `Structure::instance_of` / `instance_args` /
  `written_fields` / `generic_unit` (src/crux.hpp). Layouts + traits fixpoint include instances; ones made
  after `traits_final` settle traits at once, their layout (shared `measure_layout`: by-value cycle E0102,
  limits E0002) + the storage checks of their field types wait until the outermost instance has all
  its fields (`Program::instance_nesting`, `unsettled_instances`, `deferred_storage`); a failure poisons
  the group (D201). Polymorphic recursion: instance names spend the type-name budget (E0002).
  Literals / variant paths take args or an expected instance (D472). Generic fns over instances go
  through parametric shapes (D473, codegen/instances.cpp substitute). `$g` ABI unchanged; provider fold +
  interface text carry the template (no crux-cgu bump). Navigation never makes an instance (a miss is
  blank, like an unresolved alias; slice 2 commit 1).
- Tests: `test_generic_types` (O0 + O2 exit 88; IR literal types for `Pair<u8, u64>`, nested
  `Pair<Opt<u8>, u32>`, `Opt<u8>`, clone GEP into `Pair<i32, u8>`), `test_generic_types_cleanup` (frees
  [4, 5, 3, 2, 1] O0 + O2), `test_generic_types_rejected` (E0102 arity / bare / field, E0205, E0204,
  E0901 bounds / const params / args on non-generic), `test_generic_type_cache` (dep template field order
  edit -> cgus (2, 0), exit 1 -> 2), `test_generic_types_first_made_in_body` (`own L<T>?` / tree enum first
  made in main, O0 + O2 exit 12), `test_generic_types_body_made_refusals` (by-value cycle E0102,
  polymorphic recursion E0002 doubling + linear, no E9000). layout_probe: 5 instance shapes vs clang on 6 targets. All
  `test_generic*` pass with `CRUX_INTERNAL_RECHECK_INSTANCES=1`; `incremental_fuzz.py --generic` 15 seq 0 fail.
  G8 finding `bugprone-empty-catch` in `recheck_instance_borrows` -> NOLINT with reason (Stop follows a
  recorded diagnostic, read right after).
- Slice 2 list (as planned): associated types `T.Name`, args on the type `Pair<u8>.make()` + methods /
  impls on generic types, generic aliases, bounds + const params on type params, destructors on
  generic structs, arg inference from literal field values (D472 alt).

### c5 slice 2 (branch `r4c-c5b`; D474-D475)
- Done: generic aliases (D474): `find_generic_alias` / `expand_generic_alias` (src/checker.cpp, via
  `instantiate_type`), template check in `finish_alias` with the params in scope, declare via
  `declare_type_generics`. Associated types (D475): `projection_type` / `projection_parts` /
  `project_associated` (src/checker.cpp, declared in src/crux.hpp), `Program::associated_types` filled by
  `check_implementations`, resolve in `resolve_type` (param scope), `bound_signature_type` `Self.Name`,
  generic-call `parameter_index` / `unify` / `substitute`, codegen clone `substitute`
  (src/codegen/instances.cpp), parser `type_parameter_names`. Commit 1 = slice 1 review nits (navigation
  never makes an instance).
- Tests: `test_generic_aliases` (O0 + O2 exit 88; E0102 arity / bare / per-use field, E0100, cycle
  E0102), `test_generic_alias_cache` (param swap -> main CGU rebuilt; RED with params dropped from
  interface text: main CGU reused, stale exit 300), `test_generic_associated_types` (O0 + O2 exit 42;
  E0100 unknown / unbounded, E0102 opaque in body / mapped per instance), `test_generic_associated_type_cache`
  (impl `type Item` u8 -> u16 rebuilds, overflow -> 300). RED for the impl-line text not separable: a pub
  interface on a pub type needs pub methods, whose signatures already spell the resolved types.
  No crux-cgu bump (key content, same shape).
- Slice 3 (next): args on the type `Pair<u8>.make()` + methods / impls on generic types (syntax open:
  default = the template's params in scope in `fn Pair.m(..)`, `Self` = `Pair<A, B>`; spec says nothing),
  alias literal / variant paths (`Twin<u8> { .. }` E0901 today), bounds + const params on type params,
  destructors on generic structs, arg inference from literal field values.

### c5 slice 3 (branch `r4c-c5c`; D476-D478)
- Done: methods on generic structs (D476): `adopt_owner_generics` / `replace_self` (src/checker.cpp,
  declare pass), receiver `method_type` = parametric shape, `find_method` looks up an instance's
  template methods, `generic_call` binds owner params from the receiver / on-type args,
  `validate_qualification` + `find_function` accept `m::Pair<..>.make()`. Clones + cache reuse the
  generic-fn path (D116 provider fold: method body edit rebuilds the dependent CGU). Alias literal /
  variant paths (D477): `template_path` + `enum_named` args. Bounds (D478): `resolve_bounds` over a
  generics vector, `check_instance_bounds` (called from `make_instance`, queued until
  `instance_bounds_ready`).
- Tests: `test_generic_type_methods` (O0 + O2 exit 111; E0102 type arity / uninferable / clash /
  own args / alias field, E0101 dup param; cross-module exit 18), `test_generic_type_bounds` (O0 + O2
  exit 25; E0414 / E0102 Copy before impls / param without bound / unknown interface),
  `test_generic_type_method_cache` (body edit -> cgus (2, 0), exit 1 -> 2). All `test_generic*` pass
  with `CRUX_INTERNAL_RECHECK_INSTANCES=1`; `incremental_fuzz.py --generic` 15 seq 0 fail. No crux-cgu
  bump (key shape unchanged).
- Slice 4 (next): `impl I for Pair` on generic types (target resolution, conformance per
  instance / template, codegen `concrete_method` instance link), destructors on generic structs,
  const params on types, arg inference from literal field values, `Self` in method bodies, alias
  method calls `Twin<u8>.make()`. (Slice 3 covered structs only; enums came in slice 4.)

### c5 slice 4 (branch `r4c-c5d`; D479)
- Done: review fix: methods on generic enums (`adopt_owner_generics` scans `module.enumerations`;
  declare pass accepts an enum owner; `enum_method` in find_method; `Opt<i32>.wrap()` through
  `owner_args` / `find_function`). Nit: bounds match in one `satisfies_interface`.
  `impl I for Holder` on generic types (D479): `implementation_target` (parametric shape),
  impl methods adopt owner generics (`replace_self` also rewrites the parser's written-target
  `Self`), `conformance_key` = template name (check_implementations, implementation_structure,
  satisfies_interface), codegen `template_method` links a bound call on an instance to the
  template method's instance. No new syntax (no spec note); no crux-cgu bump.
- Tests: `test_generic_enum_methods` (O0 + O2 exit 25, E0102 arity, cross-module exit 6; old
  code E0111), `test_generic_type_impls` (O0 + O2 exit 40; E0901 instance target, E0102 bare
  template type, E0412, E0414; impl body edit -> cgus (2, 0)). `test_generic*` plain +
  RECHECK_INSTANCES pass.
- Slice 5 (next, in order): destructors on generic structs / enums (drop glue per instance),
  `Self` in generic-struct method bodies + `Twin<u8>.make()` via alias, const params on types
  (`struct Buf<const N: usize>`; spec check first), arg inference from literal field values
  (`Pair { a: 1u8, b: 2u64 }`), impls for another module's generic type, associated types in
  generic impls.

### c5 slice 5 (branch `r4c-c5e`; D480)
- Done: slice 4 nits (comment placement; `Type::self_spelled` marks the parser's impl-method
  `Self` substitution, so only it becomes `Holder<T>` in `replace_self`; bare `Holder` -> E0102).
  Destructors on generic structs (D480): `adopt_owner_generics` takes the destructor's target as
  owner, the declare check accepts the parametric receiver, instance traits start from
  `traits.destructor` (`settle_traits`, set at make + in the traits fixpoint), lowering drop
  glue calls `instance_link_name(template dtor, instance_args)`, `place_instances` roots every
  concrete instance's destructor in every CGU (provider fold -> dtor body edit rebuilds the
  dependent CGU). No new syntax; no crux-cgu bump (key shape unchanged).
- Tests: `test_generic_type_destructors` (O0 + O2 drop trace: local, generic fn's moved param,
  field of another instance; E0102 instance receiver / Copy bound; dtor body edit -> cgus
  (2, 0)), `test_generic_type_impls` "bare target in impl" (E0102). `test_generic*` plain +
  RECHECK_INSTANCES pass.
- Verifier fix: dtor rooting runs to a fixpoint (instances made while instantiating generic fns /
  dtors, nested fields, enum payloads get their dtor instance); `test_generic_type_destructors_in_generic_bodies`.
- Slice 6 (next, in order): `Self` in generic-struct method bodies (literals, static calls) +
  `Twin<u8>.make()` via alias; literal arg inference (`Pair { a: 1u8, b: 2u64 }`, variant
  payloads `Opt.Some(3u8)`); const params on types (`struct Buf<const N: usize>`; spec check
  first); enum destructors; impls for another module's generic type; associated types in
  generic impls.

### c5 slice 6 (branch `r4c-c5f`; D481-D483)
- Done: bug `g(Holder<u8> { .. })` as a generic call's argument (E0102: the call's arg hint
  resolved the literal's bare name; now `literal_type`, bare template literal = no hint).
  Instance nesting limit (D481): `instance_nesting` / `Structure::instance_depth` /
  `Enumeration::instance_depth`, checked in `make_instance`. `Self` in generic method bodies
  (D482): `replace_self_in_body` / `replace_self_in_expr` from `adopt_owner_generics`.
  Alias static calls (D483): `alias_owner_call` (start of `validate_qualification`). No new
  syntax, no new E-codes, no crux-cgu bump.
- Tests: `test_generic_literal_call_argument` (O0 + O2 exit 42; old E0102),
  `test_generic_instance_depth_limit` (fn + dtor cases E0002 < 2 s CPU; old 4 s / 20 s),
  `test_generic_self_in_bodies` (O0 + O2 exit 14; E0102 alias arity, E0100 non-generic
  owner). `-k generic -k destructor` plain + RECHECK_INSTANCES pass; manual doctest.
- Slice 7 (next, in order): literal arg inference (`Pair { a: 1u8, b: 2u64 }`, variant
  payloads `Opt.Some(3u8)`); const params on types (`struct Buf<const N: usize>`, array
  field `T[N]`, layout + size_of per instance; spec check first); enum destructors; impls
  for another module's generic type; associated types in generic impls.

### c5 slice 7 (branch `r4c-c5g`; D484-D486)
- Done: slice 6 review bug `Self` in impl method bodies on a generic type (`Self.count()` in
  `impl Get for Holder` was the parser's bare target -> E0102 cannot infer T): the parser marks
  that substitution `Expr::self_spelled`, `replace_self_in_expr` rewrites it like `Self`; also
  walks `Expr::count` + `MatchArm::types` (nit). instance_nesting nit n/a (no tuple / fn type
  forms). Const params on types (D484): `declare_type_generics` accepts integer-typed const
  params on structs / enums, `const_type_argument` folds literal args (`fold_length_value`,
  range-checked) or takes an enclosing const param, instance args keep the value as a
  decimal-named Type (`const_argument`), `fold_length_value` reads `N` from
  `program.type_parameters` (template check: placeholder 1). Literal field inference (D485):
  `infer_literal` (Initializer + Variant cases, `bare_generic_variant` pre-pass) unifies the
  template's field types with hinted / checked values, `checked` args are coerced, not
  re-checked. Enum destructors (D486): `Enumeration::destructor` / `has_destructor`, declare
  accepts an enum target, traits start from it, enum drop glue calls it (or its instance)
  first, `place_instances` roots generic enum dtor instances, owned variant match E0206.
  No new syntax, no new E-codes, no crux-cgu bump.
- Tests: `test_generic_self_in_impl_bodies` (O0 + O2 exit 13; old E0102),
  `test_generic_type_const_params` (O0 + O2 exit 75: `T[N]`, nested, enum, size_of /
  offset_of; 8 rejections), `test_generic_literal_field_inference` (O0 + O2 exit 32; 4
  rejections), `test_enum_destructors` (O0 + O2 drop trace; E0206 owned match x2, E0102
  receiver / Copy; wildcard owned match drops whole). `test_generic_types_rejected` const row
  now a method on a const-generic type (E0901). `-k generic -k destructor -k const -k layout`
  plain + RECHECK_INSTANCES pass; manual doctest 125 pass.
- Left (c6 / HX): `N` as a value in bodies, methods / impls / destructors on const-generic
  types, const params on aliases / fns / interfaces, const arg = const item name or braced
  expr, const-arg inference from field values (`Buf { items: [1, 2] }`); impls for another
  module's generic type; associated types in generic impls; `memory::size_of` in a repeat
  count (E0901) so the `count` walk is untested.

### b2 (branch `r4b-b2-exprbody`)
- Done: `Parser::expression_body` (parser.cpp, next to `signature`) desugars `=> e;` into a
  Block holding `return e;`, or `e;` when the written result is plain `void` / `never` (a
  `fails` fn's result is a Result, so it returns). Block span starts at `=>`, so LSP code
  actions / hints that look before `body->span.start` land after the signature (hints already
  skip `=>`). `Function::expression_body` marks the form; the token formatter needs no change
  (keeps `=>`, idempotent). `=> {` -> E0003 "an expression body cannot be a block; use a block
  body without '=>'". Assignment is a statement, so `=> x = v;` is E0003 (spec: expression).
  Methods + receivers + destructors share the path. Tree-sitter: `expression_body` node in
  `function_declaration` body; TextMate unchanged (`=>` arrow operator). Manual 04 section
  "Expression bodies" (run exit 7). No new E-codes, no D-ids.
- Tests: `test_expression_bodies` (O0 exit 42: method, value, void call, fails `ok` + call,
  `never`; E0003 block + `return` statement; void discard accept; E0102 mismatch), formatter
  golden `expression_bodies`, tree-sitter corpus "Expression bodies". Old compiler: E0003 on
  every `=>` body.
- Left: closure `=>` bodies (closure stage 1); formatter line-width wrap of a long `=>` body
  (kept on one line as written).

### b3 (branch `r4b-b3-wraps`; D-C132, D-C133)
- Done: parser enum loop: `name wraps T` -> `Variant::wraps` + field `cause: T` (pub). Declare phase
  (`Phases::check_wrap_target` / `check_wraps`): E0305 non-nominal target (optional / ref / owner /
  pointer / array / Result), E0304 two variants wrap one type, E0304 type-parameter wrap not sole (D-C210,
  at the declaration). Instances copy the flag (`make_instance`). Checker `wrap_variant` (exact type match,
  then a one-step chain probe -> E0305). `try`: error != fn error -> `Expr::wrap` = variant index, else
  E0302. `return` / `=>` (`wrap_return`): a hinted `Result<T, E>` (name, call, method call; D-C211) with
  equal T and a wrapping variant becomes `return ok(try r);` (void T: block `try r; return ok();`), so the
  only lowering is `Backend::attempt`: tag store + `transfer` into payload field 0. Explicit `err(..)`
  never wraps (mismatch E0102). Interface text `name wraps{..}`, key `crux-deep-7` (was 6; doc's "-2" was stale).
- Editors: tree-sitter `enum_variant` `wraps` field + corpus, highlights (tree-sitter, Zed, pin bumped),
  TextMate `wraps` before a type name; fmt-cx enum layout. C++ token formatter unchanged (round trip ok).
- Traces: none yet (no error-return trace support in the compiler / runtime) -> debt row.
- Tests: `test_wraps_error_variants` (O0 + O2 exit 33: try, return call, return local, `=>`, void fn,
  `match .io { cause }`; generic sole wrap instance exit 42; rejections E0304 x2, E0305 x4 incl. chain,
  E0302 / E0102 no wrap, explicit err). Manual 09 "Wrapping errors" (run exit 7, E0304 block).
  `examples/results.cx` wraps. Old compiler: E0003 on `wraps`.

### c7 slice 1 (branch `r4c-c7-ops`; D728-D731)

- First commit = D-C216 migration (simplicity-review.md `## Implementation notes (SR-b)`): parser takes
  `linear` before a generic param name (`GenericParam::linear`), checker `resolve_bounds` sets `linear_bound`
  from it; `T: Linear` -> E0102 "write the prefix `<linear T>`" (D-C130, no alias); `<linear T: Copy>` /
  `<linear T: Plain>` -> E0102. Spec grammar `generic_param` gains `[ "linear" ] [ "ref" ]`; tests / manual ch 14 /
  LSP hover respelled. `<linear ref T>` (D-C131) not parsed until `<ref T>` exists.
- `stdlib/std/ops.cx` (module `std::ops`): Add Sub Mul Div Rem (`<Rhs = Self>`, `type Output`), Neg, BitAnd BitOr
  BitXor Shl Shr (`<Rhs = Self>`), BitNot, Eq (`eq(self: &Self, other: &Self): bool`). D121: `Copy` stays the
  compiler marker bound (no `Linear` interface). No `Order` / `Ordering` yet (slice 2).
- Defaults (D728): parser `generic_params` reads `= type` into `GenericParam::default_type`;
  `resolve_interface(.., self_type)` fills omitted trailing args (`Self` -> conformance target via a thunk at its 4
  callers; a concrete default resolves in the interface's unit).
- Dispatch (D729): `operator_call` in checker.cpp (before `hint`) runs from the Binary / Unary cases; rewrites the
  node to a MethodCall recorded in `operator_methods`, which the MethodCall path uses instead of `find_method`
  (so two qualified `mul`s never hit E0405); a reference parameter after the receiver (Eq's `other`) goes through
  `receiver()` (auto-borrow / temporary). Compound `a op= b` keeps the PlaceValue operand; lowering
  (`statements.cpp` Assign) sets `Backend::compound_place` = the target and lowers the call as the new value.
- Tests: `test_operator_interfaces_run` (O0 + O2: every operator incl. `Mul<i32>` + `Mul<V>` by Rhs type, `!=`,
  chains, `+=` / `*=`, bit ops on a u8 wrapper; trapping `Div` impl -> P0002 panic), `test_operator_interfaces_rejected`
  (`&&` / `+%` not overloadable, missing conformance, no Rhs match, `<` E0901, fn param default, compound on a
  noncopyable type). Fail-on-old: `std::ops` does not exist before this branch. `test_generic_call_checked` gains
  the `<linear T: Copy>` + old-`Linear` rows.
- Left (slice 2): `ops::Order` + std `Ordering` + `< <= > >=` dispatch (Q5 `compare(&x)` default) + floats never
  `Order` (bound check) + float / int `Eq` / `Add`.. for builtin types under bounds (D127 "float Eq": `T: ops::Eq`
  with f32 / i32 args, `satisfies_interface` for primitives); `f32 * Vec3` via a statement `f32 impl Mul<Vec3>`
  (statement methods are not in `conformance_methods`; left builtin operand stays built in today); operators on a
  type parameter with an ops bound inside generic bodies; `Index` / `IndexMut`; symbol imports of interfaces
  (D731); `hint` of a user-type Binary assumes Output = left type; operator methods' `fails` / `async` ban not
  enforced; manual chapter + grammars (lane C).
- Note (fix-distinct-eq): `operator_call` skips `distinct D: T` operands -> built-in `distinct_compare` keeps
  `==` / `!=` iff T has them, every other operator refused (D706); distinct never dispatches to std::ops.

### c7 slice 2 (branch `r4c-c7b-ops`; D732-D734)

- `stdlib/std/ops.cx`: `pub enum Ordering impl Eq { less, equal, greater }` + `fn Ordering.eq` and
  `is_lt` / `is_le` / `is_gt` / `is_ge` / `is_eq` (match bodies); `pub interface Order { fn compare(self: &Self,
  other: &Self): Ordering; }` (spec 11 table; Q5 = `compare(&x)`).
- Dispatch: `operator_call` table maps `< <= > >=` to (`Order`, `compare`); the node becomes the MethodCall
  `is_lt(compare(a, b))` (inner one recorded in `operator_methods`, outer resolved normally on Ordering).
  The old E0901 "waits for ops::Order" is gone; a user type without Order = E0102 "to implement ops::Order".
  Order without Eq = E0102 at the comparison (D732).
- Interface symbol imports (D733): `Unit::ImportedSymbol::Interface`, modules.cpp `symbol` finds
  `target.interfaces`; checker `imported_interface` resolves an unqualified name the module does not declare
  through the import (in `resolve_interface`, `written_interface` and bound resolution), `as` aliases work.
- Manual ch 16 `16-operators.md` (run doctests), error index E0102 row links it.
- Tests: `test_operator_order_run` (O0 + O2: all four, borrowed operands, `!=` on Ordering),
  `test_operator_interface_symbol_imports` (unqualified Add / Eq / `Mul as Times` in impl list, qualified method,
  `type`, bound; E0110 for a missing symbol), `test_operator_interfaces_rejected` gains "order" (E0102) +
  "order needs eq".
- Grammar `linear` prefix highlight: not trivial (tree-sitter `type_parameter` parses neither `linear` nor
  `= default`; needs `tree-sitter generate` + corpus + Zed re-pin) -> left for lane C.
- Left (slice 3): builtin conformances under bounds (`satisfies_interface` for primitives: ints Eq + Order +
  arith + bit, floats Eq + arith, never Order, D127) + operators on a type parameter in generic bodies (template
  rewrites to a bound MethodCall; `src/codegen/instances.cpp` clone at the `crux_bound$` branch turns a
  primitive receiver back into the built-in Binary / Unary, incl. `is_lt(compare)` -> `<` and `eq(&b)` deref);
  `f32 * V` via the statement `f32 impl Mul<V>;` (statement methods are not in `conformance_methods`).
  Slice 4: `Index` / `IndexMut` for `a[i]` (read, write, compound) on user types. Still open from slice 1:
  `hint` of a user-type Binary assumes Output = left type; operator methods' `fails` / `async` ban.

### c7 slice 3 (branch `r4c-c7c-ops`; D735)

- Builtin conformances (D735): checker `builtin_operator_conformance` (called first by
  `satisfies_interface`): ints Eq Order Add Sub Mul Div Rem BitAnd BitOr BitXor Shl Shr BitNot,
  Neg signed only; floats Eq Add Sub Mul Div Neg (no Order: spec 11 NaN; no Rem: no float `%`);
  bool Eq. `project_associated` maps a scalar's `T.Output` to the scalar.
- Bounds on defaulted generic interfaces: `resolve_bounds` accepts an interface whose params all
  have defaults (`T: ops::Add` = `Add<T>`; a bound string carries no args, so `T: Mul<f32>` stays
  E0901); `bound_method` substitutes the defaults into the requirement signature before
  `bound_signature_type` (`Rhs` -> `Self` -> T).
- Generic bodies: `operator_call` takes a `Type::Parameter` left operand; the candidate is
  `bound_method(T, method)` when `satisfies_interface(T, I)` (else E0102 "needs T to implement
  ops::X"; Order-needs-Eq check via the bounds too). The checker resolves the MethodCall to a Call
  node with link `crux_bound$..` + `bound_interface`.
- Instances (`src/codegen/instances.cpp` `clone`): a bound std.ops call (`std_ops_call`) with a
  scalar receiver -> `builtin_operator` Binary / Unary (borrowed `&a` / temporaries stripped by
  `operand_value`, `eq` -> `==` typed bool); `is_lt/le/gt/ge(compare(..))` -> `< <= > >=` (the
  inner compare is kept unresolved only under its ordering test, `ordering_compare`); a bare
  `compare` / other method on a scalar in an instance -> E0901. `clone` split into `clone_node` +
  `finish_clone` (old body after the args loop).
- Scalar left (`k * v`, `2.0 * v`): `operator_call` with a numeric / bool / char left and a user
  (non-distinct) right operand, non-comparison operator -> `statement_operator_methods` scans this
  module + imports for `fn f32.ops::Mul<V>.mul` members of statements whose written interface's
  last segment is the operator's interface; an untyped literal left matches any scalar of its kind
  and the receiver is checked with the method's scalar `self` type as expected type.
- fix-distinct-eq nit: Binary's distinct check strips references from the hint; `distinct_compare`
  dereferences a borrowed operand (`&D == &D`, `D == &D`).
- Tests: `test_operator_generic_bodies_run` (O0 + O2; every operator on ints, floats, bool, user V,
  borrowed operands, u8 / negative ordering), `test_operator_generic_bounds_rejected` (float Order,
  bool Add, u8 Neg, float Rem -> E0414; unbounded `==`, Order w/o Eq, scalar-left without statement
  -> E0102), `test_operator_scalar_left_run` (O0 + O2: typed + literal left), `test_distinct_types`
  row 6 (`&D == &D`; fails on old: "operator requires numeric operands"). Manual ch 16 "Generic
  code" + "A built-in type on the left" (run doctests).
- Left: slice 4 `Index` / `IndexMut`; `T: ops::Mul<f32>` (bound args); a bound `T: ops::Mul` met
  by any `Mul<X>` conformance of a user type (conformances keyed without args); `as` aliases in
  scalar-left statements; char Eq / Order under bounds; chains `a + b + c` on T (left `T.Output`
  has no bounds); explicit `a.compare(&b)` on a scalar instance (E0901).

### c7 slice 4 (branch `r4c-c7d-index`; D736)

- `stdlib/std/ops.cx`: `Index<Idx = usize>` / `IndexMut<Idx = usize>` (D736). The `usize` default makes
  `T: ops::Index` a valid bound (bound args are still E0901).
- Checker (`index_operator`, called first by the Index case): base hint (refs stripped) is a non-distinct
  user type or a type parameter -> the Index node itself becomes `Dereference(MethodCall index)` (same node, so
  `place_operands` marks stay valid), recorded in `operator_methods`; `index_places[node]` = the IndexMut
  function (or null). `index_method` picks among several `Index<X>` by the index hint (literal -> `usize`).
- `mutable_index(place)`: walks Member / built-in Index (non-reference base) to a recorded node and switches it
  in place: receiver Borrow `&` -> `&mut`, call text / link / bound_interface / borrow_source from index_mut,
  result `&mut`. Called where a mutable place is required: Assign (incl. compound), Borrow `&mut`, `&raw mut`,
  `receiver()` with `&mut self`. Base not mutable -> false -> the caller's E0104; no IndexMut -> E0104 naming it.
- `hint` of an Index on a user type = its Index Output (nested `g[i][j]` dispatches the outer one).
- Conformances: an unqualified `type T.Output` found on exactly std.ops Index + IndexMut of equal args fills
  both (partner entry), instead of E0416.
- `bound_method` copies the requirement's borrow source (or the borrowed receiver) so a generic `&t[i]` /
  `t[i] = v` has provenance (was E0902 "dereference provenance").
- Borrow model: nothing new; the returned reference borrows the receiver (borrow_source 0), so `let r = &a[0];
  a[1] = x;` is E0202, as is `&mut a[1]` or a read of `a[1]` while a `&mut a[0]` lives.
- Evaluation order (fix round 1): `a[i] = v` / `a[i] op= v` run `v` before the place, and an `index_mut`
  call runs its index before the `&mut a` receiver borrow, like Rust (a two-phase borrow in effect), so
  `b[0] = b[1]`, `b[0] += b[1]`, `b[b[0] as usize] = v` borrow-check (the place's `&mut` loan was held across
  the right side and the index). `mutable_index` sets `Expr::operands_first` on the call; the checker sets
  `Stmt::value_first` when the place projects from one (`through_index_mut`) and `operands_first` on the
  operator call of a user-type `op=`. The borrow engine (Assign, Call argument loop), the borrow CFG
  (liveness order) and lowering (`operands()` evaluates arguments 1.. then 0; a value-first Assign takes the
  place address after the right side, lazily via `compound_late` for a user-type `op=`) all follow it; the
  generic instantiator copies both flags. Other calls keep left-to-right argument order.
- `index_method`: a negated integer literal (`ring[-1]`) counts as a literal and picks the signed `Idx`
  (`isize` first, else the first signed one).
- Tests: `test_operator_index_operands_run` (O0 + O2: the three read-`a` forms, nested, user-type `+=`,
  generic, negative literal, right-then-index side-effect order), plus an E0202 row for an earlier live
  borrow. `test_operator_index_run` (O0 + O2: read, write, `+=`, `*=`, `&mut a[i]`, `a[i].y = v`, nested
  `g[i][j]`, through `&mut`, generic read + write, `Index<i32>` beside `Index<usize>`, array unchanged),
  `test_operator_index_cross_module` (O0 + O2, `as` alias, symbol-imported interfaces),
  `test_operator_index_rejected` (3 x E0202, E0104 x 3 incl. no IndexMut, E0102 no Index, bad index type).
  Manual ch 16 "Indexing: `a[i]`" (run + E0202 doctests), ch 13 E0104 / E0202 rows link ch 16.
- Left: builtin arrays / slices do not meet `T: ops::Index` bounds; a call result base (`make()[0] = v` on a
  temporary) untested; `hint` of a generic call returning `&T.Output` stays unprojected (`*get(&b, 1) != 10`
  -> E0102; bind with a type first); IndexMut Output check skipped for type parameters.

### c7 slice 5 (branch `r4c-c7e-ops`; D737-D738)

- Bound args (D737): parser `generic_params` reads `<..>` after a bound path into
  `GenericParam::bound_args`; `resolve_bounds` resolves them into `interface_args` (parallel to
  `interfaces`; arg count E0102, an arg naming a parameter E0901). `satisfies_bound` (checker.cpp, next to
  `satisfies_interface`) matches the full args text (`bound_arguments_text`, crux.hpp: written args, then
  defaults with `Self` = the type) against `Program::conformance_homes`; generic-instance targets keep the
  old args-free check. Both bound checks (generic call, `check_instance_bounds`) use it; E0414 prints
  `Mul<f32>`.
- `bound_method` substitutes written args into the requirement signature (`rhs: Rhs` -> f32);
  `Function::bound_arguments` / `Expr::bound_arguments` carry them to the instance, where
  `concrete_method` (instances.cpp) looks the conformance method up by its args text (reaches a qualified
  `fn V.ops::Mul<f32>.mul`, also for an args-free `T: ops::Mul` met by `Mul<V>`).
- Associated types: both conformance checks also key `Program::associated_types` by `target|args`
  (root-pruned like the plain key); `project_associated` tries that first, so `T.Output` of `T: ops::Mul<f32>`
  is `Mul<f32>.Output` beside a `Mul<V>`.
- Hint (D738): `operator_hint` (beside `hint`) = the chosen method's result for Binary / Unary on a user
  type (same candidate choice as `operator_call`, no diagnostics) and for a scalar left with a statement
  method; Binary checks an unhinted operand beside an untyped literal first (`checked[]`), only when it
  holds no untyped literal or is a call of a generic fn with a projection result (`checkable_first`), so
  `1 + 2 == 3.0` and `id(2) == 2.0` keep the literal fallback.
- `fails` ban: `operator_method_fails` before `signature_matches` at the statement + list conformance checks.
- Tests: `test_operator_bound_args_run` (O0 + O2: `Mul<f32>` with V + f32, `Mul` default, Output = W hint,
  Neg Output, `sum(f, f) != 4.0` both sides), `test_operator_bound_args_rejected` (E0414 x 3, E0102 count,
  E0901 parameter arg, E0413 fails). Manual ch 16 "Generic code" (run doctest), ch 13 E0413 / E0414 rows.
- Left (c7 open, needs a design call): chains `a + b + c` on T (needs `Output = T` constraints, spec 11
  says no bounds on associated types initially; decided D740, done c7f); bound args naming type
  parameters; debt rows below.

### c8 (branch `r4c-c8-end`; D739; 0.3.23)

- Phase end, FAST MODE: gates G1 G8 G2 G7 G3 on the tip; G4 / G10 / G5 / G6 / fuzz replay / libFuzzer runs and
  the full G9 D43 rows -> ROADMAP "Hardening debt (R4c phase end)" (HX). Security review: not needed (R4c adds
  no net protocol, persistence / file format or untrusted-input parser; generics are compile-time only).
- G9 generics shape (D739): `gen_project.py --generics` adds per module `Cell{k}<T>` + `pack{k}` / `pick{k}`
  used at u64 and u32 (own module + owned children: cross-module instances); `--generics mono` = the same
  code hand-monomorphized. `scripts/bench_generics.py` (Release, 5 pairs); numbers `docs/PERFORMANCE.md`
  "R4c phase end". Test `test_gen_project.py` `test_generics_trees`.
- Recheck-instances (D115): full Win Debug ctest with `CRUX_INTERNAL_RECHECK_INSTANCES=1` (`-j 6`): 124 / 125,
  0 E9000 (ICE count 0); the one fail = `borrow-scaling` CPU cap under the parallel load (10.89 > 10 s,
  timing only; passes in G3). Linux recheck not run (HX).
- Friction review: `docs/friction-log.md` "Reviews / R4c phase end" (no R4c entries; 2 partly fixed, 1 open
  R4c-shaped, rest other phases).

### c7f (branch `r4c-c7f`; D740)

- `output_is_self(interface)` (checker.cpp, beside `builtin_operator_conformance`): std.ops, has `type
  Output`, not Index / IndexMut. `resolve_type` maps a written `T.Output` to T when a bound of T is one;
  `bound_signature_type` takes the bound interface and maps `Self.Output` to the parameter, so the
  synthesized bound method returns T (chains: the left operand of the next operator is T again).
- E0420 (`check_output_is_self`, after each E0414 check in the generic call check and
  `check_instance_bounds`): projects the concrete argument's Output for that one bound
  (`project_associated` on a one-interface copy of the GenericParam) and fails when it is not the
  argument. A builtin scalar's Output is itself; a statement conformance's is its own.
- `checkable_first` (D738) also accepts a generic fn whose result is a parameter with such a bound
  (was: a projection result), so `scale(v, 3.0).x != 6.0` keeps typing the literal.
- Tests: `test_operator_chains_on_t_run` (O0 + O2 + recheck-instances build: `a + b + c`, `let s: T = a +
  b; s + a + b`, `-a * b`, `v * 2.0 * 3.0`, `((a ^ b) << b) + a`; V, N structs, i32, f32, u32),
  `test_operator_chains_on_t_rejected` (E0420 x 3: call, generic struct, scalar statement; W Output fine
  outside generics). `test_operator_bound_args_run` / `test_operator_scalar_statement_under_bound_args`
  moved to Output = Self (their W / V Outputs are E0420 now). Fails on old: "expected T, found T.Output".
  Manual ch 16 "Chains on `T`" (run + E0420 doctests), ch 13 E0420 row.
- Left: a `distinct` type never meets ops bounds (D706) so it is no implementor; `T: ops::Add +
  ops::Index` makes a written `T.Output` T (Index's Output shadowed); see hardening-debt.md c7f rows.

### d1 (branch `r4d-d1`; D741, user D946)

- Type: `Type::Interface` leaf (name `module.I`) only behind `&` / `&mut`; `Type::interface_reference()`.
  `resolve_type_shape` turns `&I` into it (`reference_interface`: non-generic, visible interface; `&I<A>`
  E0901). Layout {16, 8}; owned `I` stays E0901 (message points at `&I` / bounds).
- Coercion (`coerce` -> `interface_coercion`): `&T` -> `&I`, `&mut T` -> `&mut I` / `&I` for a named
  non-instance T that satisfies I. Result = a Cast (`dyn_interface`, `link_name` = vtable symbol,
  `field_names` = slot link names, "" = null). The borrow engine passes the Cast through, so `&I` borrows
  like `&T` (E0202 when the source is mutated while it is live).
- Calls: `any_method` -> `dyn_method` for an `&I` receiver (hint + check share one synthetic Function per
  (I, slot, receiver)); E0421 / E0102 per D741; `bound_requirements` links hover / go-to to the requirement.
- **Vtable layout (R5.3b AllocRef relies on it):** `&I` = SSA `{ ptr data, ptr vtable }`, data first. The
  vtable = constant `[N x ptr]`, N = number of requirements, slot i = requirement i in declaration order
  (fn pointer to T's method; null for a D741 non-callable slot). No size / align / drop slots yet (an owned
  `Box<I>` would append them after the requirements). Symbol `crux_vt$<T conformance key>$<module>.<I>`; O0:
  `linkonce_odr hidden constant` in its own comdat, emitted in each CGU that coerces (the linker keeps one);
  O2 whole-program: `internal`. Slot fns are `hidden` (Partition.exported adds every conformance method).
- Dynamic call (`Backend::dynamic_call`): extract data + vtable, load slot `dyn_slot`, `call_indirect` with
  the signature built from the call's own argument types (receiver -> thin `ptr`; same ABI as T's method
  since `&T` is one pointer). Sinks: `call_indirect`, `vtable` (TextSink + LlvmSink); debug type
  `{data, vtable}` (`crux.dyn.ptr`).
- Tests: `test_interface_reference_dispatch_runs` (4 implementors: list, large struct, i32 statement; one
  `&Shape` fn + reassigned local; `&mut Shape` mutation; size 16; O0 + O2 + recheck-instances),
  `test_interface_reference_rules` (E0421 x 3, E0102 x 5), `..._borrows_like_a_reference` (E0202),
  `..._vtable_dedupes_across_modules` (two modules coerce `&geo::Sq`; 2 CGUs hold the comdat copy; runs O0 +
  O2), test_lsp `test_hover_shows_interface_references`, capabilities `interface_references`. Manual ch 4
  "Interface references" (run doctest), ch 13 E0421. Old code: E0901 "used as a type (dynamic dispatch)".
- Gaps: arrays of `&I` (E0901 arrays of borrowed elements) so no heterogeneous array test; generic
  requirements are E0901 at the interface, so the "is generic" E0421 rule has no test; see hardening-debt d1.

### d1b (branch `r4d-d1b`; D828)

- Checker (`interface_coercion`): a source mentioning a type parameter (`&T`, `&Box2<T>`) is checked
  against the bound (`satisfies_interface`) and becomes the Cast with an empty `link_name` and
  `field_names` "?" (to resolve) / "" (non-callable, D741). A concrete generic instance: each slot =
  the template's conformance method as an `InstanceCall` with the instance's args
  (`Expr::dyn_slot_calls`, index-aligned; link = `instance_link_name`), vtable named by the instance type.
- Instances (`Instantiator::dyn_vtable`, codegen/instances.cpp): a cloned open Cast resolves per
  substituted type (`template_method`, else `concrete_method`, the bound-call rules); every slot
  instance is a pending request of the instance (placed with it); `own_roots` roots slot instances of
  non-generic fns. So instance vtables are linkonce_odr comdat per CGU like d1 (slot fns = the CGU's
  own instance copies).
- Vtable layout (D828): `[N + 3 x ptr]` = requirements, drop glue (null = no cleanup), size, align
  (`inttoptr` words; `Backend::interface_reference`, `TextSink` / `LlvmSink::vtable`). d1 dedupe test now
  expects `[4 x ptr]` (layout change, not a regression).
- Tests: `test_interface_reference_from_type_params_and_instances_runs` (bounded T, `&Box2<u8>`,
  `&Box2<T>` in a generic fn, `&Failing<Heap>` as `&Allocator` failing request 2; O0 + O2 +
  recheck-instances), `..._vtable_release_slots` (drop / size / align IR text; Heap 0 / 1, null drop),
  `..._instance_vtable_dedupes_across_modules` (2 CGUs hold `crux_vt$geo.Cell<u8>$geo.Shape`; runs).
- Slice 2 (branch `r5-3b-allocref`): the drop slot is called from library code, no compiler change: an erased
  owner does `memory::transmute<Raw>(&I)` (`Raw { data: u8*, table: const usize* }`), reads word N (N =
  requirement count) and, when non-zero, `transmute<fn(u8*)>(glue)(data)`; the owner then forgets the value.
  Drop glue = `void crux_drop$T(ptr)`, the same native signature as a Crux `fn(u8*)`. Test
  `test_interface_reference_drop_slot_runs_dtor_once` (trace: one `Noisy` drop, its `own` box freed once; O0 +
  O2). User: R5.3b `AllocRef` drop (r5-alloc-collections.md `### R5.3b`). A safe std helper over raw parts =
  debt row (only AllocRef needs it today).

#### R4c carry (open items, one line each; source in brackets)
- Decided D740 [user 2026-11-22], done c7f: a bare operator bound implies `Output = T` (chains on T);
  Output != Self -> E0420 at the instance. `Output = X` bound syntax maybe later. [c7 slice 5 Left]
- Bound args naming a type parameter (`T: ops::Mul<T>`, `U: Mul<T>`) E0901; generic-instance targets keep the
  args-free bound check. [c7 slice 5]
- Builtin arrays / slices do not meet `T: ops::Index`; IndexMut Output check skipped for type parameters;
  `hint` of a generic call returning `&T.Output` unprojected (bind with a typed `let`). [c7 slice 4]
- `as` aliases in scalar-left statements; char Eq / Order under bounds; explicit `a.compare(&b)` on a scalar
  instance E0901. [c7 slice 3]
- Const generics: `N` as a value in bodies; methods / impls / destructors on const-generic types; const params
  on aliases / fns / interfaces; const arg = const item name or braced `{ expr }`; const-arg inference from
  field values; `memory::size_of` in a repeat count. [c5 slice 7 Left = c6 rest]
- Impls for another module's generic type; associated types in generic impls. [c5 slice 7 Left]
- Generic requirements / impl methods (D469 -> R4d). [c3 Left]
- Bounds / const params on interface params; `T.Name` / `Self.Name` of generic-interface params; static
  `i32.make()` on primitives untested. [c2 Leftovers]
- Unknown type with explicit args (`Store<Node>.new()`) reports E0901 before E0100 (checker.cpp:3919). [friction
  GE.0 scene_graph]
- E0102 stands in for E0401 (arity / inference) and E0704 (unmet bound). [debt c3 slice 2]
- c4 slice 3: DISubprogram names with type args, `$g` demangle side table, Linux G4 generic fuzz, 500-seq
  generic fuzz on Release. [c4 Notes]
- Lane C: tree-sitter `<linear T>` / `<Rhs = Self>` / bound args + Zed re-pin; LSP on interface symbol
  imports. [debt c7 slice 2]
- Recheck-instances + G9 generics shape on Linux; full G9 D43 rows vs the R4a-end cache (D739). [c8]
- `docs/hardening-debt.md`: 83 open `generics` / `interfaces` / `operators` rows (+ c7 `tests` / `lsp` /
  `editors` rows :1039-:1041) -> HX1. [debt]

### d2 slice 1 (branch `r4d-d2`; D742)

- Type: `Type::FnPointer`, `params` = parameter types, `element` = result (`void` when unwritten), `name` =
  `fn(A,B):R` (equality by name, not interned). Copy, no borrow / result / interior / cleanup, never Plain or
  C-compatible. Parser `type_atom` `fn(..)[: R]`; the `<..>` scan accepts `fn(` and `): R` (`size_of<fn(i32):
  i32>()`). `resolve_type_shape` resolves the parts; E0901 for generic params and borrow results.
- Values: a non-local name naming a non-generic fn (`named_function_value`) becomes a Name with `dyn_slot =
  Expr::fn_pointer_slot`, `link_name` = the fn, type `function_pointer_of(f)`; borrow engine sees a global read.
- Calls: `fn_pointer_call` (local `f(x)`; parser Call with empty text + args[0] = callee for `(e)(x)` /
  `a[i](x)`): args checked with `consume_view` against the params, `dyn_slot = fn_pointer_slot`.
- **IR representation (R6a.7 builds `extern "C" fn` types on it):** a fn pointer = one LLVM `ptr` (opaque, size
  8 / align 8, layout_step + lowering::ir), the value `ptr @<link_name>` (`Sink::function_address`, both sinks).
  A call = `call_indirect` (`Backend::pointer_call`) with the signature `Backend::signature` builds from the
  call's own argument / result types, i.e. the native Crux ABI of a same-typed named fn (sret, Direct leaves,
  Indirect copies) and the target's default calling convention (no `cc` attribute; Crux fns are C-convention
  in LLVM today). R6a.7: add a `c_abi` flag (or a separate form) on FnPointer that selects the C signature
  lowering (abi.cpp C path) for the indirect call; the value / layout stay the same `ptr`.
- Tests: `test_function_pointers_run` (param, reassigned local, Copy, struct field `(op.f)(..)`, array
  `t[i](..)`, sret result, `&Big` / `&mut i32` params, void result, generic fn taking a pointer, size 8; O0 + O2
  + recheck-instances), `test_function_pointer_rules` (E0102 x 5, E0901 x 3). Old code: E0901 "function types
  are not implemented" / "indirect function calls are not implemented".
- Left (slice 2): fn literals `fn(..): R { }` / `=> e` + capture reject (d3 pointer), tree-sitter / Zed grammar +
  re-pin, LSP hover test, manual closures section + ch13 codes; debt rows hardening-debt.md "R4d d2 s1".

### d2 slice 2 (branch `r4d-d2`; D743)

- Review fixes first: `function_pointer_of` refuses a `c_abi` fn (E0901 -> R6a.7 `extern C fn(T): R`): the
  indirect call lowers with the native signature, so an `export C fn` behind a `fn(A): R` was an ABI mismatch.
  D743 suffix rule: parser `type_atom` `fn(..)` with no `:` result + `[` / `?` / `*` -> E0003 (layout.cx mirrors).
- Literals: parser `closure_literal` (from `expr` on `fn`) parses `signature` (generics -> E0003), body = `block`
  or `expression_body(f, closure = true)` (no `;`), and lifts a private module `Function` `$closure<N>`
  (`closure = true`, per-parser counter; appended to `m.functions` after the module's own fns). The expression is
  a Name of it, so the slice-1 named-fn value path gives it its `fn(A): R` type: no new checker / lowering code.
  A literal ends the expression (`fn() {..}(x)` -> E0003). `type_parameter_names` saved / restored around it.
- Capture reject: the parser records enclosing param / `let` / `var` / `if let` names (`local_names`, reset per
  top-level fn; a literal's own params are added for nested literals) into `closure_outer`; the checker's unknown
  binding / unknown function paths call `refuse_capture` -> E0901 naming R4d d3 when the name is in that list.
- Tooling: tree-sitter `function_type` linkage optional, `closure_expression` body `block | '=>' value`; corpus
  case in types.txt; Zed queries unchanged (tokens already captured), `rev` re-pinned. fmt-cx `closure_literal`.
- Tests: `test_closure_literals_run` (arg, block body, struct field, array, local, `&mut` param, nested, generic
  callee; O0 + O2 + recheck-instances), `test_closure_literal_rules` (E0901 x 4, E0003 x 2, E0102), fmt-cx layout
  snippets (5), LSP `test_hover_shows_function_pointers_and_closures`, manual ch18 (3 blocks). fn pointer `==` /
  `!=` not added (debt row stays).

### b6 (branch `r4b-b6-refstruct`; D744)

- Parser: `ref struct` (`ref` a plain word elsewhere) -> `Structure::ref_struct`; checker sets
  `TypeTraits::borrows` at declaration (and on generic instances), `mutable_borrows` in the traits fixpoint /
  `settle_traits`. `Type::ref_struct()` / `contains_ref_struct()`; `contains_borrow()`, `stores_borrow()` and
  `contains_mutable_borrow()` see ref structs, so existing E0204 escape / return rules apply unchanged.
- Fields: borrowed field in a plain struct E0204 ("only in ref struct fields"); a ref struct field in a plain
  struct, an enum payload, `new` / `own V`, a global -> E0207; type argument E0204 (D665). Copyability falls out
  of field copyability (`&mut` field -> noncopyable, E0205 on copy).
- Engine (`borrowing.cpp`): `borrow_paths` / `reference_type` / `available` descend ref struct fields; a place
  read of a borrowed field (`v.p`) projects the local's loans (was results-only); a read through a reference is
  E0902. Parameters of ref struct type root each field loan at its field path (D744).
- Tooling: tree-sitter `struct_declaration` layout `ref` + corpus case, highlights (`ref` keyword), Zed re-pin,
  VS Code struct pattern, fmt-cx `declaration` mirror; C++ formatter needs nothing (parser layout marks).
- Tests: `test_ref_struct_runs` (O0 + O2: nested, copy, field assign, by-value param / result, `&mut` field),
  `test_ref_struct_rules` (E0202 x 4 incl. field-assign and returned loans, E0205, E0204 x 4, E0207 x 5).
  Manual ch6 `Borrowed structs` block, ch13 E0207. Not done (b7 / debt): `&RefStruct`, `from self.field`,
  local fixed arrays of ref structs (E0901 arrays of borrowed elements), destructor-before-loans trace, model
  cases.

### b7 (branch `r4b-b7-refstruct2`; D745)

- Parser: `from p.a.b` -> `Function::borrow_from_fields`; checker resolves to `borrow_field` (indices) on
  the source's ref struct (through `&` / `&mut`), E0204 unknown / unborrowed field, mutable result needs
  `&mut` outer + mutable field; copied to call Exprs (`borrow_field`), instances, fingerprint, hover text.
- Types: `&R` / `&mut R` resolve when R is a ref struct (D558 E0901 skipped: no borrow store through it);
  `references_borrowing()` bans `&R` in results, nested param types, `let` bindings (E0902) and ref struct
  fields (E0207, "cannot reference itself" for `&N` in N); assignment of a borrow-typed place reached
  through a `&R` is E0902; `through_shared()` makes `*self.m` read-only when `self: &M` (E0104).
- Engine (`borrowing.cpp`): `carried_loans` marker, `carried_parameters` (per `&R` param, child loans of
  the param loan), `carried_references()` (local value / param map), `borrowed_carried` (per `&t` loan),
  `field_references()` (call result for `from p.field`), `verify_return` field-prefix check (no sparse
  fast path then). `borrow_cfg.cpp`: `&t` of a ref struct reads t (its loans are present at the borrow).
- Tests: `test_ref_struct_two_level_runs` (O0 + O2: Tokens over `Slice<u8>` with `from self.text`
  results across calls, Rhift-style `Ctx { &mut World, &mut Log, &i32 }` via `&mut Ctx`, asset packer),
  `test_ref_struct_two_level_rules` (E0202 x 4, E0204 x 4, E0104, E0902 x 5, E0207 x 2). Manual ch6
  Tokens block, ch13 E0207 row.
- Deviation: the spec `Tokens` uses `text: StringView`; StringView carries no loans yet (D555-D558), so
  `Tokens.over(text: StringView)` is E0204 "a returned borrow requires a borrowed input" -> the example
  runs over `Slice<u8>` until the StringView-to-std step.

### d3 slice 1 (branch `r4d-d3-closures`; D746)

- Checker (`capturing_closure`, `closure_value`, `scan_closure`, `rewrite_closure`, `mutating_method`):
  the Name `$closure<N>` of a literal whose body uses enclosing names (`closure_outer`, minus own params)
  becomes the env Initializer; the env Structure lives in `Program::closure_environments` (registered in
  `structures`, laid out with `measure_layout`, dropped in `forget_root_checking`). `Structure::closure`
  / `closure_mutable` mark it. A local call `c(x)` whose callee has an env type (`fn_pointer_call`)
  becomes `$closure<N>(&c | &mut c, x)`. `body()` skips a capturing closure its literal never rewrote
  (the literal's error, or a nested literal, reports instead).
- Rewrite: `x` -> `*$env.x`, `x.f` -> `$env.x.f`, `x.m(..)` -> `(*$env.x).m(..)` (reborrow receiver),
  `x(..)` -> `(*$env.x)(..)`. The b6 engine then holds the env's loans to its last use (E0202), b7
  two-level loans check the body through `$env`.
- Rejected (E0901): capture in a closure nested in a closure, capturing closure in a generic fn, capture
  of a borrow-typed binding (`&T`, views, ref structs), a body rebinding a captured name. Capture lists
  stay E0901 R4d d4.
- Tests: `test_borrowing_closures_run` (Fn / FnMut, struct method receivers `&mut` / `&`, array element,
  captured fn pointer call, `&mut k` in body; O0 + O2), `test_borrowing_closure_rules` (E0202 x 2,
  E0104, E0102, E0901 x 4); `test_closure_literal_rules` capture cases now E0102. Manual ch18
  `Borrowing closures` (run + E0102 blocks), ch13 E0102 / E0104 / E0901 rows. No grammar change.
- Left (slice 2+): `F: Fn(A): R` / `FnMut` bounds with static dispatch (mono, ref struct type args D665
  for Fn-bounded params), `&Fn` / `&mut FnMut` through d1 fat refs, capturing borrow-typed bindings
  (`self`, slices), nested / generic-fn captures, recheck-instances leg, capabilities `closures` detail.

### d3 slice 2 (branch `r4d-d3b-closures`; D747)

- Parser: a bound `Fn(A, B): R` / `FnMut(..)` / `FnOnce(..)` (spec grammar fn_interface) keeps the
  name in `GenericParam::bounds` and the signature as a `fn(..)` type in `fn_bound`.
- Checker (`resolve_bounds` with `function_bounds`, `closure_parameters_stay`, `meets_fn_bound`,
  `fn_bounded`, `substitute_signature`): the signature resolves part by part into `fn_signature`
  (may name type params). Struct / enum params, combined bounds, `<linear F>`, FnOnce: E0901.
  F only as a whole param type `F` / `&F` / `&mut F`; in the result or inside another type E0204.
  A call `f(a)` on `f: F` (`fn_pointer_call`) becomes a Call with args[0] = `&f` (`&mut f` for
  FnMut; `var f` else E0104), link `closure_bound_call` marker, type = the bound's result.
  Generic call sites: the argument meets the bound when it is a closure env of that signature (an
  FnMut env only for FnMut), a Crux `fn(..)` pointer (named fn, literal), or an enclosing fn's own
  Fn-bounded param (E0414 otherwise). `hint` returns nothing for a capturing literal so inference
  checks it (F = its env), not the literal's fn pointer type.
- Instances (`Instantiator::closure_call`): F = env -> direct call of `env.closure`'s link name
  with the env reference (note_callee for cross-CGU); F = fn pointer -> a pointer call on `f`.
- Loans: the env is an ordinary by-value ref struct argument, so its loans hold through the call
  (E0202 on `ap(c, &mut x)` / mutation before the call); no D665 relaxation was needed in the
  checker (fn call type args were never E0204; F stays opaque + noncopyable in the body, so pass
  it on with `move f`).
- Tests: `test_closure_bounds_static_dispatch_runs` (Fn, FnMut `var f`, nested generic pass,
  `Fn(T): T`, named fn, inline capturing literal; O0 + O2; O2 IR direct `call @..$closure0`, no
  `call i32 %`), `test_closure_bound_rules` (E0204 x 2, E0202 x 2, E0414 x 3, E0104, E0901 x 2).
  Manual ch18 `Closure bounds` (run + E0204 blocks), ch13 E0414 row; capabilities
  `unsupported_details.closures` (stage partial).
- Left (slice 3+): `&Fn` / `&mut FnMut` through d1 fat refs (vtable call slot), capturing
  borrow-typed bindings (`self`, slices), nested / generic-fn captures, recheck-instances leg for
  bound calls, LSP hover of the Fn bound signature, model / differential cases.

### d3 slice 3 (branch `r4d-d3c-closures`; D748)

- Type: parser `type_atom` reads `Fn(A): R` / `FnMut(..)` / `FnOnce(..)` as `Type::fn_interface_type`
  = an `Interface` leaf carrying `params` / `element` like a FnPointer (`Type::fn_interface()`,
  `fn_interface_mutable()`); `resolve_type` resolves it behind `&` / `&mut` via the `fn(..)` pointer
  rules (generic / borrow-returning refusals shared), owned `Fn(..)` / `&FnOnce` E0901. Display
  `Fn(i32): i32`.
- Coercion (`fn_interface_coercion`): `&c` / `&mut c` of a capturing closure env -> a d1 Cast,
  `link_name` `crux_vt$<env>$Fn|FnMut`, one slot = the closure fn (its `$env` param is the data
  pointer), so lowering (`Backend::interface_reference`) + loans (Cast passes the source's) are
  d1's. E0102: FnMut closure as `&Fn`, shared as `&mut`, signature, non-closure. Bounded `&F`
  -> `&Fn` E0901 (needs per-instance vtable like d1b).
- Calls (`fn_pointer_call`): `&Fn` -> Call with `dyn_slot` 0, no `dyn_interface`
  (`Backend::dynamic_call` sizes the table as 1); `&FnMut` needs `&mut` (E0102). `f: &F` / `&mut F`
  (F Fn-bounded) -> `closure_bound_call` with `f` itself as env ref; `Instantiator::closure_call`
  derefs it when F = a fn pointer. `dyn_method` on `&Fn` -> E0102.
- Captures: `Capture::by_copy` for a shared-borrow binding (`&T`, `self: &S`, slices, StringView,
  `&I` / `&Fn`), not assigned: env field = the borrow itself, initializer copies it, the body reads
  `$env.x` (no deref; `x.m()` stays a dotted call). `&mut T` / ref struct captures E0901 slice 4.
- Tests: `test_closure_references_run` (&Fn, &mut FnMut, `&F` / `&mut F`, fn pointer via `&F`,
  `self` / slice / `&T` / `&Fn` captures; O0 + O2), `test_closure_reference_rules` (E0202 x 2,
  E0102 x 6, E0901 x 3); `test_borrowing_closure_rules` borrow case -> `&mut` capture,
  `test_closure_bound_rules` `&F` cases -> FnMut-through-`&F` E0102. Manual ch18 `Closure
  references`, ch13 E0102 / E0901 rows; capabilities `closures` detail. No seed case touches it.
- Left (slice 4): FIRST a read-only capture of `self: &mut S` / `&mut T` reborrows as shared (E0901 today), then
  captures in nested closures, captures in generic fns (generic env structs +
  recheck-instances leg), `&mut T` / ref struct captures (reborrow), bounded `&F` as `&Fn`, `&Fn`
  meeting an `F: Fn` bound, fn pointers as `&Fn` (thunk), LSP hover of Fn bounds, model /
  differential cases for closure loans.

### d3 slice 4 (branch `r4d-d3d-closures`; D749)

- `&mut T` captures (`closure_value`): a binding of type `&mut T` (not `&mut I` / `&mut FnMut`)
  becomes `Capture::by_copy` with `reborrow` 1 (field `&T`, initializer `&*x`) or 2 (field
  `&mut T`, initializer `&mut *x`, env FnMut). Exclusive when the body assigns through it
  (`scan_closure` `place_root`: `*x = v` sets `written_through`, `x.f = v` both flags, plain
  `x = v` only `assigned` -> E0901 "assigns captured reference"), takes `&mut`, has a dotted
  receiver, or calls a method `mutating_method` says takes `self: &mut`. `rewrite_closure`: on a
  reborrow-2 capture `x.m(..)` -> `(*$env.x).m(..)` (copying the `&mut` field out moved it, E0205);
  other uses read `$env.x` as slice 3. Loans: the env initializer's reborrow holds the source
  shared / exclusive to the env's last use (E0202 both ways).
- Copyable borrow-holding captures (shared-only ref structs) copy in like `&T`; a noncopyable ref
  struct / `&mut I` is E0901 (d4 `[move x]`); assigning a captured borrow is E0901.
- Nested closures: a capturing literal inside a closure checks like any other when every capture is
  bound in the enclosing closure's own scopes (`scopes[scope_floor..]`); a name from beyond it is
  E0901 "from outside the enclosing closure". The parser now appends lifted closures in literal
  order (`stable_sort` by N) so the enclosing body checks (and rewrites the nested literal) before
  the nested fn's `body()`; before, the nested fn came first and was skipped.
- Tests: `test_closure_mut_reference_captures_run` (read / write `self: &mut S`, `*p` FnMut, copied
  ref struct, nested closures capturing a param / local / closure; O0 + O2; E0202 x 2),
  `test_borrowing_closure_rules` (`&mut` capture now E0104 through `let`, noncopyable ref struct +
  rebinding `&mut` capture E0901, nested-beyond message). Manual ch18 `Capturing &mut borrows`,
  ch13 E0901 row; capabilities `closures` detail.
- Left (slice 5): captures in generic fns (closure fn + env generic over the enclosing fn's type
  params, instance per instance, recheck-instances leg); nested closures capturing an enclosing
  closure's capture (chain through its `$env`, outer scan must see the inner body's captures);
  bounded `&F` as `&Fn` (per-instance vtable, d1b style); `&Fn` meeting an `F: Fn` bound
  (`Instantiator::closure_call` dynamic call); fn pointer as `&Fn` (thunk); model / differential
  cases for closure loans; LSP hover of Fn bounds.

### d3 slice 5 (branch `r4d-d3e-closures`; D750)

- Nested chaining: `scan_closure` takes a `nested` lookup (`capturing_closure`, which marks the
  closure scanned before scanning so recursion ends); a `$closure<M>` Name in the body merges M's
  captures that are this closure's outer names (flags OR-ed, methods appended). `closure_value`
  resolves each capture's `Source`: a local of the enclosing closure (`scopes[scope_floor..]`) or a
  module binding as before, else the enclosing closure's capture -> type from its env field (by-copy
  field = the binding type; else the pointee, `mut` = field is `&mut`), initializer place `$env.x`
  (by-copy) / `*$env.x`. Loans then chain like b7 two-level loans (E0202 on the source through
  the outer closure's last use). Works at any depth.
- `&Fn` meets bound: `meets_fn_bound` accepts `&Fn(sig)` (Fn / FnMut bounds) and `&mut FnMut(sig)` /
  `&mut Fn(sig)` (FnMut only). `Instantiator::closure_call`: F = an `&Fn` / `&mut FnMut` -> same
  shape as the fn-pointer case (unwrap `&f`, else `*f`) with `dyn_slot` 0, `dyn_interface` null.
  `ap(&f)` with `f: &Fn` stays E0902 (reference to reference-holding storage).
- Tests: `test_closure_nested_chain_captures_run` (3-deep shared, FnMut chain with a method + param,
  `&T` by-copy + `&mut T` reborrow chains, write chain; O0 + O2; E0202), `test_borrowing_closure_rules`
  nested case -> outer FnMut through `let` E0104, `test_fn_reference_meets_fn_bound_runs` (`&Fn` to
  Fn, `&mut FnMut` to FnMut; O0 + O2; `&mut FnMut` to Fn E0414). Manual ch18 (`Closure
  references` erased-bound block, `Capturing &mut borrows` chained capture), ch13 E0901 row;
  capabilities `closures` detail.
- Left (slice 6): captures in generic fns (closure fn + env generic over the enclosing fn's type
  params, instance per instance, recheck-instances leg); bounded `&F` as `&Fn` (per-instance
  vtable, d1b style); fn pointer as `&Fn` (thunk fn whose env is `&fn(A): R`); model /
  differential cases for closure loans (borrow_shapes); LSP hover of Fn bounds.

### d3 slice 6 (branch `r4d-d3f-closures`; D754)

- Checker (`fn_interface_coercion`): a native `fn(A): R` referent -> Cast with link marker
  `fn_pointer_vtable` (`crux_vt$fnptr`, crux.hpp); an Fn-bounded parameter referent -> Cast with an
  empty link_name (kind + signature checked against the bound, E0102). Loans: the Cast passes the
  source's, so `p = other` while the `&Fn` lives is E0202.
- Instances (`Instantiator::fn_vtable`, from `finish_clone` on an open `&Fn` Cast): F = closure env
  -> `crux_vt$<env>$Fn|FnMut` + slot = its fn (`note_callee`); F = `fn(..)` -> the marker; F = the
  same `&Fn` type -> `*f` (no Cast); another `&Fn` kind E0901.
- Lowering (`Backend::fn_pointer_thunk`, module.cpp): thunk `crux_fnthunk$<IR sig>` declared on
  first use, queued (`fn_thunk_queue`) and defined after drop glue: loads the pointer from `%env`,
  `call_indirect` with the pointer's own signature, forwarding Direct leaves / Indirect pointers /
  sret. Vtable `crux_vt$crux_fnthunk$..` = `[thunk, null, 8, 8]`.
- Tests: `test_fn_pointer_and_bounded_fn_reference_run` (fn ptr as `&Fn` / `&mut FnMut`, bool,
  sret result, Indirect param, bounded `&F` with fn ptr + closure, `&mut F` -> `&mut FnMut`;
  O0 + O2 + recheck-instances), `test_closure_reference_rules` (`&F` case -> FnMut-bound E0102;
  fn ptr signature E0102; reassigned fn ptr E0202). Manual ch18 `Closure references`, ch13
  E0102 row; capabilities `closures` detail.
- Left (slice 7, time box): captures in generic fns (closure fn + env generic over the enclosing
  fn's type params, instance per instance, recheck-instances leg; E0901 today); model /
  differential cases for closure loans (borrow_model has no closure shape; s2-s5 model debt rows
  stay open); `&r` of an `&Fn` local through `&F` (E0902); LSP hover of Fn bounds.

### d3 slice 7 (branch `r4d-d3g-closures`; D755)

- Parser (`closure_literal`): `enclosing_generics` (set by `signature`) is saved around the
  literal; a literal whose tokens name one of them gets them all as `generics`.
- Checker (`closure_value`): in a generic fn the closure takes the fn's generics (if not yet),
  the env gets `generics` + `generic_unit`, and the literal's type is
  `make_instance(env, identity args)` (no layout of the template). `make_instance`: a closure
  env template maps its resolved field types (Parameter -> arg, nested instances through
  `substitute_instance_type`) and copies `closure` / `closure_mutable` / `closure_once`.
  A direct call (`fn_pointer_call`) writes the env instance's args as `type_args`, so
  `generic_call` binds every parameter. `fn_interface_coercion` leaves the `&Fn` Cast open for
  a generic closure; `own Fn` E0901.
- Instances: `Instantiator::closure_link(env)`: generic closure -> queue the closure fn instance
  for the env instance's args (Fn-bound call + `fn_vtable` slot).
- Model (`tests/borrow_model`): closure shape `('closure', mut, place)` (a loan like `borrow`),
  type `('&' | '&mut', 'fn')`, `mclo` = `[move x]` (a move), `('callc', c, kind)` = use + read /
  write. `gen.add_closures` draws from its own stream (`closure:<seed>`), so seeds it skips
  render byte-identical; up to two closures over top-level `int` / `own` locals of f, calls at
  top level or first in a later `if` / `while`. Seeds L1-L9 (model + cruxc agree).
- Results: fast 300 agree 89 / 208, imprecise 3, over-strict 0, unsound 0 (baseline unchanged);
  fuzz seeds 300..3299 unsound 0 invalid 0 (over-strict 2 / imprecise 4 none from closures);
  `borrow_diff --oracle` fast: hard 0 soft 0.
- Tests: `test_generic_fn_closure_captures_run` (direct, Fn / FnMut bound, `&Fn`, captured T,
  `[move x]`, nested chain, generic struct field; O0 + release + recheck-instances; E0901 cases:
  boxed, non-capturing as pointer, captured F called). Manual ch18 `Closures in generic fns`,
  ch13 E0901 row; capabilities `closures` detail.
- Left (debt): closure capturing an Fn-bounded `F` and calling it (E0901 "needs its name"); a
  non-capturing closure naming T as `fn(..)`; generic closure as `own Fn`; closures inside
  methods of generic structs naming the owner's T in their signature (owner generics are added
  after parsing); fn-pointer field types in a generic env lose their params on substitution.

### d4 slice 1 (branch `r4d-d4-move-closures`; D751)

- Parser (`closure_literal`): `[move a, move b]` after `fn` -> `Function::closure_moves`; a non-`move`
  entry / duplicate E0003, a name not in `local_names` E0100. `new fn ..` is E0901 (slice 2).
  fmt-cx `layout.cx` `closure_literal` parses the list too (C++ marks no roles on it).
- Checker: `scan_closure` adds every listed name as a capture (`moved`, used or not) and flags
  `consumed` on `move x` / `move x.f` of a capture. `closure_value`: a moved capture -> field of the
  binding's type (`by_copy` so the body reads `$env.x`), initializer `move x` (plain `x` when
  copyable); mutation flags make the env FnMut as for borrows; `consumed` on a noncopyable one sets
  `Structure::closure_once` (env noncopyable, closure fn param `$env: Env` by value, so `move
  $env.x` is a D110 partial move of the parameter). `ref_struct` / `borrows` only when some field
  borrows. `fn_pointer_call` passes `move c` for a once env; `meets_fn_bound` and
  `fn_interface_coercion` refuse it. Consuming a borrowed capture E0205; a nested closure moving a
  chained (enclosing-closure) capture E0901.
- Tests: `test_move_capture_closures_run` (Fn / FnMut / copyable / FnOnce / unused / mixed with a
  borrow / `own T` capture; O0 + O2 `--trace-resources` drops each Res once, env drops traced,
  heap freed; E0201 x 2, E0205, E0102, E0414, E0100, E0003, E0104, E0901 x 2);
  `test_closure_literal_rules` capture list case -> `[k]` E0003; unsupported / future tests move to
  `new fn ..`; fmt-cx layout snippets `closure-capture-list` + reject `[x]`. Manual ch18 `Move
  captures` (run + E0201 blocks), ch13 E0201 / E0205 / E0414 / E0102 / E0901 rows; capabilities
  `closures` detail; spec staging paragraph.
- Left (slice 2): `own Fn..` through `new` (owned fat {data, vtable} type, call via slot 0 with the
  data pointer, drop via the D828 drop slot then free by size / align; d1b slice 2 drop-through-vtable
  first), the all-owned rule at `new` (env with a borrow -> precise E-code), `F: FnOnce(A): R` bounds
  (any closure / fn pointer meets it; `f(a)` consumes f; instances pass env by value or `&f`),
  `own FnOnce` call consumes, trace tests (own Fn dropped via vtable once); nested `[move x]` of an
  enclosing-closure capture.

### d4 slice 2 (branch `r4d-d4b-own-fn`; D752)

- Checker: `GenericParam::fn_bound_once` (bound `FnOnce`, E0901 stub lifted). `meets_fn_bound`
  `kind_meets`: an FnOnce bound takes any closure kind (incl. `closure_once`), `&Fn` / `&mut FnMut`,
  a Fn / FnMut / FnOnce-bounded param; Fn / FnMut bounds refuse a `closure_once` env and an
  FnOnce-bounded param (E0414 text names `FnOnce`). Bound call `f(a)` on an FnOnce `f: F` wraps the
  callee as `move f` (E0201 on a second call via ordinary move tracking); `f: &F` FnOnce E0102.
- Instances (`Instantiator::closure_call`): `move f` callee -> target = its own type; fn pointer /
  `&Fn` unwrap to `f`; `closure_once` env keeps `move f` (direct call, env by value); an Fn / FnMut
  env flips the node to `&f` / `&mut f` (closure fn takes the env by reference), so the instance
  drops `f` at its scope end (trace: one `$closure$env` drop + its `Res`).
- Tests: `test_fn_once_bound_runs` (FnOnce / Fn `[move]` / borrowing FnMut closures, fn pointer,
  FnOnce -> FnOnce forward, Fn -> FnOnce forward, a call on one branch only (drop flag); O0 + O2
  `--trace-resources` each Res once);
  `test_closure_bound_rules` FnOnce E0901 case -> twice E0201, `&F` E0102, FnOnce param to Fn
  E0414. Manual ch18 `Closure bounds` FnOnce block, ch13 E0102 / E0201 / E0414 / E0901 rows;
  capabilities `closures` detail; spec staging paragraph.
- Left (slice 3): `own Fn..` / `own FnMut..` / `own FnOnce..` through `new`: `Type::Owner` over a
  `fn_interface` = owned fat {data, vtable} (every Owner site assumes a thin pointer: checker 35,
  borrowing 5, lowering), `new <closure>` allocates the env + builds the d1 vtable `[call, drop,
  size, align]`, call via slot 0, drop = drop slot (null skip) then free by size / align, `own
  FnOnce` call consumes (slot 0 takes env by value -> needs a by-pointer thunk); the all-owned
  rule at `new` (env with a borrow field -> precise E-code); nested `[move x]` of an enclosing
  capture; ASan case for `own Fn`.

### d4 slice 3 (branch `r4d-d4c-own-fn`; D753)

- Type: `Type::owned_closure()` (Owner over a `fn_interface`); `resolve_type` resolves `own
  Fn(..)` like `&Fn(..)` (FnOnce allowed only owned). Sized 16 / 8 (checker layout), IR {ptr,
  ptr} (lowering `ir`), debug info as the `&I` struct. Every other Owner site still thin.
- Parser: `new fn ..` -> New over the closure literal Name. Checker `boxed_closure`: checks the
  literal, refuses a non-capturing one (E0102) and any env field holding a borrow (E0207, names
  listed), type `own Env`. `coerce` -> `owned_closure_coercion` (a place source wrapped in
  `move`) -> `fn_interface_coercion` (Cast, link `crux_vt$<env>$Fn|FnMut|FnOnce`, slot 0 = the
  closure fn; FnMut env meets `own FnOnce`; body-FnOnce env as `own FnOnce` E0901).
- Calls (`fn_pointer_call`): the checked callee place is wrapped as a Borrow (`&` / `&mut`,
  E0104 on a non-mutable place) then a Cast to `&Fn` / `&mut FnMut` (lowering loads the fat
  pair from `&f`; borrowing passes the borrow's loans), or as a Move for `own FnOnce`
  (`record_partial_move`); dyn slot 0 as d3. `Backend::dynamic_call` frees an `own FnOnce`
  callee after the call (`release_owned_closure`: drop slot when non-null, then
  `crux_deallocate` with the size / align slots). Drop glue of `own Fn..` = the same release.
  `interface_reference` consumes its operand (the `own Env` temporary moves into the fat owner).
  `box_label`: closure-env boxes trace as `closure` both at alloc and free.
- Nested move: `scan_closure` ORs an inner literal's `moved` into the outer capture's
  `consumed` -> outer FnOnce (by-value `$env`), inner initializer `move $env.x`; a borrowing
  outer is E0205. E0901 kept for a by-reference outer (unreachable after the scan).
- Tests: `test_owned_closures_run` (return / store in struct / move / own FnMut / own FnOnce
  call + pass, unused box, nested `[move x]` + boxed closure made inside a closure; O0 + O2
  `--trace-resources` frees + drops exact; ASan run), `test_owned_closure_rules` (E0207 x 2,
  E0104, E0102 x 3, E0201 x 2, E0901 x 2); `test_move_capture_closures_run` nested case ->
  E0205, `new closure` case dropped; future-feature tests retargeted. Manual ch18 `Owned
  closures` (run + E0207 blocks) + nested-move paragraph, ch13 E0104 / E0207 / E0901 rows;
  capabilities `closures` detail.
- Left (slice 4): a body-FnOnce closure as `own FnOnce` (lowering thunk `(ptr env, args)` that
  loads the env by value and calls the closure fn, as vtable slot 0); a closure calling a
  captured `own FnMut` must itself be FnMut (scan marks `called`, not mutation -> E0104 today);
  `own Fn` -> `&Fn` coercion as an argument (only calls reborrow today); LSP / tree-sitter /
  fmt-cx cases for `new fn`; d1b slice 2 (`own I` for named interfaces) can reuse
  `release_owned_closure`.

### d4 slice 4 (branch `r4d-d4d-own-fnonce`; D756)

- Checker: `fn_interface_coercion` lets a `closure_once` env meet `own FnOnce` (E0901 stub
  gone; other targets E0102). Generic closure as `own Fn`: the Cast stays open like `&Fn`
  (E0901 stub gone); `Instantiator::finish_clone` sends an open owned Cast to `fn_vtable` too.
- `closure_value`: `calls_mutably(type)` (own FnMut, FnMut closure env, FnMut-bounded F, through
  `&mut`) + `called` -> the capture is mutable (FnMut env; a `let` source stays a shared slot, so
  the call is E0104); a called `own FnOnce` / FnOnce-bounded capture is `consumed` (owned ->
  FnOnce env, borrowed -> E0205).
- `fn_pointer_call`: a bounded `f` callee that is a place, not a Name (`$env.f` / `*$env.f`), is
  wrapped as the checked place's Borrow / Move (lifts the d3 s7 "needs its name" stub for
  places); a `&mut F` place callee reborrows as `&mut *$env.f`.
- Lowering: `Backend::once_thunk` / `emit_once_thunk` (module.cpp, queued after drop glue, like
  fn pointer thunks); `interface_reference` uses it as slot 0 of an `own FnOnce` vtable;
  `dynamic_call` frees an `own FnOnce` callee with `release_owned_closure(fat, false)`.
- Tests: `test_owned_fn_once_consuming_runs` (consuming env Direct + Indirect (40-byte `Big`),
  returned / passed / uncalled, captured `own FnMut` called by a closure, `own FnOnce` moved
  into a closure; O0 + O2 `--trace-resources` frees + drops exact; ASan),
  `test_closure_calls_captured_closure_run` (FnMut closure `[move c]`, `&mut F`, `[move f]`
  FnMut / FnOnce F, borrowed Fn F, generic boxed closure; O0 + O2 + recheck-instances; E0104),
  `test_owned_closure_rules` + 6 cases (E0102, E0201 x 2, E0104 x 2, E0205); d3 s7 E0901 cases
  retargeted; future-feature test -> borrowing an FnMut closure without move. Manual ch18
  (`Owned closures` paragraph + run block, `Closures in generic fns` run block), ch13 E0104 /
  E0901 rows; capabilities `closures` detail.
- Left (debt): borrowing a borrowing (noncopyable ref struct) FnMut closure into a closure without
  `move` (E0901); `&mut FnMut` interface-reference capture (E0901); borrow_model has no `own Fn`
  shape (no model case); `own Fn` -> `&Fn` argument coercion; LSP / tree-sitter / fmt-cx cases
  for `new fn`.

### d5 (branch `r4d-d5-dogfood`; D757)

- Programs (`tests/r4_paper/`, one `.expected` stdout each): `iterators.cx` (P1), `fixed_map.cx` (P2),
  `sort_by.cx` (P3), `command_buffer.cx` (P4), `event_bus.cx` (P5). Runner `tests/test_r4_paper.py`,
  ctest `r4-paper` (fast, ~5 s): build O0 + `--release`, run, exit 0, stdout equal.
- Written as user code with std (ArrayList, Arena, `fmt::Buffer` interpolation, io, closures,
  generics); each deviation from the paper is in the program header and a friction-log
  `R4d d5` entry (21 entries + overview; severity high / medium / low).
- High (paper design not writable today): `<ref T>` / `ref type` (D122 / D124), re-slicing a view field
  through `&mut self` (E0902, D128), views / arrays of non-Copy elements (E0901), const generics (c6),
  `linear struct` (b5). P1 uses copies + an index, P2 a module `const N`, P4 a destructor run-time
  check, P5 an ArrayList of handlers. P1b (IterMut, Q9 `split_first`) not written.
- Fixed: parser `generic_params` pushes each parameter name as it is declared (restored after the
  list), so a later bound names an earlier parameter's associated type (D757); test
  `test_bound_names_earlier_param_item` (old: E0003 on `Fn(&I.Item)`).
- Left (debt `R4d d5`): call through `&mut own FnMut`, integer `compare`, generic array -> view coercion,
  diagnostics (E0110 on `Items.over`, `var self` hint), fmt trailing closure, paper rejected cases.

### d6 (branch `r4d-d6-r4-end`; 0.4.0)

- R4 end, FAST MODE. Shipped in R4: borrow engine a1-a8 + sparse engine (R4a / R4a+), `=>` bodies, `wraps`,
  `ref struct` (b2 / b3 / b6 / b7), generics c1-c5 + c7 (bounds, assoc types, mono instances, `std::ops`),
  IS1 interface syntax, `&I` (d1 / d1b), closures stages 1-4 + `Fn` / `FnMut` / `FnOnce` bounds, `own Fn..`,
  `[move]` (d2-d4), `from a, b` (R4-14), receiver-less interface fns (R4-1), dogfood (d5). Spec section 2
  stage table gained a status column; `docs/IMPLEMENTATION.md` scope / not-implemented lists updated.
- Carries (not built): R4b b1 / b4 / b5, c6 const generic args -> ROADMAP DF.4 / DF.5 + debt
  "R4 end carries"; Rhift needs R4-2..R4-13 stay open ROADMAP rows; 21 d5 friction entries -> DF.
- Security review (untrusted source; R4 adds parser syntax only, no net / file format): probed every R4
  nesting form at 200 / 1300 / 100000 levels (generic args with and without `>>` runs, `fn(..)` types,
  `Fn(..)` bounds, generic calls, closures, `[move]` closures, 100000 generic params): all stop at the
  stack-derived nesting limit (E0002, <= 2.7 s Debug at 100000) or the 256-level instance nesting limit;
  300 nested move closures build + run. No finding. Test `test_r4_syntax_nesting_bounded`; seeds
  `tests/fuzz/r4` (2 written + 5 paper programs) in fuzz-replay-* (53 inputs, 0 crash) and
  run-libfuzzer.sh. libFuzzer runs over them -> HX1 (debt).
- c8 set: recheck-instances leg (full Win Debug ctest `-j 6`, env on): 127 / 135; conformance per test
  550 / 556. Two new root causes since c8 (both debt rows, R4d d6): closure instances in generic fns ICE
  (E0902 ref struct loans; 2 conformance + 1 manual doctest) and `Arena.create<T>` recheck failing with no
  diagnostic (4 arena tests, r4-paper command_buffer, sanitize-address arena, 2 doctests). The 2
  vendor-aws-lc fails = parallel fetch rename race (Access denied), env only. ASan closure tests
  (test_owned_closures_run, test_owned_fn_once_consuming_runs) pass; borrow-model / borrow-diff(-slow)
  pass. G9 `phase_bench.py` (Release, 10k + 100k O0) record `benchmarks/performance/2026-11-23c`: no
  scenario flagged (x0.53-x0.99 vs 2026-11-23b; shared host, measure only). G4 Linux (WSL, beside
  G3): 121 / 129; the 8 fails are outside R4 code (mirror is no git checkout -> fmt-cx-lexer / layout /
  render; embed drive-letter + nested bytes; test_builtin_layout_annotations_registry; perf-gate Linux
  `bytes_hashed` +160 vs expected.json; link-size) -> debt row, HX1.
- Exit gate (rebased tip): G1 PASS, G8 PASS 114 files, G2 PASS 111 / 111, G7 PASS, G3 PASS 135 / 135.
- Numbers: conformance methods 432 (0.3.23) -> 556; ctest 135 tests; debt R4d rows 70 open / 12 closed
  (all R4-tagged: 200 open / 98 closed); friction log `R4d d5` 21 entries -> DF.

### Rhift R4 needs (R4-10, R4-11, R4-2)

Branch `r4-rn`; D1010-D1015. Rhift design §7 rows (mapped memory `Mapping.write<T: Plain>`, generated
group layouts `const LAYOUT`, split backend interfaces `type Device: RawDevice;`).

- **Problem.** R4-10: `Plain` / `Copy` bounds exist (H2.3b D575, c3 D458) but an unmet `Copy` names no
  reason; interplay with linear / ref struct / `@layout` untested. R4-11: interfaces declare only `fn` and
  `type` members. R4-2: spec 11 "no bounds on associated types", so a generic body cannot call methods on
  a `T.Device` value.
- **R4-10 approach.** `copy_reason` (checker, beside `plain_failure_tail`) walks the failing part: linear,
  owner, `&mut`, destructor, unbounded parameter, then fields / payloads in order -> E0102 tail
  (`field `o: Ow`: field `b: own Pt`: ... is an owner`). Linear args stay E0102 "does not admit linear";
  ref structs E0204 (`<ref T>`) for `Copy`, E0832 naming the reference field for `Plain`; a `@layout::gpu`
  `c struct` with no padding is Plain (positive run test).
- **R4-11 approach.** Interface member `const NAME: T;` (`Interface::constants`, `AssociatedConst`). A
  conformance provides it at module scope like an associated type: `const Group0.LAYOUT: u32 = 3;` (an
  ordinary `Constant` named `Group0.LAYOUT`, so `Group0.LAYOUT` reads it in concrete code). Conformance
  check: missing -> E0412, type differs -> E0413, `const T.X` with no requirement X -> E0413.
  `program.associated_consts` {interface, conformance key} -> name -> Constant. Generic body: `T.NAME`
  (T bounded by an interface declaring NAME) is a Name expr with `bound_interface` set and the declared
  type; `codegen/instances.cpp` clone resolves it per instance to the conformance's constant (value +
  link name), so O0 / O2 fold it as any constant. Scalar consts only (composite consts are E0901 today).
- **R4-2 approach.** Interface member `type Name: B1 + B2;` (`AssociatedType::bound`, one `GenericParam`
  parsed by the generic-param bound parser). Checker resolves it lazily in the interface's unit. A
  function's bounded param `T: I` gets one synthetic `GenericParam` per bounded associated type of its
  bounds (`GenericParam::projections`, name `T.Name`, type = the projection leaf), found by
  `scope_type_parameter` / `bound_method` / `satisfies_*`, so `d.m()` on `d: &T.Device`, `T.Device.f()`
  and passing `T.Device` to a `<D: RawDevice>` callee all type-check; instances dispatch through the
  existing `bound_interface` + projected concrete type. Conformance: `type X.Device = Y;` with Y missing
  a bound -> E0414. One level only (no projection of a projection), so interface cycles
  (`type A: J;` in I, `type B: I;` in J) terminate.
- **File map.** `src/crux.hpp` (AssociatedType::bound, AssociatedConst, Interface::constants,
  GenericParam::projections, Program::associated_consts), `src/parser.cpp` (interface members,
  `const T.NAME` items), `src/checker.cpp` (copy_reason, bounds, conformance check, `T.NAME` lookup),
  `src/codegen/instances.cpp` (clone), `src/formatter.cpp` (new members), `editors/tree-sitter-crux`
  grammar if it rejects them, spec 11 + manual, `tests/test_compiler.py`, `tests/test_fmt_cx.py`.
- **Tests.** `test_r4_10_copy_plain_bounds`, `test_r4_11_assoc_consts`, `test_r4_2_assoc_type_bounds`
  (O0 + O2 runs, negatives per error code), fmt round trip of the new members.

Calls (lane A):
1010. D1010 unmet `Copy` gets a reason tail naming the first failing part (same shape as Plain's E0832
      tail); code stays E0102.
1011. D1011 associated const access is `T.NAME` / `Type.NAME` (member dot, like `T.Name` types and
      `T.f()` calls), not `T::NAME` (`::` = module paths only).
1012. D1012 no default values for interface consts yet (every conformance writes it); lifting accepts
      more. Qualified `const T.I.NAME` for two interfaces declaring one name -> E0901 until needed.
1013. D1013 associated-type bounds: interface bounds only (`Copy` / `Plain` / markers -> E0901), one
      projection level; no `T.A.B`.
1014. D1014 (hx1-8) a definition `type Box.Dev = Wrap<T>;` naming template params: E0414 at definition
      when the template has no conformance to the bound; a bare `T` / conditional conformance -> E0414
      per instance (clone pass, call-site span, names assoc type + instance).
1015. D1015 (hx1-8) `T.NAME` as an array length in a generic body -> precise E0901 (lengths fold once on
      the template, no per-instance array types); concrete `u32[S.N]` folds. Per-instance fold -> HX2 row.
1016. D1016 (hx1-8) a type implementing two interfaces that both declare `const N` cannot share one
      `const S.N`: E0416 (same code as two bounds declaring one name); qualified `const S.I.N` form
      stays D1012's later lift.

Implementation notes (r4-rn):
- R4-10: Plain already shipped (D575); added `copy_reason` (E0102 tail) + interplay tests.
- R4-11: `associated_constant` (checker body) marks `T.NAME` with `bound_interface` + a placeholder
  link name; `instances.cpp` `associated_constant` swaps in the conformance constant (`program.associated_consts`
  keyed {interface, key}). `X.NAME` = module const named `X.NAME`; unclaimed dotted consts E0413.
- R4-2: `associated_type_bound` resolves once (mutable fields); `resolve_bounds` (fn bounds only) fills
  `GenericParam::projections`; `each_named_parameter` / `scope_type_parameter` / `bound_method` /
  `static_bound_param` see them. Definitions checked in `check_associated_bounds` after every unit's
  conformances (order-free). `R.Dev.make()` works via the projection param.
- Tooling: fmt-cx parses all three forms (C++ formatter needed no change); tree-sitter + LSP = debt rows.
