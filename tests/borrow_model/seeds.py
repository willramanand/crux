"""Hand cases + adversarial seeds for the reference borrow model (D108).

model_cases(): (name, Program, expected model verdict) -- the model's own regression tests.
compiler_seeds(): (id, Crux text, catalogue target) -- K1-K8 from generics-borrowing.md
"Adversarial catalogue", run through cruxc so today's verdicts are on record
(r4-foundations.md Notes a2). K-seeds inside the core subset are written in the model AST and
rendered; K7 / K8 fall outside it (no generic / nested reference types) and are raw text.
"""

from __future__ import annotations

from gen import I32M, I32S, ITS, render
from model import Func, Program

LIT = ("lit", 1)
NEW = ("new",)


def f(*body):
    return Func("f", [], None, list(body))


def g(pk, qk, *body):
    return Func("g", [("p", pk), ("q", qk)], pk, list(body), "p")


def gu(pk, qk, *body):
    """`g` with `from p, q` (R4-14 union)."""
    return Func("g", [("p", pk), ("q", qk)], pk, list(body), ("p", "q"))


def prog(*funcs):
    return Program(list(funcs))


def n(name):
    return ("decl", name, "int", LIT)


def x(name):
    return ("decl", name, "own", NEW)


def ref(name, t, e):
    return ("decl", name, t, e)


def rd(name, place):
    return ("decl", name, "int", ("read", place))


def bor(mut, place):
    return ("borrow", mut, place)


V, FLD, DEREF = (lambda a: ("var", a)), (lambda a, b: ("field", a, b)), (lambda a: ("deref", a))

# Adversarial catalogue seeds in the model subset: id -> (Program, target accept?).
K = {
    # K1 NLL 1: loan past its last use, then a conflicting write.
    "K1": (prog(f(x("x1"), ref("r1", I32S, bor(False, FLD("x1", "a"))), rd("v1", DEREF("r1")),
                  ("assign", FLD("x1", "a"), LIT), ("bump", bor(True, FLD("x1", "a"))))), True),
    # K2 NLL 2 (P2 bump): loan made in the arm, the arm returns, mutation after.
    "K2": (prog(g(I32M, I32S, ("if", [ref("r1", I32M, bor(True, DEREF("p"))), ("return", ("mover", "r1"))], None),
                  ("assign", DEREF("p"), LIT), ("return", ("mover", "p"))), f()), True),
    # K3 NLL 3 / Polonius: loan made before the branch, returned in one arm, mutation after.
    "K3": (prog(g(I32M, I32S, ref("r1", I32M, bor(True, DEREF("p"))), ("if", [("return", ("mover", "r1"))], None),
                  ("assign", DEREF("p"), LIT), ("return", ("mover", "p"))), f()), True),
    # K4 NLL 4: `&mut` cursor reassigned from its own reborrow in a loop.
    "K4": (prog(f(n("n1"), ref("r1", I32M, bor(True, V("n1"))),
                  ("while", [ref("r2", I32M, bor(True, DEREF("r1"))), ("assign_ref", "r1", ("mover", "r2"))]),
                  ("assign", DEREF("r1"), LIT))), True),
    # K5 Polonius loop: get-or-advance cursor returned from inside the loop.
    "K5": (prog(g(I32M, I32S, ref("r1", I32M, bor(True, DEREF("p"))),
                  ("while", [("if", [("return", ("mover", "r1"))], None),
                             ("assign_ref", "r1", bor(True, DEREF("r1")))]),
                  ("return", ("mover", "r1"))), f()), True),
    # K6 two-phase `v.push(v.byte_len())`: an exclusive argument then a read of the same place.
    "K6": (prog(g(I32M, I32S, ("return", ("mover", "p"))),
                f(n("n1"), ref("r1", I32M, ("g", bor(True, V("n1")), bor(False, V("n1")))))), False),
}

# R4-14 `from p, q` (D-C246): the result may point into either listed input, so the call keeps
# both arguments' loans; the body may return either source. id -> (Program, accept?).
PICK_S = ("if", [("return", ("copy", "q"))], None), ("return", ("copy", "p"))
PICK_M = ("if", [("return", ("mover", "q"))], None), ("return", ("mover", "p"))
CALL_S = ref("r1", I32S, ("g", bor(False, V("n1")), bor(False, V("n2"))))
CALL_M = ref("r1", I32M, ("g", bor(True, V("n1")), bor(True, V("n2"))))
U = {
    # Writing the second source while the result lives kills the result.
    "U1": (prog(gu(I32S, I32S, *PICK_S), f(n("n1"), n("n2"), CALL_S, ("assign", V("n2"), LIT),
                                            rd("v1", DEREF("r1")))), False),
    # ... and the first source.
    "U2": (prog(gu(I32S, I32S, *PICK_S), f(n("n1"), n("n2"), CALL_S, ("assign", V("n1"), LIT),
                                            rd("v1", DEREF("r1")))), False),
    # Both loans end at the result's last use.
    "U3": (prog(gu(I32S, I32S, *PICK_S), f(n("n1"), n("n2"), CALL_S, rd("v1", DEREF("r1")),
                                            ("assign", V("n1"), LIT), ("assign", V("n2"), LIT))), True),
    # `&mut` union: a read of either source under the live result.
    "U4": (prog(gu(I32M, I32M, *PICK_M), f(n("n1"), n("n2"), CALL_M, rd("v1", V("n2")),
                                            ("assign", DEREF("r1"), LIT))), False),
    "U5": (prog(gu(I32M, I32M, *PICK_M), f(n("n1"), n("n2"), CALL_M, ("assign", DEREF("r1"), LIT),
                                            rd("v1", V("n1")), rd("v2", V("n2")))), True),
    # A shared input listed beside a `&mut` result is not kept (D-C246).
    "U6": (prog(gu(I32M, I32S, ("return", ("mover", "p"))),
                f(n("n1"), n("n2"), ref("r1", I32M, ("g", bor(True, V("n1")), bor(False, V("n2")))),
                  ("assign", V("n2"), LIT), ("assign", DEREF("r1"), LIT))), True),
    # The body may not return a local under a union contract.
    "U7": (prog(gu(I32S, I32S, n("n1"), ("return", bor(False, V("n1")))), f()), False),
    # Either source of an `if` join reaches the result.
    "U8": (prog(gu(I32S, I32S, *PICK_S), f(n("n1"), n("n2"), n("n3"),
                                            ref("r1", I32S, ("g", bor(False, V("n3")), bor(False, V("n2")))),
                                            ("if", [("assign_ref", "r1", ("g", bor(False, V("n1")),
                                                                          bor(False, V("n3"))))], None),
                                            ("assign", V("n2"), LIT), rd("v1", DEREF("r1")))), False),
}

