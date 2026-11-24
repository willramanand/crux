# Simplicity audit (SA.1-SA.3)

Problem: north star = C simplicity + Rust safety, balanced (ROADMAP head, spec §1 rule 11). Since R4 the feature
count grew fast; `src/checker.cpp` is ~18k lines, `src/borrowing.cpp` ~7k. Audit before G1 Rhift locks patterns in.
Builds on `simplicity-review.md` (L / R4b / GE review, D-C200-D-C225: its cuts are not repeated here). Snapshot: main
52166a23, 2026-11-24. Cuts / merges below = proposals, marked **user call**; no code changed.

## SA.1 Concept inventory

Method (same as `simplicity-review.md` §4): one row = one form or rule a learner must hold to read real code.
Landed = on main. Sources: `docs/manual/` chapter headings (23 chapters, 153 sections), spec §1-§21 headings,
manual ch. 13 code index, `src/parser.cpp` `reserved_word` (45 reserved + 14 contextual words).
C / Rust / Zig columns = **estimates** by the same method (C17, Rust stable 2024 edition, Zig 0.13), +-20%.

| Group | Crux landed | Crux items | C est. | Rust est. | Zig est. |
|---|---|---|---|---|---|
| lexical + literals | 8 | `'c'`, `b'x'`, `"..."`, `"""` raw, `$"..."`, `b"..."`, `c"..."` / `w"..."`, comments + numeric forms | 5 | 8 | 6 |
| declarations | 12 | module, import + re-export, `pub`, `let` / `var`, `const`, `type`, `distinct`, `fn`, `fn T.m`, receivers, `=>` bodies, `test` | 6 | 12 | 9 |
| control + patterns | 13 | if, while, C-for, range-for + `a..b` / `a..=b`, `xs[a..b]`, labels, break / continue, match, guards, range pats, `if let`, `discard`, `never` | 8 | 16 | 10 |
| data types | 20 | ints (to 128), floats, bool, char, `T[N]`, Slice / SliceMut, StringView, String, `T?`, struct, enum + payloads, `ref struct`, `linear struct`, `c struct` / `union` / `enum` / `opaque`, `T*` / `const T*`, `T*?`, `own T` | 9 | 14 | 14 |
| ownership + borrowing | 13 | copy vs move, explicit `move`, partial moves, `&` / `&mut`, loans end at last use, no-outlive, `from a`, `from a, b`, `from self.field`, ref-struct one-scope, `new` + allocator, `drop fn`, `defer` + exit order | 3 | 14 | 4 |
| errors | 9 | `fails E`, must-handle, `try`, ok / err, map errors, `wraps`, panic, `assert`, `static_assert` | 3 | 9 | 7 |
| generics + interfaces | 15 | generics, bounds, `struct T impl I`, `fn T.I.m`, assoc types, `Self`, receiver-less fns, ops interfaces, `&I`, object safety, Copy / Plain markers, Share / Transfer, `unsafe interface` / `impl unsafe`, sealed std methods, bounded members | 1 | 17 | 6 |
| closures | 9 | `fn(A): R`, literal, inferred `&` / `&mut` capture, `[move x]`, Fn / FnMut / FnOnce, `F: Fn` bound, `&Fn` / `&mut FnMut`, `own Fn`, fn-ptr -> `&Fn` thunk | 1 | 8 | 1 |
| unsafe + raw + layout | 13 | `unsafe` blocks / fns, raw ptrs, provenance ops, read / write, raw alloc + `AllocRef`, `Uninit`, Plain byte ops, bitcast / transmute, views from raw parts, size / align / offset_of, `@layout` packed / align, bits, gpu | 3 | 10 | 8 |
| C interop | 7 | `extern C fn`, `export C fn`, `extern C fn` ptr, `extern C let` / `var`, `@link`, `crux bind-c`, C scalars | 0 | 6 | 5 |
| compile time + build | 4 | `@target`, `@build::embed`, `@codegen` / `inline`, `--target` capabilities | 4 | 6 | 5 |
| concurrency | 6 | `Atomic<T>`, orderings + `_explicit`, fences, `InteriorMut`, `Cell`, threads + `Builder` | 2 | 9 | 4 |
| **total** | **129** | | **~45** | **~129** | **~79** |

