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
    # K6 two-phase `v.push(v.len())`: an exclusive argument then a read of the same place.
    "K6": (prog(g(I32M, I32S, ("return", ("mover", "p"))),
                f(n("n1"), ref("r1", I32M, ("g", bor(True, V("n1")), bor(False, V("n1")))))), False),
}

RAW = {
    # K7 rust#25860: implied bounds + fn-pointer variance. Needs generics / fn types (none today).
    "K7": ("module k7;\nfn pick<T>(a: T): T { return a; }\nfn main() { }\n",
           "cannot arise (D126, D128): no generic / fn-pointer types"),
    # K8 `&mut` invariance / store-through.
    "K8": ("module k8;\nfn f(x: &mut &i32, y: &i32) { *x = y; }\nfn main() { }\n", "E0204 (D128)"),
}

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
    "K7": "E0901", "K8": "E0902",
    # R4a.6 (D110): partial moves; every reject is the model's 'moved' or a dead loan.
    "P1": "accept", "P2": "E0206", "P3": "E0201", "P4": "E0203", "P5": "accept", "P6": "accept",
    "P7": "E0203", "P8": "accept", "P9": "E0202", "P10": "E0202", "P11": "accept", "P12": "E0206",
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
    cases += [(k, prog(f(PAIR, *body)), ok) for k, (body, _, ok) in PM.items()]
    return cases


def compiler_seeds():
    out = [(k, render(p), "accept" if ok else "E0202 (D129)" if k == "K6" else "reject") for k, (p, ok) in K.items()]
    out += [(k, text, target) for k, (text, target) in RAW.items()]
    out += [(k, pm_text(k, text), "accept" if ok else "reject") for k, (_, text, ok) in PM.items()]
    return sorted(out)