# R4d d3 slice 7 (D746, D751): closure capture loans. A borrowing closure holds `&` / `&mut` on
# its capture until its last call; `[move x]` moves x in. id -> (Program, accept?).
CLO_S = ("decl", "k1", ("&", "fn"), ("closure", False, V("n1")))
CLO_M = ("decl", "k1", ("&mut", "fn"), ("closure", True, V("n1")))
CLO_X = ("decl", "k1", ("&", "fn"), ("closure", False, ("whole", "x1")))
CALL_S1, CALL_M1 = ("callc", "k1", "fn"), ("callc", "k1", "mut")
L = {
    # Writing a shared capture before the last call.
    "L1": (prog(f(n("n1"), CLO_S, ("assign", V("n1"), LIT), CALL_S1)), False),
    # ... after the last call is fine.
    "L2": (prog(f(n("n1"), CLO_S, CALL_S1, ("assign", V("n1"), LIT))), True),
    # Reading an FnMut capture while the closure lives.
    "L3": (prog(f(n("n1"), CLO_M, rd("v1", V("n1")), CALL_M1)), False),
    # Loop-carried: the write in the loop body precedes the next iteration's call.
    "L4": (prog(f(n("n1"), CLO_S, ("while", [CALL_S1, ("assign", V("n1"), LIT)]))), False),
    # Moving the captured owner before the call.
    "L5": (prog(f(x("x1"), CLO_X, ("take", "x1"), CALL_S1)), False),
    # `[move x]`: x is gone, the closure stays callable.
    "L6": (prog(f(x("x1"), ("decl", "k1", "mclo", ("move", "x1")), ("take", "x1"),
                  ("callc", "k1", "move"))), False),
    "L7": (prog(f(x("x1"), ("decl", "k1", "mclo", ("move", "x1")), ("assign_own", "x1", NEW),
                  ("callc", "k1", "move"), ("callc", "k1", "move"))), True),
    # A shared closure and a shared borrow coexist; an FnMut one excludes it.
    "L8": (prog(f(n("n1"), CLO_S, ref("r1", I32S, bor(False, V("n1"))), CALL_S1,
                  rd("v1", DEREF("r1")))), True),
    "L9": (prog(f(n("n1"), CLO_M, ref("r1", I32S, bor(False, V("n1"))), CALL_M1,
                  rd("v1", DEREF("r1")))), False),
}

VIEW = ("&mut", "View")


def fw(params, *body):
    """`f` with a `w: &mut View` parameter (DF.2) plus `params`."""
    return Func("f", [("w", VIEW), *params], None, list(body))


ST = {
    # DF.2 (D128): same-loan store through `&mut View`; every reject is the model's 'escape'.
    "S1": (prog(fw([], ("store_through", "w", ("viewof", "w")))), True),
    "S2": (prog(fw([], n("n1"), ("store_through", "w", bor(False, V("n1"))))), False),
    "S3": (prog(fw([], ref("r1", I32S, ("viewof", "w")), n("n1"),
                   ("store_through", "w", ("copy", "r1")))), True),
    "S4": (prog(fw([("q", I32S)], ("store_through", "w", ("copy", "q")))), False),
    "S5": (prog(fw([], n("n1"), ref("r1", I32S, ("viewof", "w")),
                   ("if", [("assign_ref", "r1", bor(False, V("n1")))], None),
                   ("store_through", "w", ("copy", "r1")))), False),
}

MVIEW = ("&mut", "MView")


def fm(*body):
    """`f` with an `x: &mut MView` parameter (DF.2b move-restore)."""
    return Func("f", [("x", MVIEW)], None, list(body))


MR = {
    # DF.2b (D759): `x.m = move x.m;` through `&mut MView`; a reborrow of `*x.m` live across it
    # is killed (the moved view takes over its referent): the model's 'invalid-ref'.
    "M1": (prog(fm(("move_restore", "x"))), True),
    "M2": (prog(fm(ref("r1", I32M, ("mviewof", "x")), ("bump", ("copy", "r1")),
                   ("move_restore", "x"))), True),
    "M3": (prog(fm(ref("r1", I32M, ("mviewof", "x")), ("move_restore", "x"),
                   ("bump", ("copy", "r1")))), False),
    "M4": (prog(fm(("while", [("move_restore", "x"), ("bump", ("mviewof", "x"))]))), True),
}

RAW = {
    # K7 rust#25860: implied bounds + fn-pointer variance. Needs generics / fn types (none today).
    "K7": ("module k7;\nfn pick<T>(a: T): T { return a; }\nfn main() { }\n",
           "cannot arise (D126, D128): no generic / fn-pointer types"),
    # K8 `&mut` invariance / store-through.
    "K8": ("module k8;\nfn f(x: &mut &i32, y: &i32) { *x = y; }\nfn main() { }\n", "E0204 (D128)"),
    # K20 dropck (D763): a ref struct with a destructor uses its loan when dropped at scope end,
    # so `n = 2` while g lives conflicts; the generic `<ref T>` instance holds it the same way.
    "K20": ("module k20;\nref struct G { b: &i32; }\ndrop fn G(self: &mut G) { }\n"
            "ref struct H<ref T> { t: T; }\n"
            "fn f() { var n = 1; let g = G { b: &n }; n = 2; }\n"
            "fn h() { var n = 1; let k = H<G> { t: G { b: &n } }; n = 2; }\n"
            "fn main() { }\n", "E0202 (D763)"),
}

