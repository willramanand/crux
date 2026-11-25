# Simplicity review: L + R4b + V0 + GE + ownership set

Status: review, lane C, doc only. User 2026-11-22: "have recent and planned features created confusing patterns or hurt simplicity?" Row: ROADMAP `## L Core ergonomics` "L-simplicity review". Judges features **as a set** against spec §1 rule 11 (`docs/Crux_Language_Spec.md:25`), mostly (f) one obvious way and (g) worth its complexity. Calls D-C200-D-C225 (lane C block D-C200-D-C225, kept clear of GE.1a ids). [L] = changes user-agreed syntax or drops a user-approved feature -> proposal for the user, never a decision. Default taken until the user rules = the current plan plus the restrictions here.

## 1. Problem

- Almost everything in scope is still **unbuilt**: L1-L8, V0, F1, R4 `=>` / `wraps` / destruction redesign / `ref struct`, GE.1-GE.3. Landed: IS1 interfaces, H2 raw memory, H3.1a annotations. Cuts are cheap now. R5 std freezes them: param names, call shapes, cleanup idioms.
- Each feature passed rule 11 on its own. Together they give 2-4 spellings in several areas, contradictions inside the spec, and one soundness hole (`MainThread<T>`, X17).
- Blunt summary: Crux's planned user-facing surface is **already larger than Rust's** when counted the same way (§4: ~149 vs ~112 vs C ~37). Concepts are shallower (no lifetimes, no trait solver, no macros), but there are more of them. The growth sits in the convenience layer (L, V0, F sugar) and in borrow-precision add-ons (`from`, `ref T`, views, inference). That is where cuts belong. The systems breadth (C interop, layout, raw, SIMD, atomics) is the language's job and mostly justified.

## 2. Inventory: two or more ways to write the same thing

| # | Same thing | Ways | Justified? | Verdict |
|---|---|---|---|---|
| I1 | function body | `{ return e; }` / `=> e` (spec :106) | yes: defined as pure sugar, needed for closure args | keep |
| I2 | forward a fallible call | `return f();` / `return ok(try f());` / `=> f()` (§8 :443, :106) | mostly; three spellings, one meaning | keep; formatter does not rewrite; manual shows `return f();` |
| I3 | optional / named inputs | L6 defaults + named args (core-ergonomics.md :66-72) / options struct with field defaults + contextual `{ .. }` initializer (spec §9 :460, §4 :126) | **no**: two complete mechanisms | cut L6 [L] (D-C200) |
| I4 | pass a list | `max(1, 2, 3)` / `max(arr)` bare pass-through (variadics.md :29-32) / `max(&arr)` | partly; bare `max(arr)` borrows with no `&`, against spec §4 :144 | restrict (D-C208) |
| I5 | sub-view | `xs[a..b]` / `xs.slice(a, b)` (D632 keeps both, core-ergonomics.md :19-21) | no | drop `.slice` method (D-C205) |
| I6 | indexed loop | C `for (var i = 0; ..)` / `for (i in 0..n)` / `for (i, x in xs)` (D627) / `for ((i, x) in xs.enumerate())` | C-for: C north star; index form: no | cut index form (D-C203); lint counting C-for (D-C219) |
| I7 | group values | tuple / named tuple `(min: f32, max: f32)` (D633) / struct; multi-return = tuple (good, D634) | named tuples: no | drop element names (D-C202) |
| I8 | struct destructure | `let { x, y } = p;` (D635) / `let CommandList { raw, .. } = move cl;` (ROADMAP R4-4) | yes if it mirrors initializers (§4 :121-126 has both) | keep both, same rule as initializers (D-C223) |
| I9 | swap | `(a, b) = (b, a)` (D636) / std `swap(&mut a, &mut b)` + `xs.swap(i, j)` (GE.1, game-ergonomics.md :94-96) | no; the array form is needed, assignment destructuring is not | cut D636 (D-C204) |
| I10 | drop a result | `discard e;` (§8 :444) / `let _ = e;` (falls out of L2 `_` patterns) | no | bar `let _` (D-C206) |
| I11 | wrapping math | `+%` operators (§5 :175) / "explicit wrapping library operations" (§5 :174) | no | operators only; saturating stays in the library (D-C218) |
| I12 | error with cause | `io wraps IoError` / `io { cause: IoError }` + `.map_error` | yes: `wraps` = opt-in auto-wrap, manual form = none | keep |
| I13 | cleanup | `drop T {}` / `defer` / `errdefer` / `linear` (§9) | each covers a distinct case, but 4 is more than any peer (Rust 1, Zig 2, C 0) | keep, restrict deferred args (D-C212, D-C213) |
| I14 | conformance | `struct T impl I` / `T impl I;` | yes: location decides, one legal form per module (user-agreed) | keep |
| I15 | member names | `type T.Name` / `type T.I<A>.Name`, `fn T.m` / `fn T.I<A>.m` | yes: ambiguity decides; fragile (X19) | keep + API-diff rule (D-C225) |
| I16 | call a method | `v.m(x)` / `T.m(v, x)` / `T.I<A>.m(v, x)` / operator | yes: disambiguation | keep; lint a qualified call that needs no qualifier |
| I17 | receiver type | `self: &T` / `self: &Self` (§11 :572) | weak | keep; manual uses `Self` in generic owners (`Holder<T>`) |
| I18 | receiver borrow width | whole `&mut World` / written view `World.{events}` / inferred view (same module only) (ROADMAP GE.2) | 3 verdict regimes | [L] proposal: written views only (D-C201) |
| I19 | field-level loan notes in signatures | `from self.text` (§6 :363) / `.{events}` views | yes, different directions | keep; one field-path grammar for both; cap borrow notations at these two |
| I20 | "admits more, fewer powers" generic capability | `<ref T>` prefix (generics-borrowing.md :44) / `T: Linear` bound (:37) - same concept per :26 | no | unify as prefix `<linear T>` (D-C216) |
| I21 | mutate through `&` | `InteriorMut` / `Cell` / `Atomic` / `Mutex` / `Once` / `MainThread` (§12 :748, §4 :115) | yes if layered on the one primitive | keep + decision table; fix `MainThread` (D-C214) |
| I22 | object graphs | `Store/Handle` / `Shared/Weak` / raw `T*` | yes: checked index vs refcount vs unsafe | keep; manual says handles first (§6 :367) |
| I23 | new type name | `type A = B` / `distinct D: T` / wrapper struct | yes: synonym vs ABI-exact nominal vs fields + methods | keep |
| I24 | reinterpret bytes | `bitcast` (safe, Plain) / `transmute` (unsafe) / `p.cast<U>().read()` / `read_from` | yes: one per safety tier | keep |
| I25 | build text | `$"..."` into a handler / `String.format` / constant `+` / `w.write` | yes: one per target (D600, D601) | keep |
| I26 | compiler directive | `@ns::name` / keywords `inline` `noinline` `reflect` `thread_local` / namespace-less `@embed` | no: spec §13 :825 says annotations are "the only carrier" | `@build::embed` (D-C217); `inline` -> `@codegen::inline` [L] |
| I27 | assert | `assert` / `debug_assert` / `static_assert` | yes: named by profile and time | keep |
| I28 | optional access | `??` / `if let` / `match` | yes | keep; `if let` takes a full pattern (D-C221) |
| I29 | ranges | `a..b` + `a..=b` in `for` and slicing; only `..=` in patterns (D650) | no: needless split (Rust allows `a..b` patterns since 1.80) | allow both everywhere (D-C220) |
| I30 | defaults | field `= c`, param `= c`, generic `Rhs = Self`, interface default body (L7) | same spelling everywhere | keep (3 forms if L6 is cut) |