Specified, not built (~16): `errdefer`, tuples + destructuring (L2), default bodies (L7), or / slice patterns,
`ref enum`, phantom params, assoc consts, `const fn`, reflect, async, Store / Handle, Shared / Weak, Mutex / Once /
MainThread, collection literals, `Flags<E>`, statics. Target total ~145 (matches the earlier ~149 forecast).

Reading:
- Crux = Rust-sized already (129 vs ~129 est.), not C-sized. Gap vs Rust is distribution, not size: fewer generics /
  trait concepts, more data-type forms (C interop) and more ownership forms (5 small borrow notations vs `'a`).
- Biggest C gaps: generics + interfaces (+14), closures (+8), ownership (+10). Those buy safety; the audit targets
  repeats and hard-coded names, not the safety core.
- Zig is the honest benchmark for "C simplicity with modern tools": ~79. Crux reaches Zig size only by dropping
  safety, so goal = no growth beyond ~145 and every new row retires one (D-C222 ledger).

Error codes (manual ch. 13 index, 113 codes): E00 lexical 10, E01 names / modules / targets / params 22, E02 borrow 8,
E03 errors + match 9, E04 interfaces 11, E05 const 1, E06 C 12, E07 doc checks 6, E08 systems 25, E09 limits +
labels 6, E90 tool 3. Users learn 11 families, not 113 codes. Rust ~500 live E-codes (est.); C / Zig have none.
Smells: `E0102` carries 7 meanings (type, ops, 5 closure forms) and `E0104` 4; `E0115` (legacy `.crn`), `E0701`
(legacy `impl` block), `E0843` (retired) are compat debt under the no-compat rule; `E0901` / `E0902` ("not yet" /
"cannot prove") leak staging into user code.

## SA.2 Special cases the checker knows

Source: string literals compared in `src/checker.cpp`, `src/borrowing.cpp`, `src/crux.hpp`, `src/lowering/abi.cpp`.
Verdict: **J** = justified exception (why), **G** = general rule possible (what), **IP** = in progress.