# R4-5c fix 1 (hardening-debt.md, HX2): a write through `**r` (`r: &mut &mut i32`) while a shared
# reborrow `&*r` is live. Rust refuses (the `&&mut` view reads through `**s`); cruxc accepts, on
# plain code (RR1, pre-existing) and through `arena.create(&mut x)` (RR2, reachable since 3a).
# RR3 control: the shared view taken straight at the inner place (`&**r`) is E0202.
RAW["RR1"] = ("module rr1;\nfn main() { var x: i32 = 1; var p = &mut x; let r = &mut p; "
              "let s = &*r; **r = 4; let v = **s; }\n",
              "reject: E0202 (Rust); accepted today (debt HX2)")
RAW["RR2"] = ("module rr2;\nimport std::memory::arena::Arena;\nimport std::memory::AllocRef;\n"
              "fn main() { let arena = Arena.new(AllocRef.heap()); var x: i32 = 1; let r = arena.create(&mut x); let s = &*r; **r = 4; let v = **s; }\n",
              "reject: E0202 (Rust); accepted today (debt HX2)")
RAW["RR3"] = ("module rr3;\nfn main() { var x: i32 = 1; var p = &mut x; let r = &mut p; "
              "let s = &**r; **r = 4; let v = *s; }\n", "reject: E0202")

# DF.3c slice 4 (K16, D124): items `from self.rest` of an exclusive `SliceMut` field. K16c: split
# items (move-out + split) are disjoint, so two live items and an owner write after them; K16b /
# K16d: an impl returning a borrow of the field (exclusive, or shared from `&ItemsMut`) = E0204.
K16_HEAD = ("module {m};\nimport std::slice;\nref struct ItemsMut {{ rest: SliceMut<i32>; }}\n")
K16_NEXT = ("fn ItemsMut.next(self: &mut ItemsMut): &mut i32? from self.rest {\n"
            "    if (self.rest.len() == 0) { return null; }\n"
            "    let s = slice::split_first_mut<i32>(move self.rest);\n"
            "    self.rest = move s.rest;\n    return move s.first;\n}\n")
RAW["K16b"] = (K16_HEAD.format(m="k16b") +
               "fn ItemsMut.next(self: &mut ItemsMut): &mut i32? from self.rest {\n"
               "    if (self.rest.len() == 0) { return null; }\n    return &mut self.rest[0];\n}\n"
               "fn main() { }\n", "E0204 (D124)")
RAW["K16c"] = (K16_HEAD.format(m="k16c") + K16_NEXT +
               "fn main() { var xs: i32[2] = [1, 2]; var it: ItemsMut = { rest: &mut xs };\n"
               "    let a = it.next(); let b = it.next();\n"
               "    if let x = move a { if let y = move b { *x += 1; *y += 1; } }\n"
               "    xs[0] = 3; }\n", "accept (D124)")
RAW["K16c2"] = (K16_HEAD.format(m="k16c2") + K16_NEXT +
                "fn main() { var xs: i32[2] = [1, 2]; var it: ItemsMut = { rest: &mut xs };\n"
                "    let a = it.next(); xs[0] = 3;\n    if let x = move a { *x += 1; } }\n",
                "E0202 (D124)")
RAW["K16d"] = (K16_HEAD.format(m="k16d") + K16_NEXT +
               "fn ItemsMut.peek(self: &ItemsMut): &i32? from self.rest {\n"
               "    if (self.rest.len() == 0) { return null; }\n    return &self.rest[0];\n}\n"
               "fn main() { var xs: i32[2] = [1, 2]; var it: ItemsMut = { rest: &mut xs };\n"
               "    let p = it.peek(); if let a = it.next() { *a += 1; }\n"
               "    if let q = p { discard *q; } }\n", "E0204 (D124)")

# R5.6a (D838): sealed fresh loans. `Arena.create` (`&self -> &mut T`) results are disjoint places
# under a shared loan on the arena that every result keeps live. id -> (main body, target).
# R5.6a (D838): sealed fresh loans (`Arena.create`).
# GE.2 (D-C118): field-scoped method receivers (same-module fixpoint + written `.{...}` contract).
RV_WORLD = ("struct Inner { a: i32; b: i32; }\n"
            "struct World { inner: Inner; other: i32; flag: bool; }\n")
RAW["RV1"] = ("module rv1;\n" + RV_WORLD +
              "fn World.bump_a(self: &mut World) { self.inner.a += 1; }\n"
              "fn World.read_b(self: &World): i32 { return self.inner.b; }\n"
              "fn main() { var w = World { inner: { a: 1, b: 2 }, other: 3, flag: false };\n"
              "    let r = &w.inner.b; w.bump_a(); let s = *r + w.read_b(); }\n",
              "accept (GE.2 disjoint nested fields)")
RAW["RV2"] = ("module rv2;\n" + RV_WORLD +
              "fn World.bump_a(self: &mut World) { self.inner.a += 1; }\n"
              "fn main() { var w = World { inner: { a: 1, b: 2 }, other: 3, flag: false };\n"
              "    let r = &w.inner.a; w.bump_a(); let s = *r; }\n",
              "E0202 (GE.2 overlapping field)")
RAW["RV3"] = ("module rv3;\n" + RV_WORLD +
              "pub fn World.step(self: &mut World.{other}) { self.inner.a += 1; }\n"
              "fn main() { }\n",
              "E0201 (GE.2 body exceeds written view)")
RAW["RV4"] = ("module rv4;\n" + RV_WORLD +
              "pub fn World.step(self: &World.{mut other}): i32 { return self.other; }\n"
              "fn main() { }\n",
              "E0201 (GE.2 mut field in shared receiver view)")
RAW["RV5"] = ("module rv5;\n" + RV_WORLD +
              "fn World.bump_a(self: &mut World) { self.inner.a += 1; }\n"
              "fn World.step_a(self: &mut World) { self.bump_a(); }\n"
              "fn main() { var w = World { inner: { a: 1, b: 2 }, other: 3, flag: false };\n"
              "    let r = &mut w.other; w.step_a(); *r += 1; }\n",
              "accept (GE.2 fixpoint propagation)")
RAW["RV6"] = ("module rv6;\n" + RV_WORLD +
              "fn World.bump_a(self: &mut World) { self.inner.a += 1; }\n"
              "fn step(w: &mut World) { let r = &mut w.other; w.bump_a(); *r += 1; }\n"
              "fn main() { }\n",
              "accept (GE.2 reborrow through &mut W)")