## 3. Interaction table: risky combinations

**X1 defaults x named x `params`** (D645, D646, variadics.md :42 "named-arg interplay: none in v0, revisit")
```c
fn log(level: u8 = 1, params bytes: Slice<u8>) { }
log(7, 8, 9);           // level = 7, bytes = [8, 9]; the reader may have meant bytes = [7, 8, 9]
log(bytes: [7, 8, 9]);  // named `params` argument: a list of elements or a slice? unspecified
```
Fix: D-C208 (a function with `params` declares no defaults; a named argument never targets `params`).

**X2 named / defaults x interfaces** (spec §11 :595: parameter names are not part of type identity)
```c
interface Draw { fn draw(self: &Self, flip: bool = false); }
fn Sprite.draw(self: &Sprite, mirrored: bool = true) { }
s.draw(mirrored: false);               // concrete call: name `mirrored`, default true
fn show<T: Draw>(t: &T) { t.draw(); }  // generic call: name `flip`, default false: same object, different meaning
```
Fix: D-C209.

**X3 defaults x function pointers / closures** (D647)
```c
fn draw(s: &Sprite, scale: f32 = 1.0) { }
draw(&s);                        // ok
let f: fn(&Sprite, f32) = draw;
f(&s);                           // error: pointers carry no defaults; the same function follows two call rules
```
Fix: goes away with D-C200; otherwise document it.

**X4 `params` pass-through x copyable arrays x explicit `&`** (D616 vs spec §4 :144)
```c
fn sum(params xs: Slice<i32>): i32 { }
let a: i32[3] = [1, 2, 3];
sum(a);      // borrows `a` with no `&`; `a` is copyable, so it reads like a copy
sum(&a);     // also legal
fn names(params xs: Slice<StringView>) { }
names(v);    // v: StringView -> one element; v: Slice<StringView> -> pass-through; the type decides silently
```
Fix: D-C208.

**X5 `=>` x `fails` x `try`** (spec :106)
```c
fn total(p: &Order): u32 fails DbError => try price(p);         // error: returns a u32 in a fails fn
fn total2(p: &Order): u32 fails DbError => price(p);            // ok: forwards the Result
fn total3(p: &Order): u32 fails DbError => ok(try price(p) + 1); // ok
fn note() => save();   // void body = `{ save(); }` -> unused-result error if save fails
```
Rules are consistent. Restriction: the diagnostic for `=> try ..` must suggest `=> ok(try ..)` or `=> f()`.

**X6 `wraps` x `return` x generics** (spec §8 :442-443)
```c
enum LoadError { io wraps IoError, parse wraps ParseError }
fn a(): Text fails LoadError { let r = read(); return r; } // r: Result<Text, IoError>: spec says "return call()" -> does a variable wrap?
fn b(): Text fails LoadError { return err(IoError.eof); }  // error: explicit err never wraps
enum Holder<E> { inner wraps E, io wraps IoError }        // Holder<IoError> = two wraps of IoError -> error only at instantiation
```
The last line breaks generics-borrowing.md's guarantee that a checked generic body gains no errors at instantiation. Fix: D-C210, D-C211.