| # | Special case (module / name) | Where | Verdict |
|---|---|---|---|
| 1 | `StringView`: literal type, ~25 `string_view()` sites, `bytes` / `byte_len` / `slice` accessors, `s[a..b]`, `from_utf8_unchecked` unsafe, import hint | crux.hpp `string_view_name`, checker, borrowing, lowering | **IP** lane A "StringView to std source" slice 2-3: std `ref struct` + lang-item hook (literal type + UTF-8 ctor = **J**, rest -> std source) |
| 2 | `CStr` / `WStr`: `c"..."` / `w"..."` type, `ptr` / `len` / `bytes` / `units` accessors built in | crux.hpp `cstr_name`, checker R6a.9f | **G** -> done SA.5 (D785): std `ref struct`s in `std::ffi::cstr` + literal lang items |
| 3 | `Arena.create` / `try_create` fresh loan (`std.arena`) | checker `fresh_loan`, borrowing D838 | **J** for now: audited sealed list (spec §6), no safe general rule without a new signature notation; revisit if a 2nd user (Rhift arena, R4-5) appears |
| 4 | `memory::replace` store-through (`std.memory.core`) | checker `store_through`, D775 | **G** candidate: same shape as `swap` / `Cell.replace`; a general "store into `&mut` param takes the value's loans" rule would cover all three. **user call** (borrow-rule change) |
| 5 | Sealed std methods on built-ins: owners `Slice`, `SliceMut`, numerics, `StringView`; built-in names `len` / `slice` / `as_ptr` / `as_mut_ptr`, `bytes` / `byte_len` | checker `sealed_owner`, `view_builtins`, `text_builtins` | **J**: built-ins have no owning module, std = owner (coherence, rule 11 f). Name sets shrink to zero once accessors are std source (#1, #2) |
| 6 | `Cell.get` needs Copy `T` (`std.cell`) | checker `f.name == "Cell.get"` | **G**: bounded member `fn Cell<T: Copy>.get` (bounded members landed R5c.1) -> delete name check |
| 7 | `description(self: &Self): StringView` format hook (D851); `std.string.String` text holes | checker format lowering | **G**: one std interface (e.g. `fmt::Describe`) for both; name-match = duck typing, two text paths |
| 8 | `print` / `println` / `eprint` / `eprintln` of `$"..."` (`std.io`) | checker interpolation rewrite | **G**: key on the callee's handler parameter type (string-format handlers), not the 4 names |
| 9 | `std::memory` intrinsics: `size_of` / `align_of` / `offset_of`, `transmute` / `bitcast`, `uninit_value`, `forget`, ptr ops (`add` `sub` `offset` `wrapping_*` `diff`, `read*` `write*`, provenance) | checker `is_memory_module` + name lists, crux.hpp | **G**: one `@builtin` marker on the std declaration; checker keys on the marker, LSP / doc reach real source. Semantics stay compiler-provided (**J** for the bodies) |
| 10 | `Uninit` (never Plain; `Uninit.write` of Linear needs unsafe, D589) | checker | **J**: maybe-uninit primitive (Rust `MaybeUninit` = lang item too); move the write rule to `@builtin` marker with #9 |
| 11 | `InteriorMut` (mutable behind `&`, not Share) | checker | **J**: the one unsafe-cell primitive (spec §6); every other interior-mut type is std code on it |
| 12 | `Atomic<T>` + `MemoryOrder` (`std.atomic`): width check E0860, order check E0861 | checker `is_atomic_module` | **J** now: needs target facts + constant args; **G** later via `const fn` + `static_assert` in std (after L-7) |
| 13 | ops interfaces `Add` .. `Shr`, `BitNot`, `Neg`, `Eq`, `Order`, `Index`, `IndexMut`, `Range`, `RangeInclusive` (`std.ops`) | checker operator table | **J**: operator lang items (fixed syntax -> fixed interface), same as Rust / C# |
| 14 | markers `Copy`, `Plain`, `Share`, `Transfer` | checker bound check | **J**: structural facts only the compiler can compute (auto traits) |
| 15 | `Fn` / `FnMut` / `FnOnce` | checker closures | **J**: closure types are anonymous; call interfaces must be built in |
| 16 | `Result`, `void`, `Self`, `never`, `bool`, `char`, int / float names | checker reserved names | **J**: core types |
| 17 | `std.env` -> args hook, `std.io` -> ignore SIGPIPE | `src/lowering/abi.cpp` | **J**: pay-for-what-you-use runtime opt-in by import; **G** option `@runtime::` hook annotation on the std module (spec §16) |
| 18 | `crux_rt_*` names in shipped std | checker runtime hooks | **J**: freestanding runtime hooks (spec §16) |
| 19 | `Vec` / `Box` / `Option` hints | checker diagnostics | **J**: help text only, no semantics |

Count: 19 special cases. **J** 11, **G** 6 (#2, #4, #6, #7, #8, #9), **IP** 1 (#1), mixed 1 (#10 rides on #9).
After #1 + G rows: compiler names only lang items (literal types, operators, markers, Fn family, unsafe-cell,
maybe-uninit, atomics) = Rust's lang-item set, no std method names.

## SA.3 Rule 11 filter: features added since R4

Rule 11 tests: (a) no hidden alloc, (b) freestanding, (c) C-writable lowering, (d) visible cost, (e) what you see
runs, (f) one obvious way, (g) worth its complexity. Verdict: keep / merge / cut; merge + cut = **user call**.

| Feature | Verdict | Reason |
|---|---|---|
| generics (monomorphized) | keep | core; passes a-g |
| `ref struct` | keep | replaces named lifetimes; one scope rule |
| `=>` bodies | keep | exactly `{ return e; }` (f: formatter keeps both, fine as sugar of one form) |
| `wraps` | keep | one-step error wrap, no hidden alloc |
| ops interfaces (R4c) | keep | lang items, visible at the type |
| receiver-less interface fns | keep | Rhift need, plain static dispatch |
| `from a, b` (R4-14) | keep, freeze | last borrow notation (simplicity-review §4); new needs -> handles |
| `&Interface` | keep | vtable = C struct of fn ptrs (c) |
| closures + inferred captures | keep | anonymous struct, no alloc (a, c) |
| Fn / FnMut / FnOnce | keep | = the 3 receiver forms `&` / `&mut` / by value; teach as one rule |
| `&Fn` / `&mut FnMut` | merge (docs) | is `&I` for a call interface, not a new concept; manual ch. 18 teaches it under `&I` |
| `own Fn` | keep | stored callback; `new` makes the alloc visible (a, d) |
| fn-ptr -> `&Fn` thunk | merge (**user call**) | restate as "`fn(A): R` conforms to `Fn(A): R`"; drops a conversion rule for a conformance |
| `[move x]` | keep | only explicit capture form (e) |
| `params` (variadics) | merge (**user call**) | with R5d collection literals `f(&[a, b])` = second way (f); keep only if literal noise is judged worse |
| `unsafe interface` + `impl unsafe` | keep | same concept as `impl unsafe Share`: teach one "unsafe conformance" rule |
| `linear` | keep | data-loss cases; partly staged (arrays E0901) |
| `errdefer` (specified, unbuilt) | cut (**user call**) | 4th cleanup form (defer, drop, linear); D-C212 already shrank it to copyable args; a linear guard or `defer` + flag covers it; cost 0 (unbuilt) |
| `defer` | keep | C-writable (c), visible |
| sealed std methods | keep, shrink | coherence for built-ins; built-in accessor name sets -> std source (SA.2 #5) |
| bounded members (R5c.1) | keep | removes special cases (SA.2 #6) |
| Share / Transfer | keep | Send / Sync with clearer names; freestanding |
| `Cell` + `InteriorMut` | keep | one primitive + one std type (D-C215) |
| Atomic `_explicit` forms | keep | C11 mirror; default SeqCst safe |
| `test` decls | keep | no runtime in non-test builds (b) |
| `@build::embed` | keep | annotation namespace, bounded (security review done) |
| labeled break / continue | keep | C-writable goto subset |
| match guards + range patterns | keep | E0313 keeps guards pure (e) |
| `c"..."` / `w"..."` / `b"..."` | keep | static data, `.ptr()` at the C edge (d) |
| `$"..."` + `"""` | keep | handler lowering, alloc only via `String` (a) |
| qualified `fn T.I.m` defs | keep | SA.2b lint steers to `fn T.m` |
| legacy `.crn` (E0115), legacy `impl` block (E0701) | cut (**user call**) | compat code under the no-compat rule; 2 codes + parser paths |
| `print` name-keyed interpolation | merge | -> handler type (SA.2 #8), no user-visible change |

Tally (33 rows): keep 27, merge 4 (thunk + `params` = user calls; `&Fn` docs, print internal), cut 2 rows /
3 features (`errdefer`, `.crn`, `impl` block; all user calls).

## Top 5 recommendations (simplicity gain vs cost)

| Rank | Action | Gain | Cost |
|---|---|---|---|
| 1 | Finish StringView to std (IP), then same template for `CStr` / `WStr` (SA.2 #1-#2, #5) | ~55 + ~15 (est.) compiler sites gone, LSP def reaches source, sealed name sets empty | budgeted (lane A); CStr ~1 step |
| 2 | Name checks -> declarations: `fn Cell<T: Copy>.get`, `@builtin` marker for `std::memory` intrinsics, handler-typed print, one `Describe` interface (SA.2 #6-#9) | compiler knows lang items only; 5 name lists gone | 2-3 steps, no user-visible change except `Describe` |
| 3 | Cut `errdefer` (**user call**) | cleanup 4 -> 3 forms, 1 keyword, spec §9 shorter | ~0 (unbuilt); spec + grammar edit |
| 4 | Teaching merges: `&Fn` under `&I`, fn ptr conforms to `Fn`, one "unsafe conformance" rule, Fn family = receiver forms (SA.3) | ~4 taught concepts fewer, ch. 18 shorter | docs + one checker restatement (thunk) |
| 5 | Cut legacy `.crn` + `impl`-block paths, retire `E0843` row; split overloaded `E0102` closure meanings into one closure code (**user call**) | 3 codes fewer, clearer messages | 1 step; tests re-pinned |

Watch: `params` vs collection literals (decide at R5d step 0), `memory::replace` general store rule (needs
borrow design), `Arena.create` sealed list (revisit at R4-5).

## Calls (lane C, SA.7-SA.11)

- D-C304 (SA.7) `Describe` lives in `std::fmt` (`interface Describe { fn description(self: &Self): StringView; }`);
  `String` (new `String.description` = `view()`) and `io::Error` conform; `std::string` now imports `std::fmt`.
  Holes match by conformance only: a bare `description` method is E0102 / E0107. Holes do not peel `&T` (as
  before). A `Describe` hole with a format spec is E0125 (was E0102 for user types).
- SA.9 (no new D): restatement only, behavior unchanged. `checker.cpp` `fn_conformance` is the one source of a
  concrete type's call-interface conformance (closure by body, native fn pointer = `Fn`); `meets_fn_bound` and
  `fn_argument_signature` read it. The `&p` -> `&Fn` lowering keeps its pointer thunk (Backend::fn_pointer_thunk)
  as that conformance's vtable. Spec §11 / manual ch. 14 + 18 teach `&Fn` as `&I`, one unsafe-conformance rule.
- D-C305 (SA.11) `impl I for T { .. }` / `unsafe impl I for T` = plain parse error `E0003` at the item fallback,
  with one note naming `struct T impl I` / `T impl I;` / `impl unsafe I` (agent DX kept, no skip path, no own
  code). `impl` stays reserved. A stray `.crn` beside a `.cx` is now simply ignored by the loader (no probe, no
  E0115). Update (lead call, SA.8 branch): `crux migrate` (`.crn` -> `.cx` rename + `cairn.*` manifest / lock
  reading) cut too -> legacy gone entirely; pre-rename projects are not read (no migration command).
- D-C307 (SA.8) `errdefer` cut (user approved): grammar `defer_stmt = "defer" call_expression ";"` only.
  `errdefer f();` stays a plain parse `E0003` (the ident `errdefer` then a missing `;`) with one AX note naming
  the three replacements (owner `drop`, `defer` checking a success flag, `linear` guard); no own code, the word
  is not reserved.
- D-C306 (SA.11) Closure split code = new `E0423` "call-interface conformance" (next free in the interface
  block E0412-E0422): closure kind / signature vs `&Fn` / `&mut FnMut` / `own Fn..` / `fn(A): R`, `extern C fn`
  as `&Fn`, `new fn` of a non-capturing literal, `FnMut` / `FnOnce`-bounded `F` called through `&F`. Plain
  type mismatches stay `E0102`.

## Implementation notes

- SA.7: `checker.cpp` hole lowering asks `satisfies(type, fmt::Describe)` (`describe_interface()`, beside
  `handler_marker()`); the `std.string.String` name check and the D851 method-name scan are gone. Fix found on
  the way: `signature_matches` read a requirement's written `StringView` result unresolved (no borrow), so any
  impl of a requirement returning a ref struct failed E0413; it now resolves requirement parts (test
  `test_requirement_ref_struct_result_borrows_self`).
- SA.11: parser E0701 skip path + its recover() arm gone (impl items hit the E0003 fallback, recover() resumes
  at the next item: one E0003 per block). modules.cpp: `extension`, `counterpart()`, the counterpart probes and
  both E0115 sites gone (module path = `.cx`). checker.cpp: 13 closure sites E0102 -> E0423. Manual ch. 13:
  E0701 section -> E0423 explainer, rows E0115 / E0701 / E0843 dropped, E0102 row trimmed; spec rows match.
  Tests re-pinned: 19 closure cases -> E0423, impl / is1 / recovery / foreign-notes -> E0003, LSP legacy impl
  -> `E0003` x2, stray `.crn` = no rebuild (input manifest, project decide, LSP incremental fallback removed).
- D-C305 follow-up: project.cpp `migrate()` + legacy entry / counterpart / lock-metadata paths, project.hpp
  `LegacyFormat` / `MigrateFault`, the `migrate` command + capabilities entry, LSP legacy root stamps and ~33
  migration tests gone; spec / TOOLCHAIN / README say there is no migration command.
- SA.8: the compiler never parsed `errdefer` (only spec §9 + grammar named it); the cut = spec §9 / grammar /
  agent guide / manual line + parser `foreign_token_note` (`errdefer` before the missing `;`) + a row in
  `test_foreign_spelling_notes`. fmt-cx tables have no `errdefer` entry (nothing to mirror).