RAW["RV7"] = ("module rv7;\n" + RV_WORLD +
              "fn World.read_a(self: &World): i32 { return self.inner.a; }\n"
              "fn step(w: &World): i32 { let r = &w.other; return *r + w.read_a(); }\n"
              "fn main() { }\n",
              "accept (GE.2 reborrow through &W)")

ARENA = {
    "A1": ("let a = Arena.new(AllocRef.heap()); let x = a.create(1); let y = a.create(2); "
           "*x += *y; *y += *x; let v = *x + *y;", "accept: results are disjoint"),
    "A2": ("var a = Arena.new(AllocRef.heap()); let x = a.create(1); a.reset(); let v = *x;",
           "reject: reset under a live result"),
    "A3": ("let a = Arena.new(AllocRef.heap()); let x = a.create(1); let b = move a; let v = *x;",
           "reject: move under a live result"),
    "A4": ("var o = 0; var r = &mut o; { let a = Arena.new(AllocRef.heap()); r = a.create(1); } "
           "let v = *r;", "reject: result outlives the arena"),
    "A5": ("let a = Arena.new(AllocRef.heap()); let s = &a; let x = s.create(1); let y = a.create(2); "
           "*x += *y; let z = s.create(3); *z += *x;", "accept: shared loans on the arena do not reach results"),
    "A6": ("var a = Arena.new(AllocRef.heap()); let x = a.create(1); *x += 1; a.reset();",
           "accept: the loan ends at the result's last use"),
    "A7": ("var a = Arena.new(AllocRef.heap()); let x = a.create(1); let m = &mut a; m.reset(); "
           "*x += 1;", "reject: exclusive arena loan under a live result"),
    "A8": ("let a = Arena.new(AllocRef.heap()); let x = a.create(1); let y = &mut *x; *x += 1; "
           "*y += 1;", "reject: a result is an ordinary exclusive reference"),
    # HX1.3: one call site in a loop reuses one fresh origin; each result dies in its iteration.
    "A11": ("var a = Arena.new(AllocRef.heap()); var i = 0; var s = 0; "
            "while (i < 3) { let x = a.create(i); *x += 1; s += *x; i += 1; } a.reset();",
            "accept: per-iteration results end before reset"),
}
ARENA_PRELUDE = "import std::memory::arena::Arena;\nimport std::memory::AllocRef;\n"
for _k, (_body, _target) in ARENA.items():
    RAW[_k] = (f"module {_k.lower()};\n{ARENA_PRELUDE}fn main() {{ {_body} }}\n", _target)
# The seal (spec 6 audited list): the same shape outside the shipped std is E0204.
RAW["A9"] = ("module a9;\nstruct Arena { n: i32; }\n"
             "fn Arena.create(self: &Arena, v: i32): &mut i32 { return &mut self.n; }\n"
             "fn main() { }\n", "reject: E0204 (sealed list)")
# HX1.3: an arena reached through a `from self` getter. The result is a reborrow of the getter's
# loan (no fresh-loan path), so reset under it is E0202 (A10, sound) and a second create through
# the getter is E0202 too (A10b, conservative: precision row in hardening-debt.md, HX2).
_A10_HEAD = (ARENA_PRELUDE + "struct Holder { a: Arena; }\n"
             "fn Holder.arena(self: &Holder): &Arena from self { return &self.a; }\n"
             "fn main() { var h: Holder = { a: Arena.new(AllocRef.heap()) }; let x = h.arena().create(1); ")
RAW["A10"] = (f"module a10;\n{_A10_HEAD}h.a.reset(); *x += 1; }}\n", "reject: reset under a live result")
RAW["A10b"] = (f"module a10b;\n{_A10_HEAD}let y = h.arena().create(2); *x += *y; h.a.reset(); }}\n",
               "accept (model); E0202 today: getter result is not a fresh loan")
# HX1.3 imprecision: a field overwrite of a drop-reading ref struct drops the old value with ALL the
# holder's loans (the Value has no per-field loans), so a reborrow of the sibling field `h.k`, live
# across `h.g = ..`, is E0202 (HX2 precision row in hardening-debt.md; accepted before HX1.3).
RAW["FO1"] = ("module fo1;\nref struct G { r: &mut u32; }\ndrop fn G(self: &mut G) { *self.r = *self.r + 10; }\n"
              "ref struct K { g: G; k: &mut u32; }\n"
              "fn main() { var x: u32 = 1; var y: u32 = 1; var z: u32 = 1; "
              "var h = K { g: G { r: &mut x }, k: &mut z }; let p = &mut *h.k; "
              "h.g = G { r: &mut y }; *p = 3; }\n",
              "accept (sound: p reborrows the sibling field); E0202 today: the drop uses all of h's loans")

# HX1.3 matrices (hx1-hardening.md HX1.3): shapes outside the model AST, as raw text with the
# sound verdict as target. id -> (module text, target). RS: ref struct fields + `&R` two-level
# loans; SN: store_through on nested fields / Slice / SliceMut; MS: move_restore shapes; CL:
# closure captures; SP: split items; SV: StringView loans.
RS_HEAD = ("ref struct R {{ a: &mut i32; }}\nfn get(r: &R): i32 {{ return *r.a; }}\n"
           "fn reb(p: &mut R): &mut i32 from p {{ return &mut *p.a; }}\n"
           "fn main() {{ var x: i32 = 1; var y: i32 = 2; {body} }}\n")
HX13 = {
    "RS1": ("var r = R { a: &mut x }; let rr = &r; let k = get(rr); x = 2;", "accept: rr dead"),
    "RS2": ("var r = R { a: &mut x }; let rr = &r; x = 2; let k = get(rr);",
            "reject: rr reads x through r"),
    "RS3": ("var r = R { a: &mut x }; let q = reb(&mut r); *q = 2; *r.a = 3;", "accept: q dead"),
    "RS4": ("var r = R { a: &mut x }; let q = reb(&mut r); *r.a = 3; *q = 2;",
            "reject: r.a under the live reborrow q"),
    "RS5": ("var r = R { a: &mut x }; let q = reb(&mut r); x = 5; *q = 2;",
            "reject: q carries r's loan on x (second level)"),
    "RS6": ("var r = R { a: &mut x }; let rr = &mut r; *rr.a = 4; r = R { a: &mut y }; *r.a = 1; x = 3;",
            "accept: overwrite after rr's last use"),
    "RS7": ("var r = R { a: &mut x }; let rr = &mut r; r = R { a: &mut y }; *rr.a = 4;",
            "reject: overwrite under the live rr"),
}
for _k, (_body, _target) in HX13.items():
    RAW[_k] = (f"module {_k.lower()};\n" + RS_HEAD.format(body=_body), _target)