**X7 `errdefer` x move x loans** (spec §9 :487 deferred calls keep their loans; :493 errdefer)
```c
fn Conn.open(addr: Addr): Conn fails NetError {
    let sock = try Socket.connect(addr);
    errdefer sock.shutdown();                       // loan on `sock` until block exit
    try handshake(&sock);
    return ok(Conn { sock: move sock, id: try next_id() });
    // move under the errdefer loan -> E0202? if next_id fails after the move, errdefer runs on a moved value
}
```
Fix: D-C212.

**X8 `defer` / `errdefer` x `linear`**
```c
let w = try BufferedWriter.create(file);   // linear
errdefer abandon(move w);                  // deferred action owns w; a success exit disarms it -> w dropped silently
```
This breaks spec §9 :503 (must consume on every success exit). Fix: D-C213.

**X9 tuples x must-use / linear x `_`**
```c
fn parse_pair(): (Result<u32, ParseError>, Token) { }
let (_, t) = parse_pair();   // silently drops a Result (spec §8 :444 forbids that)
let _ = save();              // second spelling of `discard save();`
```
Fix: D-C206.

**X10 tuples x borrows** (spec §6 :360: only an explicit `ref struct` may hold borrows)
```c
fn ends(xs: Slice<f32>): (&f32, &f32) { }  // a tuple of loans: a ref value with no marker; can it be stored in a field?
```
Fix: D-C207.

**X11 tuple names x positional typing** (D633: names are documentation only)
```c
fn bounds(v: Slice<f32>): (min: f32, max: f32) { }
let r: (max: f32, min: f32) = bounds(v);  // compiles; r.max holds the minimum
```
Fix: D-C202.

**X12 index-for x tuple patterns** (D627 vs D635)
```c
for (i, x in xs) { }               // i = index, x = &T
for ((k, v) in pairs) { }          // destructures each (K, V) element
for ((i, x) in xs.enumerate()) { } // third spelling
```
Fix: D-C203.

**X13 field-scoped inference x module boundary x edits** (GE.2 row; spec rule 5 says mostly local analysis; T9 fast builds)
```c
// module game::world
fn World.emit(self: &mut World, e: Event) { self.events.push(e); }  // inferred view {events}
fn World.step(self: &mut World) {
    for (b in &mut self.bodies) { self.emit(Event.moved(b.id)); }   // ok in this module
}
// later, add `let n = self.bodies.len();` inside emit -> step fails E0202 on a line nobody touched
// module game::ai: the same loop fails E0202 (signature = whole World)
```
A callee body edit changes caller verdicts, so same-module callers re-check on body edits. Fix: D-C201 [L].

**X14 views x generics / `&I`**
```c
interface Sink { fn emit(self: &mut Self, e: Event); }
fn run<S: Sink>(s: &mut S) { }  // generic or dynamic call: whole value; a concrete World call: inferred view
```
This makes a third verdict regime. Fix: covered by D-C201 (written views on requirements later, if needed).

**X15 `ref struct` x views x one-scope** (spec §6 :361, :365)
```c
ref struct Frame { world: &mut World; out: &mut ArrayList<Event>; }
fn Frame.push(self: &mut Frame, e: Event) { self.out.push(e); }  // view {out}: precise
let f = Frame { world: &mut w, out: &mut log };
// both loans stay live until f's last use (one scope): view precision inside, none outside
```
Fix: first version allows views to name the ref struct's own fields only, not paths through them. GE.3 measures the rest.

**X16 `Shared` x `Cell` x non-Copy payload** (ROADMAP R5 Shared row: payload read-only through `&`)
```c
let q: Shared<ArrayList<Event>> = Shared.new(ArrayList<Event>.create(alloc));
q.push(e);                          // error: read-only
let q2: Shared<Cell<ArrayList<Event>>> = Shared.new(Cell.new(ArrayList<Event>.create(alloc)));
var list = q2.take(); list.push(e); q2.set(move list);  // only works if Cell has take / replace
```
Fix: D-C215.

**X17 `MainThread<T>` re-entry: SOUNDNESS** (spec §4 :115: "checked per access (other threads trap)")
```c
static UI: MainThread<Ui> = MainThread.new(Ui.empty());
fn redraw() { let ui = UI.get_mut(); ui.dirty = true; layout(); }  // &mut #1 still live
fn layout() { let ui = UI.get_mut(); ui.w = 0; }                   // &mut #2, same thread: check passes -> two aliasing &mut
```
This breaks spec rule 1. Fix: D-C214.

**X18 L7 default bodies x one method satisfying several interfaces** (D648, spec §11 :591)
```c
interface Draw { fn name(self: &Self): StringView => "draw"; }
interface Save { fn name(self: &Self): StringView => "save"; }
struct Doc impl Draw, Save { }
d.name();   // two defaults: which one?
fn Doc.name(self: &Doc): StringView => "doc";  // now silently overrides both
```
Fix: D-C224.

**X19 short associated names x adding a conformance** (spec §11 :575)
```c
// lib v1: struct Vec3 impl Mul<f32> { .. }  type Vec3.Output = Vec3;
// user:   let o: Vec3.Output = v * 2.0;
// lib v2 adds Mul<Vec3> with its own Output -> the user's `Vec3.Output` becomes E0416
```
Fix: D-C225.

**X20 interpolation laziness** (D608, D609)
```c
assert(ok, $"{dump(&world)}");  // lazy: dump runs only on failure
w.write($"{dump(&world)}");     // eager
```
Keep: laziness is signalled by name. Restriction: the lazy set is closed (`assert`, `debug_assert`, std debug log) and listed in the manual.