SN_HEAD = ("import std::slice;\nref struct In { v: &i32; }\nref struct Out { i: In; }\n"
           "ref struct SV { s: Slice<i32>; }\nref struct MV { s: SliceMut<i32>; }\n"
           "ref struct MO { m: MV; n: usize; }\n")
SN = {
    "SN1": ("fn f(o: &mut Out) { o.i.v = o.i.v; }", "accept: same loan, nested field"),
    "SN2": ("fn f(o: &mut Out, y: &i32) { o.i.v = y; }", "reject: E0204 foreign loan, nested field"),
    "SN3": ("fn f(w: &mut SV) { if (w.s.len() > 0) { w.s = w.s[1..w.s.len()]; } }",
            "accept: same-loan sub-view of a Slice field"),
    "SN4": ("fn f(w: &mut SV, t: Slice<i32>) { w.s = t; }", "reject: E0204 foreign Slice"),
    "SN5": ("fn f(w: &mut MV, t: SliceMut<i32>) { w.s = move t; }", "reject: E0204 foreign SliceMut"),
    "SN6": ("fn f(o: &mut Out) { let k = o.i.v; o.i.v = k; }", "accept: same loan through a local copy"),
    "MS1": ("fn f(w: &mut MV) { let n = w.s.len(); if (n > 0) { w.s = (move w.s)[1..n]; } }",
            "accept: move-restore re-slice"),
    "MS2": ("fn f(o: &mut MO) { let n = o.n; o.m.s = (move o.m.s)[0..n]; }",
            "accept: move-restore through a nested field"),
    "MS3": ("fn f(w: &mut MV) { let p = &mut w.s[0]; w.s = move w.s; *p = 1; }",
            "reject: restore under a live element borrow"),
    "MS4": ("fn f(w: &mut MV, t: &mut MV) { w.s = move t.s; }",
            "reject: E0206 move out of another root's field"),
}
for _k, (_body, _target) in SN.items():
    RAW[_k] = (f"module {_k.lower()};\n{SN_HEAD}{_body}\nfn main() {{ }}\n", _target)
CL = {
    "CL1": ("var x: i32 = 1; let m = &mut x; var c = fn() { *m += 1; }; c(); c(); *m += 1;",
            "accept: &mut reborrow capture dead before m's use"),
    "CL2": ("var x: i32 = 1; let m = &mut x; var c = fn() { *m += 1; }; *m += 1; c();",
            "reject: m used under the closure's reborrow"),
    "CL3": ("var x: i32 = 1; let r = &x; let c = fn(): i32 => *r; let k = c(); x = 2;",
            "accept: by-copy &T capture dead"),
    "CL4": ("var x: i32 = 1; let r = &x; let c = fn(): i32 => *r; x = 2; let k = c();",
            "reject: write under a by-copy &T capture"),
    "CL5": ("var x: i32 = 1; let c = fn(): i32 { let d = fn(): i32 => x; return d(); }; x = 2; "
            "let k = c();", "reject: nested closure keeps the outer capture"),
    "CL6": ("var x: i32 = 1; let c = fn(): i32 => x; let k = ap(&c); x = 2;",
            "accept: &Fn argument dead after the call"),
    "CL7": ("var x: i32 = 1; let c = fn(): i32 => x; let h = &c; x = 2; let k = ap(h);",
            "reject: a reference to the closure keeps its loan"),
    "CL8": ("var b = Box { v: 1 }; let c = fn [move b](): i32 => b.v; let k = once(move c);",
            "accept: own FnOnce consumes the closure"),
    "CL9": ("var b = Box { v: 1 }; let c = fn [move b](): i32 => b.v; let k = once(move c); "
            "let j = once(move c);", "reject: FnOnce moved twice (E0201)"),
}
CL_HEAD = ("struct Box { v: i32; }\ndrop fn Box(self: &mut Box) { }\n"
           "fn ap(f: &Fn(): i32): i32 { return f(); }\n"
           "fn once<F: FnOnce(): i32>(f: F): i32 { return f(); }\n")
for _k, (_body, _target) in CL.items():
    RAW[_k] = (f"module {_k.lower()};\n{CL_HEAD}fn main() {{ {_body} }}\n", _target)
SPV = {
    "SP1": ("var xs: i32[3] = [1, 2, 3]; let s = slice::split_at_mut<i32>(&mut xs, 1); "
            "s.left[0] += 1; s.right[0] += 1; xs[0] = 5;", "accept: split parts dead"),
    "SP2": ("var xs: i32[3] = [1, 2, 3]; let s = slice::split_at_mut<i32>(&mut xs, 1); xs[0] = 5; "
            "s.right[0] += 1;", "reject: owner write under a live split part"),
    "SP3": ("var xs: i32[3] = [1, 2, 3]; let s = slice::split_first_mut<i32>(&mut xs); "
            "let p = move s.first; let q = move s.rest; *p += 1; q[0] += 1; *p += 1;",
            "accept: split items are disjoint"),
    "SV1": ("var t: String = String.from(\"abc\"); let v = t.view(); let n = v.byte_len(); t.push('d');",
            "accept: view dead before the push"),
    "SV2": ("var t: String = String.from(\"abc\"); let v = t.view(); t.push('d'); let n = v.byte_len();",
            "reject: push under a live view"),
    "SV3": ("var t: String = String.from(\"abc\"); var v: StringView = \"x\"; "
            "if (t.view().byte_len() > 1) { v = t.view(); } t.push('d'); let n = v.byte_len();",
            "reject: view joined from a String loan"),
}
SPV_HEAD = "import std::slice;\nimport std::string::String;\nimport std::string::StringView;\n"
for _k, (_body, _target) in SPV.items():
    RAW[_k] = (f"module {_k.lower()};\n{SPV_HEAD}fn main() {{ {_body} }}\n", _target)

# D110 partial moves (R4a.6): a local `Pair { a: own Item; b: own Item; }` in `f(c: bool)`; each case
# is a model program (pair / pfield / pwhole / take_field / assign_field) and the same body as Crux
# text, so the model's verdict and cruxc's sit side by side. id -> (model body, Crux body, accept?).
PAIR = ("decl", "p", "pair", ("newpair",))
PF, PW = (lambda f_: ("pfield", "p", f_)), ("pwhole", "p")
PM = {
    "P1": ([("take_field", "p", "a"), rd("v1", PF("b"))],
           "take(move p.a); let v = p.b.n;", True),
    "P2": ([("take_field", "p", "a"), ("take", "p")],
           "take(move p.a); eat(move p);", False),
    "P3": ([("take_field", "p", "a"), ("take_field", "p", "a")],
           "take(move p.a); take(move p.a);", False),
    "P4": ([("if", [("take_field", "p", "a")], None), rd("v1", PF("a"))],
           "if (c) { take(move p.a); } let v = p.a.n;", False),
    "P5": ([("take_field", "p", "a"), ("assign_field", "p", "a", NEW), ("take", "p")],
           "take(move p.a); p.a = new Item { n: 3 }; eat(move p);", True),
    "P6": ([("while", [("take_field", "p", "a"), ("assign_field", "p", "a", NEW)]), ("take", "p")],
           "while (c) { take(move p.a); p.a = new Item { n: 3 }; } eat(move p);", True),
    "P7": ([("while", [("take_field", "p", "a")])],
           "while (c) { take(move p.a); }", False),
    "P8": ([ref("r1", I32S, bor(False, PF("b"))), ("take_field", "p", "a"), rd("v1", DEREF("r1"))],
           "let r = &p.b; take(move p.a); let v = r.n;", True),
    "P9": ([ref("r1", I32S, bor(False, PF("a"))), ("take_field", "p", "a"), rd("v1", DEREF("r1"))],
           "let r = &p.a; take(move p.a); let v = r.n;", False),
    "P10": ([ref("r1", I32S, bor(False, PW)), ("take_field", "p", "a"), rd("v1", DEREF("r1"))],
            "let r = &p; take(move p.a); let v = r.b.n;", False),
    "P11": ([("take_field", "p", "a"), ("assign_own", "p", NEW), ("take", "p")],
            "take(move p.a); p = { a: new Item { n: 3 }, b: new Item { n: 4 } }; eat(move p);", True),
    "P12": ([("take_field", "p", "a"), ref("r1", I32S, bor(False, PW))],
            "take(move p.a); let r = &p;", False),
}


# D148 / D149 results through references (R4a.7): a local `var r: Result<i32, E>` in `f(c: bool)`;
# `fill` takes `&mut` and may store a new result. id -> (model body, Crux body, accept?).
RES, RES2 = ("decl", "r", "res", ("mkres",)), ("decl", "r2", "res", ("mkres",))
RS, RM = ("&", "res"), ("&mut", "res")
HANDLE = "match {0} {{ ok(n) => {1}n, err(_) => 0, }};"
HR, HQ = HANDLE.format("r", ""), HANDLE.format("q", "*")
RESULTS = {
    "R1": ([("handle", V("r"))], f"let v = {HR}", True),
    "R2": ([], "", False),
    "R3": ([ref("q", RS, bor(False, V("r"))), ("handle", DEREF("q"))], f"let q = &r; let v = {HQ}", True),
    "R4": ([ref("q", RS, bor(False, V("r")))], "let q = &r;", False),
    "R5": ([("handle", V("r")), ("fill", bor(True, V("r")))], f"let v = {HR} fill(&mut r);", False),
    "R6": ([("handle", V("r")), ("fill", bor(True, V("r"))), ("handle", V("r"))],
           f"let v = {HR} fill(&mut r); let w = {HR}", True),
    "R7": ([("if", [("handle", V("r"))], None)], f"if (c) {{ let v = {HR} }}", False),
    "R8": ([("if", [("handle", V("r"))], [("discard", "r")])],
           f"if (c) {{ let v = {HR} }} else {{ discard r; }}", True),
    "R9": ([("set_res", V("r")), ("handle", V("r"))], f"r = ok(2); let v = {HR}", False),
    "R10": ([("handle", V("r")), ref("q", RM, bor(True, V("r"))), ("set_res", DEREF("q")), ("handle", V("r"))],
            f"let v = {HR} let q = &mut r; *q = ok(2); let w = {HR}", True),
    "R11": ([("while", [("handle", V("r")), ("fill", bor(True, V("r")))]), ("handle", V("r"))],
            f"while (c) {{ let v = {HR} fill(&mut r); }} let w = {HR}", True),
    "R12": ([ref("q", RS, bor(False, V("r"))), ("while", [("handle", DEREF("q"))])],
            f"let q = &r; while (c) {{ let v = {HQ} }}", False),
    # Two possible referents: the model follows each path; cruxc cannot name one (E0902, D148).
    "R13": ([RES2, ref("q", RS, bor(False, V("r"))), ("if", [("assign_ref", "q", bor(False, V("r2")))], None),
             ("handle", DEREF("q")), ("discard", "r"), ("discard", "r2")],
            f"var r2: Result<i32, E> = ok(1); var q = &r; if (c) {{ q = &r2; }} let v = {HQ} discard r; discard r2;",
            True),
    # R13's shape read as `*q`, no discards: the model leaves both pending (unhandled); cruxc E0902.
    "R14": ([RES2, ref("q", RS, bor(False, V("r"))), ("if", [("assign_ref", "q", bor(False, V("r2")))], None),
             ("handle", DEREF("q"))],
            f"var r2: Result<i32, E> = ok(1); var q = &r; if (c) {{ q = &r2; }} let v = {HQ}", False),
    # A `&mut` argument to a still-pending result: the callee may overwrite it (D149).
    "R15": ([("fill", bor(True, V("r"))), ("handle", V("r"))], f"fill(&mut r); let v = {HR}", False),
}