**X21 `@embed` x annotation namespaces** (spec §13 :825-829; D641)
```c
const SHADER: Slice<u8> = @embed("blit.spv");  // no namespace, expression position; the spec says other namespaces = E0901
```
Fix: D-C217.

**X22 multiple returns x `from`**
```c
fn pick(a: StringView, b: StringView): (StringView, StringView) from a, b { }  // needs R4-14
```
Keep. Tuples raise demand for R4-14; no further borrow notation beyond `from` and views.

## 4. Concepts a new user must learn

Counting method: distinct user-facing forms or rules a learner must hold, landed + planned. Same method for every column; the numbers are a trend, not a metric.

| Area | Crux | HX1 | C | Rust | Crux items (planned in italics) |
|---|---|---|---|---|---|
| functions + calls | 16 | 16 | 4 | 11 | fn, `fn T.m`, receiver forms, *`=>`*, `from`, *defaults*, *named*, *`params`*, qualified calls, *closures*, *`[move]`*, fn ptr, *Fn/FnMut/FnOnce*, *`&Fn`*, *`own Fn`*, *views* |
| control flow + patterns | 18 | 18 | 7 | 17 | if, while, C-for, *range-for*, *index-for*, *ranges*, *labels*, match, *guards*, *or*, *range pats*, *slice pats*, *destructuring*, if let, *while let*, `??`, never, discard |
| data types | 19 | 19 | 6 | 10 | struct, enum, c struct / union / enum / opaque, *ref struct*, *linear struct*, *linear ref struct*, reflect struct, *ref enum*, distinct, alias, *tuples*, `T[N]`, `T?`, Result, field defaults, SIMD / f16 |
| ownership + borrowing | 17 | 18 | 3 | 16 | value, move, copy eligibility, `own`/`new`, `&`, `&mut`, views, `from` (+field, *+multi*), *ref struct one-scope*, *`ref T`*, *linear*, partial moves, *Store/Handle*, *Shared/Weak*, clone, owner coercion, *views* |
| interior mut + sharing | 11 | 12 | 3 | 10 | InteriorMut, *Cell*, Atomic, Mutex, Once, MainThread, thread_local, static, Share/Transfer, `impl unsafe Share`, AtomicShared/Weak |
| errors | 13 | 13 | 3 | 8 | fails, Result, ok/err, try, *wraps*, map_error, return-forward, discard, traces, panic, *assert*, *debug_assert*, static_assert |
| cleanup | 4 | 3 | 0 | 1 | *drop T {}*, defer, *errdefer*, *linear* (Zig: 2) |
| generics + interfaces | 18 | 20 | 1 | 16 | generics, bounds `+`, const generics, interfaces, listed/statement impl, coherence, assoc types, qualified members, Self, `Rhs = Self`, *default bodies*, ops interfaces, `&I`, object safety, markers, *conditional conformance*, *phantom params*, *receiver-less fns* |
| text + format | 10 | 11 | 3 | 7 | StringView, String, char, raw `"""`, *`$"..."`*, *`$"""`*, align/format, *`{x:?}`*, *handlers*, const `+` |
| unsafe + raw | 10 | 11 | 2 | 8 | unsafe, `T*`/`const T*`, `T*?`, `&raw`, provenance ops, ptr methods, Uninit, Plain, bitcast/transmute, unsafe checks |
| compile time + annotations | 13 | 14 | 5 | 8 | @target, @build, @link, @codegen, @layout, @runtime, *@embed*, static_assert, size_of etc., const fn, inline/noinline, reflect, *test* |
| **total** | **~149** | **~155** | **~37** | **~112** | |

Reading:
- **Ownership:** Crux is not simpler than Rust here. It trades named lifetimes for 5 smaller mechanisms (`from`, `from self.field`, `ref struct` one-scope, `<ref T>`, views + inference). Each is easier than `'a`, but the total is the same size. Stop adding borrow notations after `from a, b` (R4-14) and written views. Persistent relations -> handles.
- **Data types:** 19 declaration forms vs C 6. Prefix keywords stack up (`linear ref struct`). Most are C interop and justified. `ref enum` and tuple names are the newest growth.
- **Calls:** with L6 + V0 + qualified calls + views, the call surface is C#-sized, not C-sized. That is the biggest clash with the "C simplicity" north star, and it lands right before R5 freezes std signatures.
- **Cleanup:** 4 mechanisms is more than every peer. Each is justified alone; together they need tight rules (D-C212, D-C213).
- **Cuts here save ~8 concepts** (L6 -2, index-for -1, assignment destructuring -1, `.slice` -1, tuple names -1, library wrapping -1, `T: Linear` merged -1). The rest is systems breadth, which a low-level language needs.

HX1 column (D-C222 ledger, hx1-8; features landed since this doc, a780a913 2026-11-22, through main cd80307b; same
counting method, planned items that landed are not new):
- Landed as planned (no change): L1 range-for / `for` over views / `while let` / slicing, closures + `[move]` + `own Fn`
  (R4d), `params` (V0), `from a, b` (R4-14), destructuring `let` (R4-4), `ref enum` (R4-13), `<ref T>` (DF.3a),
  conditional conformance, receiver-less interface fns (R4-1), statics / thread_local / Mutex / Once / MainThread
  (H4.3, R8), Atomic (H4.2), f16 / bf16 / `Simd<T, N>` (H7), linear struct (DF.4a), Share / Transfer inference.
- Added (+8): `ref type` associated types (DF.3b, ownership), `unsafe interface` declarations (D840, sharing), interface
  `const NAME: T` (R4-11) and associated-type bounds `type Dev: Device` (R4-2) (generics +2), `b"..."` and `c"..."` /
  `w"..."` literals (text +2), C variadic imports (H9.1a, unsafe + raw), `@target::feature` + conditions on block
  statements / variants / arms (H5.2, compile time).
- Retired (-2): `errdefer` (SA.8, cleanup), `{x:?}` / handler split folded into one `fmt::Describe` (SA.7, text). Legacy
  impl blocks / `.crn` (SA.9) were never counted here.
- Not counted (std or tooling, no new language form): std::dylib, channels, thread::scope, Map / Set, io / fs / path,
  bind-c, W0920 lint, sealed std methods on built-ins, R4-10 Copy reasons, D1014-D1016 checks.
- Net ~149 -> ~155 (+6); audit target ~145 (simplicity-audit.md `## SA.1 Concept inventory` totals) exceeded by ~10 with 2 retirements
  for 8 additions -> user call D1017 (does not block HX1 exit). Candidates to retire: `b"..."` into `c"..."` byte form,
  `@target::feature` into `@target` predicates.

## 5. Recommendations

Each item: action - evidence - what breaks.

**Cut**
- **D-C200 [L] Cut L6 defaults + named args.** Use options struct + field defaults + contextual initializer: `draw(&s, { scale: 2.0 })`, which already works under spec §4 :126 and §9 :460.
  - Evidence: I3, X1-X3. Rule 11(f). Parameter names become API forever (D646).
  - Breaks: R5 `String.format(alloc?, ..)` needs `String.format` + `String.format_in(alloc, ..)` or an options struct. The options style costs one type declaration per API. Single bool flags read worse: `draw(&s, { flip_x: true })`.
  - Default until the user rules: keep L6 with D-C208 + D-C209.
- **D-C202 Drop tuple element names** (D633). Evidence: X11. Breaks: `r.min` style; use a struct.
- **D-C203 Drop `for (i, x in xs)`** (D627). `xs.enumerate()` on arrays / slices becomes a compiler fast path (same index loop, D631). Evidence: X12. Breaks: 2-3 extra characters per loop.
- **D-C204 Drop assignment destructuring `(a, b) = (b, a)`** (D636). Std `swap` (GE.1) covers it; for owned values D636 needs `(move b, move a)` anyway. Evidence: I9. Breaks: Python-style swap idiom.
- **D-C205 Drop the `.slice(a, b)` method; `xs[a..b]` only.** Spec §10 :540 changes at L1. Evidence: I5. Breaks: existing `.slice` uses in fixtures / std migrate at L1 (no compat).
- **D-C218 Drop "explicit wrapping library operations"** (spec §5 :174). `+%` is the one way; saturating / checked stay in the library. Evidence: I11. Breaks: nothing built.

**Merge**
- **D-C216 `T: Linear` -> `<linear T>`**, mirroring `<ref T>` / `linear struct` / `ref struct`. Bounds stay for powers (Copy, Plain, interfaces); prefixes mark capabilities that admit more.
  - Evidence: generics-borrowing.md :26 puts both in one category; :37 vs :44 spell them differently.
  - Breaks: D121 (pending user review); c2-c5 plan text.
- **D-C217 `@embed` -> `@build::embed` / `@build::embed_text`**; spec allows built-in annotations in expression position for this namespace only. Evidence: X21, spec §13 :825. Breaks: L4 spelling only; its security review stays.
- **D-C217 [L] part 2: `inline` / `noinline` -> `@codegen::inline` / `@codegen::noinline`.** Evidence: §13 :825 "only carrier ... instead of a dozen keywords". Breaks: spec §13 :794 examples and the grammar modifiers (:1846). Default: keep the keywords and reword §13 :825 to list the keyword exceptions.
- **D-C223 Struct patterns mirror initializers:** `{ x, y }` with an expected type, `Point { x, y }` otherwise. Evidence: I8. Breaks: nothing.

**Restrict**
- **D-C201 [L] GE.2: written views only, no same-module inference.** Add an LSP quick fix "narrow receiver to `World.{events}`" on E0202 when the conflict is between disjoint fields.
  - Evidence: X13, X14. One verdict everywhere. Spec rule 5 (local analysis). T9: callee body edits no longer re-check callers.
  - Breaks: same-module code must write views (more annotations); the user's "no syntax in-module" goal.
  - Default until the user rules: inference as agreed, plus (a) E0202 notes name the callee field that caused the conflict, (b) hover shows the inferred view, (c) generic / `&I` calls documented as whole-value.
- **D-C206** `let _ = e;` -> error with fix `discard e;`. `_` / `..` may not drop a Result or a linear element. Evidence: X9.
- **D-C207** A tuple holding a borrow is a ref value by inference (closure precedent, §11 :657) with `ref struct` storage limits. Evidence: X10.
- **D-C208** `params`:
  - pass-through only for an argument already of type `Slice<T>` or written `&arr`; a bare `T[N]` is an error with fix "write `&a`";
  - a `params` function declares no defaulted parameters;
  - a named argument never targets the `params` parameter.
  - Evidence: X1, X4.