def rm_text(sid, body):
    return (f"module {sid.lower()};\nenum E {{ bad, }}\nfn fill(o: &mut Result<i32, E>) {{ *o = ok(2); }}\n"
            f"fn f(c: bool) {{ var r: Result<i32, E> = ok(1); {body} }}\nfn main() {{ }}\n")


def pm_text(sid, body):
    return (f"module {sid.lower()};\nstruct Item {{ n: i32; }}\nstruct Pair {{ a: own Item; b: own Item; }}\n"
            "fn take(x: own Item) { }\nfn eat(x: Pair) { }\n"
            "fn f(c: bool) { var p: Pair = { a: new Item { n: 1 }, b: new Item { n: 2 } }; "
            f"{body} }}\nfn main() {{ }}\n")


# Today's cruxc verdict per K seed ("accept" or the sorted error codes), r4-foundations.md Notes a2.
# test_borrow_model.py fails on any change; the step that moves a seed (K4 / K5 accept at a4, K8 E0204
# at b6, ..) updates its entry and says why in the commit.
RECORDED = {
    "K1": "accept", "K2": "accept", "K3": "accept", "K4": "E0902", "K5": "E0902", "K6": "E0202",
    # K7: R4c c3 (D115) checks the generic body; `return a` of an opaque T needs `move`.
    # K8: DF.3b slice 3 (D765) drops the type-level `&mut &T` E0902; DF.2 same-loan store -> E0204.
    "K7": "E0205", "K8": "E0204",
    # K20: DF.3b slice 4 seed; D763 dropck use at scope end (old compiler: accept).
    "K20": "E0202",
    # R4a.6 (D110): partial moves; every reject is the model's 'moved' or a dead loan.
    "P1": "accept", "P2": "E0206", "P3": "E0201", "P4": "E0203", "P5": "accept", "P6": "accept",
    "P7": "E0203", "P8": "accept", "P9": "E0202", "P10": "E0202", "P11": "accept", "P12": "E0206",
    # R4a.7 (D148, D149): results through references; every reject is the model's 'unhandled'.
    # R13, R14 are imprecise: two possible referents (E0902). R15: `&mut` to a pending result (E0301).
    "R1": "accept", "R2": "E0301", "R3": "accept", "R4": "E0301", "R5": "E0301", "R6": "accept",
    "R7": "E0301", "R8": "accept", "R9": "E0301", "R10": "accept", "R11": "accept", "R12": "E0301",
    "R13": "E0902", "R14": "E0902", "R15": "E0301",
    # R5.6a (D838): sealed fresh loans (`Arena.create`).
    "A1": "accept", "A2": "E0202", "A3": "E0202", "A4": "E0204", "A5": "accept", "A6": "accept",
    "A7": "E0202", "A8": "E0202", "A9": "E0204", "A10": "E0202", "A10b": "E0202", "A11": "accept", "FO1": "E0202",
    # R4-5c fix 1: RR1 / RR2 accept = unsound-but-known (HX2 debt row); RR3 control refuses.
    "RR1": "accept", "RR2": "accept", "RR3": "E0202",
    # R4-14 slice 2 (D-C246): `from p, q` union; every reject is the model's 'invalid-ref' / 'escape'.
    "U1": "E0202", "U2": "E0202", "U3": "accept", "U4": "E0202", "U5": "accept", "U6": "accept",
    "U7": "E0204", "U8": "E0202",
    # R4d d3 slice 7 (D746, D751): closure capture loans; all agree with the model.
    "L1": "E0202", "L2": "accept", "L3": "E0202", "L4": "E0202", "L5": "E0202", "L6": "E0201",
    "L7": "accept", "L8": "accept", "L9": "E0202",
    # DF.2 (D128): same-loan store through `&mut View`; all agree with the model.
    "S1": "accept", "S2": "E0204", "S3": "accept", "S4": "E0204", "S5": "E0204",
    # DF.2b (D759): move-restore through `&mut MView`; all agree with the model.
    "M1": "accept", "M2": "accept", "M3": "E0202", "M4": "accept",
    # DF.3c slice 4 (D124): split items; K16b / K16d E0204 at the impl (old: accept, sound only
    # because the caller conflicted), K16c two live items (old: E0202), K16c2 owner write.
    "K16b": "E0204", "K16c": "accept", "K16c2": "E0202", "K16d": "E0204",
    # HX1.3 matrices (HX13 / SN / CL / SPV above): every verdict is the sound target.
    "RS1": "accept", "RS2": "E0202", "RS3": "accept", "RS4": "E0202", "RS5": "E0202",
    "RS6": "accept", "RS7": "E0202",
    "SN1": "accept", "SN2": "E0204", "SN3": "accept", "SN4": "E0204", "SN5": "E0204", "SN6": "accept",
    "MS1": "accept", "MS2": "accept", "MS3": "E0202", "MS4": "E0206",
    "CL1": "accept", "CL2": "E0202", "CL3": "accept", "CL4": "E0202", "CL5": "E0202",
    "CL6": "accept", "CL7": "E0202", "CL8": "accept", "CL9": "E0201",
    "SP1": "accept", "SP2": "E0202", "SP3": "accept", "SV1": "accept", "SV2": "E0202", "SV3": "E0202",
    # GE.2 (D-C118): field-scoped method receiver seeds.
    "RV1": "accept", "RV2": "E0202", "RV3": "E0201", "RV4": "E0201",
    "RV5": "accept", "RV6": "accept", "RV7": "accept",
}