- **D-C209** (only if L6 stays) Defaults and names on interface methods come from the requirement only; an impl that repeats a default or renames a parameter -> E-code; fn pointers and closures never carry them. Evidence: X2, X3.
- **D-C210** A generic error enum may have `inner wraps E` (E a parameter) only when it is the sole `wraps` variant. Checked at the declaration. Evidence: X6.
- **D-C211** Wrapping applies to any `Result<_, E>` expression at `return`, `=>` and `try`, not only to direct calls. Evidence: X6.
- **D-C212** `errdefer` arguments must be copyable (C handles, ints, `Handle<T>`); no borrows, no owned transfers. This covers the stated use (spec §9 :493: undo setup not yet owned); owned things use `drop`. Evidence: X7.
- **D-C213** A deferred action may not own a linear value unless the deferred call consumes it by value; `errdefer` never owns one. Evidence: X8.
- **D-C219** Keep C-style `for` (C north star); lint a plain counting loop with a quick fix to `for (i in 0..n)`.
- **D-C220** Allow both `a..b` and `a..=b` in patterns. Evidence: I29.
- **D-C221** `if let` takes the full pattern grammar (spec grammar :1903 takes only an identifier). `while let` becomes user syntax with L1 (D631 already lowers to it).
- **D-C224** L7: two defaults for the same `m` with no `fn T.m` -> E0416; an explicit `fn T.m` overriding several interfaces is documented and shown in hover. Spec §11 :603 updated. Evidence: X18.
- **D-C225** `crux api` diff flags a new conformance that makes a published short name ambiguous as breaking; the manual tells pub code to qualify. Evidence: X19.

**Keep, but fix the design**
- **D-C214 SAFETY: `MainThread<T>`** (spec §4 :115) as written allows two `&mut` on one thread (X17).
  - Default: closure-scoped API `UI.with(fn(ui: &mut Ui) { .. })` plus a re-entry flag that traps (P-code) when `with` is entered again.
  - That is a runtime borrow flag, so GE.2's "`RefCell`-like flag: not planned" (ROADMAP GE.2 row) is already false. Decide the flag question once: one audited flag type (`MainThread`), no general `RefCell` until the corpus needs one.
  - Safety review at R8 design.
- **D-C215 `Cell<T>` API = Rust parity:** `get` / `set` for Copy `T`; `take` (for `T` with an empty value) / `replace` / `swap` for any `T`. Still built only on `InteriorMut`.
  - Decision table for the manual: InteriorMut = unsafe building block; Cell = single-thread, no flag; Atomic = cross-thread scalar; Mutex = cross-thread blocking; Once = lazy init; MainThread = main-thread flag; Shared / Weak = refcounted owner (payload mutable only through these); Store / Handle = graphs first.
  - Evidence: X16, I21.
- **Keep:** `=>` (I1), `wraps` (I12), `ref struct` (instead of lifetimes), `linear` (data-loss cases), `Store/Handle`, `distinct`, `$"..."` handlers, explicit `move` and `return`, interface syntax (I14-I15).
- **D-C222 Concept ledger.**
  - Every new language-feature row states concepts added and retired. L sign-off, GE.4 and each HX pass check the net count against §4.
  - Budget: any feature that adds a second way to write something must retire one or justify it in this doc's inventory.

## 6. Top 5 actions (ranked)

1. **Settle the call surface before R5** - D-C200 [L] cut L6 (fallback D-C208 + D-C209). Std names and call shapes freeze in R5.
2. **Fix the `MainThread<T>` soundness hole + one interior-mut story** - D-C214, D-C215 (safety, spec rule 1).
3. **GE.2 written views only** - D-C201 [L]. One borrow verdict everywhere, local analysis kept; fallback = the restrictions listed under D-C201.
4. **One way each in L1 / L2** - D-C202 to D-C207 (tuple names, index-for, assignment swap, `.slice`, `let _`, ref tuples).
5. **Tighten cleanup + error rules before R4 builds them** - D-C210 to D-C213 (generic `wraps`, return-wrap rule, errdefer args, linear in deferred actions), plus the D-C222 ledger gate.

## 7. Approach

Doc-only phase SR (lane C). The restrictions become text in the owning design docs and the spec. The compiler work lands inside the existing L1-L8, V0, R4 `wraps` / destruction, GE.1 and GE.2 steps, as their own negative cases. No separate build phase.

## 8. File map

- `docs/architecture/simplicity-review.md` (this doc)
- `docs/Crux_Language_Spec.md` §4 :106 / :115, §5 :174, §8 :442, §9 :487-503, §10 :540, §11 :591 / :603, §13 :825, grammar :1846 / :1903
- `docs/architecture/core-ergonomics.md` §1, §2, §6, §7, §8 + Verification plan
- `docs/architecture/variadics.md` Approach item 2 (:29), item 7 (:42)
- `docs/architecture/game-ergonomics.md` Calls (D-C118) + Fix rows
- `docs/architecture/generics-borrowing.md` D121 (:37), D122 (:44)
- `ROADMAP.md` rows L1/L2/L6/L7/L8, L sign-off, V0, R4 wraps / destruction, GE.1/GE.2/GE.4, HX
- `docs/manual/07-cleanup.md`, `09-errors.md`, `06-borrowing.md` (later chapters follow their features)

## 9. Steps (cap 8; each one session)

1. **[S] Spec contradiction sweep.** Changes:
   - §10 :540 "No range syntax" -> note "slicing `xs[a..b]`: L1, D632, D-C205";
   - §11 :603 "no interface default bodies" -> "L7 D648, D-C224";
   - §4 :106 example `pub fn is_alive(self)` -> `pub fn Player.is_alive(self: &Player)` (grammar :1855 requires `name: type`);
   - §13 :825: reword to list the keyword exceptions;
   - variadics.md :42 -> points to D-C208.

   Check: `python -I scripts/check_doc_links.py` exits 0; grep for each old string = 0 hits.
2. **[O] User review packet** for the [L] calls D-C200, D-C201, D-C217 part 2. STATE.md "User review" line. Check: answers recorded with dates in this doc's Calls.
3. **[S] core-ergonomics.md amendments:** D-C202, D-C203, D-C204, D-C205, D-C206, D-C207, D-C220, D-C221, D-C223, D-C224, with one negative case each added to its Verification plan. Check: doc-link script exits 0; each id greps in core-ergonomics.md.
4. **[S] variadics.md + core-ergonomics §6:** D-C208, D-C209 (or the L6 removal text if D-C200 is accepted). Check: same as step 3.
5. **[S] Spec §5 / §8 / §9 text:** D-C210, D-C211, D-C212, D-C213, D-C218; the ROADMAP R4 `wraps` and destruction rows cite them. Check: doc-link script; grep the ids in the spec and ROADMAP.
6. **[O] Interior-mut page:** D-C214 decision + D-C215 API + decision table in game-ergonomics.md (GE.1 section); amend the GE.1 / GE.2 rows (the flag statement). Check: event_queue NOTES gains the planned `Shared<Cell<..>>` sketch; reviewer effort high (safety).
7. **[O] generics-borrowing.md D121 / D122 amendment:** D-C216 `<linear T>`. Judgement on the c2-c5 plan impact (lane A). Check: K-catalogue entries respelled; the next lane A brief cites the id.
8. **[S] Concept ledger D-C222:** ROADMAP L sign-off, GE.4 and HX rows gain the ledger check. manual README plans the "which one" tables (cleanup, interior mut, calls). Check: grep ROADMAP for "concept ledger" = 3 rows.

## 10. Verification plan

- Each claim in §2-§3 cites `file:line` at 47945f14. Step 1 re-greps every cited line before editing (the ROADMAP is being edited in parallel, so line numbers drift).
- Every restriction becomes a named negative case in its owning doc's verification plan (steps 3-5). Builders of L / V0 / R4 / GE turn them into tests with exact codes. New regression guards are shown to fail on old code.
- GE.4 re-scores the corpus against D-C201 / D-C215 and compares with the §4 ledger.

## 11. Format bump, security review

- Format bump: none. Docs only, no file format, ABI or interface-hash change.
  - If L6 survives, the `crux api` manifest gains parameter names -> a schema bump in L6.
  - D-C217 changes no format.
- Security review: none for this doc.
  - Safety review point at step 6 + R8 design (D-C214, spec rule 1).
  - L4 keeps its untrusted-path security review under the `@build::embed` name.

## 12. Calls

- D-C200 [L] cut L6 -> options struct. **User 2026-11-22: cut** (options struct + field defaults + contextual initializer).
- D-C201 [L] GE.2 written views only. **User 2026-11-22: rejected**; keep same-module inference + restrictions (a)-(c) (E0202 note names callee field, hover shows inferred view, generic / `&I` calls whole-value).
- D-C202 drop tuple element names. Default: drop.
- D-C203 drop index-for; `enumerate` fast path. Default: drop.
- D-C204 drop assignment destructuring; std `swap`. Default: drop.
- D-C205 `xs[a..b]` only. Default: drop the method.
- D-C206 `let _` banned; `_` / `..` never drop must-use or linear. Default: adopt.
- D-C207 tuples with borrows = inferred ref. Default: adopt.
- D-C208 `params` pass-through / defaults / named rules. Default: adopt.
- D-C209 interface defaults and names from the requirement only. Moot: D-C200 accepted.
- D-C210 generic `wraps` checked at declaration. Default: adopt.
- D-C211 wrapping on any Result at return / `=>` / try. Default: adopt.
- D-C212 errdefer args copyable only. Default: adopt.
- D-C213 no linear owned by deferred actions. Default: adopt.
- D-C214 `MainThread` closure API + re-entry trap. Default: adopt; safety review. SR-b: written into game-ergonomics.md `### GE.1 interior mutability` (D-C128, D-C129), spec §4 amended.
- D-C215 `Cell` take / replace / swap. Default: adopt. Landed GE.1b except `take` (R5).
- D-C216 `<linear T>` prefix. Default: adopt (amends D121). SR-b: generics-borrowing.md D121 / D122 / table / K19 / P4 respelled; migration = lane A (impact note below).
- D-C217 `@build::embed`. Default: adopt. Part 2 [L] `@codegen::inline`: **user 2026-11-22: keep keywords**, reword §13 :825 to list keyword exceptions.
- D-C218 drop library wrapping ops. Default: adopt.
- D-C219 keep C-for + lint. Default: adopt.
- D-C220 half-open range patterns. Default: allow.
- D-C221 `if let` full patterns, `while let` user syntax. Default: adopt.
- D-C222 concept ledger gate. Default: adopt.
- D-C223 patterns mirror initializers. Default: adopt.
- D-C224 L7 two-default ambiguity = E0416. Default: adopt.
- D-C225 API diff flags short-name ambiguity. Default: adopt.
- D-C130 (SR-b) The old bound `T: Linear` is not kept as an alias (no compat): it is an error (bound-error family) whose
  fix rewrites it to `<linear T>`; LSP offers the same quick fix. `F: Linear + FnOnce(..)` -> `<linear F: FnOnce(..)>`.
- D-C131 (SR-b) Both prefixes on one parameter = `<linear ref T>`, the order of `linear ref struct` (spec grammar
  `struct`); the other order is a parse error with a fix. Not built before `<ref T>` (c5 `ref`) exists.