def model_cases():
    cases = []
    # Basic core rules.
    cases += [
        ("disjoint fields", prog(f(x("x1"), ref("r1", I32M, bor(True, FLD("x1", "a"))),
                                   ref("r2", I32S, bor(False, FLD("x1", "b"))),
                                   ("assign", DEREF("r1"), LIT), rd("v1", DEREF("r2")))), True),
        ("read under &mut", prog(f(n("n1"), ref("r1", I32M, bor(True, V("n1"))), rd("v1", V("n1")),
                                   ("assign", DEREF("r1"), LIT))), False),
        ("dead loan", prog(f(n("n1"), ref("r1", I32S, bor(False, V("n1"))), ("assign", V("n1"), LIT))), True),
        ("move while borrowed", prog(f(x("x1"), ref("r1", I32S, bor(False, FLD("x1", "a"))),
                                       ("decl", "x2", "own", ("move", "x1")), rd("v1", DEREF("r1")))), False),
        ("use after maybe-move", prog(f(x("x1"), ("if", [("decl", "x2", "own", ("move", "x1"))], None),
                                        rd("v1", FLD("x1", "a")))), False),
        ("reinit after move", prog(f(x("x1"), ("take", "x1"), ("assign_own", "x1", NEW),
                                     rd("v1", FLD("x1", "a")))), True),
        ("escape block", prog(f(n("n1"), ref("r1", I32S, bor(False, V("n1"))),
                                ("block", [n("n2"), ("assign_ref", "r1", bor(False, V("n2")))]),
                                rd("v1", DEREF("r1")))), False),
        ("from contract", prog(f(n("n1"), n("n2"),
                                 ref("r1", I32S, ("first", bor(False, V("n1")), bor(False, V("n2")))),
                                 ("assign", V("n2"), LIT), rd("v1", DEREF("r1")))), True),
        ("from contract kill", prog(f(n("n1"), n("n2"),
                                      ref("r1", I32S, ("first", bor(False, V("n1")), bor(False, V("n2")))),
                                      ("assign", V("n1"), LIT), rd("v1", DEREF("r1")))), False),
        ("reborrow then parent", prog(f(n("n1"), ref("r1", I32M, bor(True, V("n1"))),
                                        ref("r2", I32M, bor(True, DEREF("r1"))),
                                        ("assign", DEREF("r2"), LIT), ("assign", DEREF("r1"), LIT))), True),
        ("parent under reborrow", prog(f(n("n1"), ref("r1", I32M, bor(True, V("n1"))),
                                         ref("r2", I32M, bor(True, DEREF("r1"))),
                                         ("assign", DEREF("r1"), LIT), ("assign", DEREF("r2"), LIT))), False),
        ("whole vs field", prog(f(x("x1"), ref("r1", ITS, bor(False, ("whole", "x1"))),
                                  ("assign", FLD("x1", "a"), LIT), rd("v1", ("rfield", "r1", "b")))), False),
        ("join keeps loan", prog(f(n("n1"), ref("r1", I32S, bor(False, V("n1"))),
                                   ("if", [("assign_ref", "r1", bor(False, V("n1")))], [("assign", V("n1"), LIT)]),
                                   rd("v1", DEREF("r1")))), False),
        ("loop carried kill", prog(f(n("n1"), n("n2"), ref("r1", I32S, bor(False, V("n1"))),
                                     ("while", [rd("v1", DEREF("r1")), ("assign_ref", "r1", bor(False, V("n2")))]),
                                     ("assign", V("n2"), LIT), rd("v2", DEREF("r1")))), False),
        ("loop reassign first", prog(f(n("n1"), n("n2"), ref("r1", I32S, bor(False, V("n1"))),
                                       ("while", [rd("v1", DEREF("r1")), ("assign_ref", "r1", bor(False, V("n2")))]),
                                       ("assign", V("n2"), LIT))), True),
        ("break skips kill", prog(f(n("n1"), ref("r1", I32S, bor(False, V("n1"))),
                                    ("while", [("break",)]), rd("v1", DEREF("r1")))), True),
        ("return local", prog(g(I32S, I32S, n("n1"), ("return", bor(False, V("n1")))), f()), False),
        ("return other param", prog(g(I32S, I32S, ("if", [("return", ("copy", "q"))], None),
                                      ("return", ("copy", "p"))), f()), False),
        ("return killed reborrow", prog(g(I32M, I32S, ref("r1", I32M, bor(True, DEREF("p"))),
                                          ("assign", DEREF("p"), LIT), ("return", ("mover", "r1"))), f()), False),
        ("callee result keeps loan", prog(g(I32M, I32S, ("return", ("mover", "p"))),
                                          f(n("n1"), n("n2"),
                                            ref("r1", I32M, ("g", bor(True, V("n1")), bor(False, V("n2")))),
                                            ("assign", V("n1"), LIT), ("assign", DEREF("r1"), LIT))), False),
        ("callee reborrow of var", prog(g(I32M, I32S, ("return", ("mover", "p"))),
                                        f(n("n1"), n("n2"), ref("r1", I32M, bor(True, V("n1"))),
                                          ref("r2", I32M, ("g", ("copy", "r1"), bor(False, V("n2")))),
                                          ("assign", DEREF("r1"), LIT), ("assign", DEREF("r2"), LIT))), False),
        ("infinite reborrow chain", prog(f(n("n1"), ref("r1", I32M, bor(True, V("n1"))),
                                           ("while", [("assign_ref", "r1", bor(True, DEREF("r1")))]),
                                           ("assign", DEREF("r1"), LIT))), True),
    ]
    cases += [(k, p, ok) for k, (p, ok) in K.items()]
    cases += [(k, p, ok) for k, (p, ok) in U.items()]
    cases += [(k, p, ok) for k, (p, ok) in L.items()]
    cases += [(k, p, ok) for k, (p, ok) in ST.items()]
    cases += [(k, p, ok) for k, (p, ok) in MR.items()]
    cases += [(k, prog(f(PAIR, *body)), ok) for k, (body, _, ok) in PM.items()]
    cases += [(k, prog(f(RES, *body)), ok) for k, (body, _, ok) in RESULTS.items()]
    return cases


def compiler_seeds():
    out = [(k, render(p), "accept" if ok else "E0202 (D129)" if k == "K6" else "reject") for k, (p, ok) in K.items()]
    out += [(k, render(p), "accept" if ok else "reject") for k, (p, ok) in U.items()]
    out += [(k, render(p), "accept" if ok else "reject") for k, (p, ok) in L.items()]
    out += [(k, render(p), "accept" if ok else "reject") for k, (p, ok) in ST.items()]
    out += [(k, render(p), "accept" if ok else "reject") for k, (p, ok) in MR.items()]
    out += [(k, text, target) for k, (text, target) in RAW.items()]
    out += [(k, pm_text(k, text), "accept" if ok else "reject") for k, (_, text, ok) in PM.items()]
    out += [(k, rm_text(k, text), "accept" if ok else "reject") for k, (_, text, ok) in RESULTS.items()]
    return sorted(out)