## Implementation notes (SR-a)

Branch `sr-a-docs`, docs only. Steps 1, 3, 4, 5, 8 (step 2 = user calls in §12). No new D-ids.

- Step 1 (spec sweep): §4 `=>` example -> `pub fn Player.is_alive(self: &Player)`; §10 "No range syntax" -> slicing
  note (L1, D632, D-C205); §11 "no interface default bodies" -> L7 D648 / D-C224 (E0416); §13 built-in annotations
  reworded: keyword exceptions listed (`inline` / `noinline`, `reflect`, `thread_local`; user keeps keywords);
  variadics.md item 7 -> D-C208 / D-C200.
- Step 3 (core-ergonomics.md): §1 D-C203 (`enumerate` fast path), D-C219 lint, D-C221 `while let`, D-C205 drop
  `.slice`; §2 D-C202, D-C207, D-C223, D-C204, D-C206; §7 D-C224; §8 D-C220 (half-open patterns), D-C221 `if let`.
  Verification plan: one named negative case per id.
- Step 4 (D-C200 accepted): core-ergonomics.md §6 rewritten as the L6 removal (options struct + field defaults +
  contextual initializer; D645-D647 withdrawn); phase-L step list marks L6 cut. variadics.md item 2 = D-C208
  pass-through rule (bare `T[N]` -> error, fix `&arr`); item 7 = no defaults / named args, D-C208 bullets 2-3 and
  D-C209 moot. Negative case `neg_params_bare_array`.
- Step 5: spec §5 D-C218 (wrapping only via `+%` operators), §8 D-C210 + D-C211 (wraps paragraph), §9 D-C212 +
  D-C213 (errdefer / deferred linear). r4-foundations.md b3 / b5 cite them + Verification negative cases; ROADMAP
  R4 "Error wrapping" and "Destruction redesign" rows cite them.
- Step 8 (D-C222): ROADMAP L sign-off, GE.4, HX1 / HX2 rows gain the concept ledger check (3 rows); manual README
  plans the "which one" tables (cleanup ch 07, interior mut ch 15 = GE.1b table, calls).
- Not done here: steps 6, 7 (SR-b). Ledger rule "every new feature row states concepts added / retired" lives in
  this doc §5 D-C222 only; row-level enforcement is the 3 ledger checks.

Files: `docs/Crux_Language_Spec.md`, `docs/architecture/core-ergonomics.md`, `docs/architecture/variadics.md`,
`docs/architecture/r4-foundations.md`, `docs/architecture/simplicity-review.md`, `docs/manual/README.md`,
`ROADMAP.md`, `STATE.md`.

## Implementation notes (SR-b)

Branch `sr-b-docs`, docs only. Steps 6, 7 + the three sr-a review nits (first commit). New ids D-C128-D-C131.

- Step 6 (D-C214 / D-C215): GE.1b had already landed `InteriorMut` + `Cell` (new / get / set / replace / swap /
  into_inner) + manual ch 15 table, so nothing was duplicated. game-ergonomics.md `### GE.1 interior mutability`
  records the Cell soundness argument and the MainThread decision: `with<R, F: FnOnce(&mut T): R>` only accessor
  (D-C128), thread check before the flag (D-C129), six rules why at most one `&mut T` is live, two items NOT
  claimed sound (task / thread hand-off of `&mut T` vs main-thread affinity; library-host main thread) -> R8
  safety review. Spec §4 "checked per access" replaced by the closure form. ROADMAP GE.1 / GE.2 / R8 Globals rows
  state the one-flag rule. event_queue NOTES: planned `Shared<Cell<ArrayList<Event>>>` take / set sketch (the
  nested-emit lost-event case is a logic bug, noted, not UB).
- Step 7 (D-C216): generics-borrowing.md table, approach bullet, D121 (no `Linear` interface; `Copy` alone in
  `std_ops.cx`), D122 (combined order, D-C131), D123, D125, K19, paper P4 / P5, Q4 (resolved), not-liftable line
  respelled to `<linear T>` / `<linear F: FnOnce..>`.
- Impact on lane A (c2-c5): the plan is no longer a plan, c2-c5 are built. `T: Linear` is live code: c3 slice 2
  (D458) marker bound at `src/checker.cpp:8670`, ~20 source uses in `tests/test_compiler.py` + `stdlib`, manual
  ch 14 :477; spec grammar `generic_param` (:1865) has neither prefix yet. So D-C216 = one small lane A migration
  slice, not a re-plan: parser prefix `linear` on `generic_param` -> `linear_bound`; `T: Linear` -> error + fix
  (D-C130); respell tests / manual / std comments; spec §11 grammar gains `[ "linear" ] [ "ref" ]`. Best home =
  first commit of c7 (operator interfaces), because c7 creates `std_ops.cx`, where D121 now puts only `Copy`.
  d3 (`Linear + FnOnce`) is not built: spell it `<linear F: FnOnce..>` from the start. Lane C editor carry after
  the migration: tree-sitter / VS Code / Zed highlight the `linear` generic prefix. STATE NEXT A tail cites D-C216.
- Not changed (user-stated forms checked): `struct T impl I`, `fn T.m`, explicit `return`, field-scoped receivers,
  Cell API. generics-borrowing.md paper code still shows `impl Finish for CommandBuffer` / Q2 `impl<T> I for ..`
  (pre-IS1 spelling): debt row, not respelled here (outside D-C216).
