"""Reference borrow model (r4-foundations.md D108).

An exact explicit-state checker for a small core of Crux, written independently of the C++
borrow engine (src/borrowing.cpp) so the two do not share bugs.

Semantics: a program is rejected when some execution trace (every `c` condition taken both
ways) performs an invalid action:
  - reads, moves or borrows a moved place;
  - uses a reference value (deref, copy, move, reborrow, call argument, return) that holds a
    loan an earlier conflicting access killed;
  - returns a reference that does not derive from the `from` parameter (or points at a local).
A conflicting access kills every loan it overlaps that the accessor does not itself hold: a
write kills shared and exclusive loans, a read kills exclusive ones. Moving, reassigning or
scope-ending an owner / local kills every loan into it. This is the trace form of "loans end
at their last transitively dependent use" (spec section 6): the compiler's liveness + conflict
check must reject exactly the programs with such a trace, up to its own conservatism.

Loop states are explored to a fixpoint over canonicalised states (loan and allocation ids
renamed in first-seen order, loans no value holds dropped), so the state space is finite and
no unrolling bound is involved.

Core rules only (D108): move / reinitialise (every local is declared with an initialiser, so
use-before-init is not modelled; that check stays with the compiler), `&` / `&mut` (direct,
field, whole-owner, reborrow), last use, `from`, if / while / break / continue / return. Extension point for H2's provenance
model: `Ref.locs` is the provenance set.
"""

from __future__ import annotations

from dataclasses import dataclass, field

# ---------------------------------------------------------------- AST
# Types: 'int', 'own', 'pair' (a local struct of two owners a / b, D110), or
#        ('&' | '&mut', 'i32' | 'Item').
# Places: ('var', n) int local, ('field', x, f) owner field, ('whole', x) owner payload,
#         ('deref', r) referent of r, ('rfield', r, f) field through an Item reference,
#         ('pfield', x, f) owner field f of pair x, ('pwhole', x) all of pair x.
# Expressions:
#   ('lit', k) | ('read', place) | ('readcall', refexpr)                       -> int
#   ('new',) | ('move', x) | ('movef', x, f)                                   -> own
#   ('newpair',)                                                               -> pair
#   ('borrow', mut, place) | ('copy', r) | ('mover', r) | ('first', e1, e2)
#   | ('g', e1, e2) | ('closure', mut, place)                                 -> ref
# Closures (R4d d3 / d4): a borrowing closure has type ('&' | '&mut', 'fn') and value = the
# loan of ('closure', mut, place) (place ('var', n) or ('whole', x) for an `x.a` capture), held
# until its last ('callc', c), which reads (Fn) / writes (FnMut) the place. Type 'mclo' =
# `fn [move x]`, declared with ('move', x); its call touches nothing outside it.
# Statements:
#   ('decl', name, type, expr)   ('assign', place, intexpr)   ('assign_own', x, ownexpr)
#   ('assign_ref', r, refexpr)   ('bump', refexpr)   ('take', x)   ('take_field', x, f)
#   ('callc', c, kind) -- calls closure c (kind 'fn' | 'mut' | 'move' only renders; below)
#   ('assign_field', x, f, ownexpr)  -- reinitialises pair field f (the old value drops)
#   ('handle', place) ('discard', x) ('fill', refexpr) ('set_res', place)  -- result obligations
#   ('if', then, else|None)   ('while', body)   ('block', body)
#
# Results (R4a.7, D148): type 'res' is a local `Result` declared with ('mkres',); its value is
# True while its obligation is pending. A reference to it ('borrow' of ('var', x)) has pointee
# 'res' and carries no obligation. ('handle', p) matches p: ('var', x) or ('deref', r) whose
# single referent is a local result discharges that local; a parameter referent belongs to the
# caller. ('discard', x) discharges x. ('fill', r) passes `&mut` to a callee that may store a
# new result: a pending local referent is an 'unhandled' reject (the callee may overwrite it),
# else each local referent is pending again. ('set_res', p) overwrites: a pending target
# is an 'unhandled' reject. A pending result leaving scope (any exit) is an 'unhandled' reject.
#   ('break',)   ('continue',)   ('return', refexpr|None)
#
# Same-loan store (DF.2, D128): a ('&mut', 'View') parameter w is `ref struct View { v: &i32; }`;
# its storage is location ('e', w, 'vs'), the caller-owned i32 its field points at is
# ('e', w, 'v'). ('viewof', w) reads `w.v` (a shared Ref to ('e', w, 'v')). ('store_through',
# w, refexpr) writes `w.v = refexpr`: a value pointing anywhere else is an 'escape' reject
# (the caller's view of w's loans would grow).
#
# Move-restore (DF.2b, D759): a ('&mut', 'MView') parameter x is `ref struct MView { m: &mut
# i32; }`; storage ('e', x, 'ms'), the caller-owned i32 ('e', x, 'm'). ('mviewof', x) is the
# reborrow `&mut *x.m`. ('move_restore', x) is `x.m = move x.m;`: the moved view takes over
# ('e', x, 'm'), so it writes there (kills every reborrow through x.m) and writes the field.


@dataclass
class Func:
    name: str
    params: list  # [(name, type)] -- only reference types; `c: bool` is implicit
    ret: object  # reference type or None
    body: list
    ret_from: str | tuple | None = None  # one parameter, or a tuple for `from p, q` (R4-14, D-C246)

    def from_set(self):
        return set(self.ret_from) if isinstance(self.ret_from, tuple) else {self.ret_from}


@dataclass
class Program:
    funcs: list = field(default_factory=list)  # callee `g` (optional) first, then `f`


class Reject(Exception):
    def __init__(self, kind, detail):
        super().__init__(f"{kind}: {detail}")
        self.kind = kind  # 'moved' | 'invalid-ref' | 'escape' | 'unhandled'
        self.detail = detail


class Budget(Exception):
    pass


# ---------------------------------------------------------------- state
# vars: name -> (type, status, value); status 'ok' | 'moved'.
#   int value None; own value alloc id; ref value Ref; pair value frozenset of moved fields
#   (partial moves, D110: a whole use of a partly moved pair is a 'moved' reject).
# loans: id -> (locs frozenset, mut bool, killed bool)
# locations: ('v', name) | ('h', alloc, field) | ('e', param, field|None)


@dataclass(frozen=True)
class Ref:
    locs: frozenset
    loans: frozenset
    mut: bool
    pointee: str  # 'i32' | 'Item'


class State:
    __slots__ = ("vars", "loans")

    def __init__(self, vars_=None, loans=None):
        self.vars = dict(vars_ or {})
        self.loans = dict(loans or {})

    def copy(self):
        return State(self.vars, self.loans)

    def fresh_loan(self, locs, mut):
        lid = max(self.loans, default=-1) + 1
        self.loans[lid] = (frozenset(locs), mut, False)
        return lid

    def fresh_alloc(self):
        used = {v for (t, s, v) in self.vars.values() if t == "own" and v is not None}
        for (t, s, v) in self.vars.values():
            if isinstance(v, Ref):
                used |= {loc[1] for loc in v.locs if loc[0] == "h"}
        for locs, _, _ in self.loans.values():
            used |= {loc[1] for loc in locs if loc[0] == "h"}
        return max(used, default=-1) + 1

    def kill(self, locs, write, held=frozenset()):
        for lid, (llocs, mut, killed) in list(self.loans.items()):
            if killed or lid in held or not (llocs & locs):
                continue
            if write or mut:
                self.loans[lid] = (llocs, mut, True)

    def canon(self):
        """-> (key, equivalent state) with canonical ids, so loop exploration is finite.

        Allocations are renamed in first-seen order over the sorted variables. Loans no value
        holds are dropped (nothing can use them again). Loans with the same locations, mode,
        killed flag and holder set behave identically from here on (an accessor holds both or
        neither), so they merge into one: this bounds reborrow chains like `r = &mut *r`.
        """
        amap = {}

        def a(x):
            return amap.setdefault(x, len(amap))

        def loc(lc):
            return ("h", a(lc[1]), lc[2]) if lc[0] == "h" else lc

        names = sorted(self.vars)
        for name in names:  # allocation order: owners first, then reference targets
            t, s, v = self.vars[name]
            if t == "own" and v is not None:
                a(v)
        for name in names:
            v = self.vars[name][2]
            if isinstance(v, Ref):
                for lc in sorted(v.locs, key=repr):
                    if lc[0] == "h":
                        a(lc[1])
        holders = {}
        for name in names:
            v = self.vars[name][2]
            if isinstance(v, Ref):
                for lid in v.loans:
                    holders.setdefault(lid, []).append(name)
        groups = {}
        for lid, hs in holders.items():
            locs, mut, killed = self.loans[lid]
            gkey = (tuple(sorted(repr(loc(x)) for x in locs)), mut, killed, tuple(hs))
            groups.setdefault(gkey, []).append(lid)
        lmap, out_loans = {}, {}
        for new, gkey in enumerate(sorted(groups)):
            for old in groups[gkey]:
                lmap[old] = new
            locs, mut, killed = self.loans[groups[gkey][0]]
            out_loans[new] = (frozenset(loc(x) for x in locs), mut, killed)
        out_vars = {}
        for name in names:
            t, s, v = self.vars[name]
            if t == "own" and v is not None:
                v = a(v)
            elif isinstance(v, Ref):
                v = Ref(frozenset(loc(x) for x in v.locs), frozenset(lmap[i] for i in v.loans),
                        v.mut, v.pointee)
            out_vars[name] = (t, s, v)
        st = State(out_vars, out_loans)
        key = (tuple((n, repr(t), s, _vkey(v)) for n, (t, s, v) in out_vars.items()),
               tuple(sorted((i, tuple(sorted(map(repr, l))), m, k)
                            for i, (l, m, k) in out_loans.items())))
        return key, st


def _vkey(v):
    if isinstance(v, Ref):
        return ("ref", tuple(sorted(map(repr, v.locs))), tuple(sorted(v.loans)), v.mut, v.pointee)
    return v


# ---------------------------------------------------------------- evaluation


class Checker:
    def __init__(self, program, budget=200_000):
        self.program = program
        self.budget = budget
        self.steps = 0
        self.callee = next((f for f in program.funcs if f.name == "g"), None)

    def tick(self):
        self.steps += 1
        if self.steps > self.budget:
            raise Budget()

    # -- values -------------------------------------------------------------
    def var(self, st, name, allow_moved=False):
        t, s, v = st.vars[name]
        if s == "moved" and not allow_moved:
            raise Reject("moved", name)
        return t, v

    def use_ref(self, st, r):
        for lid in r.loans:
            if st.loans[lid][2]:
                raise Reject("invalid-ref", f"loan {lid}")

    def owner_locs(self, alloc):
        return frozenset({("h", alloc, "a"), ("h", alloc, "b")})

    def pair_locs(self, name, fields=("a", "b")):
        return frozenset(("v", name, f) for f in fields)

    def pair(self, st, name, fields):
        """Check that pair `name` and its `fields` are not moved; -> the moved-field set."""
        _, moved = self.var(st, name)
        for f in fields:
            if f in moved:
                raise Reject("moved", f"{name}.{f}")
        return moved

    def place(self, st, p):
        """-> (locs, held loans, mutable-through) after checking the access path."""
        kind = p[0]
        if kind == "var":
            self.var(st, p[1])
            return frozenset({("v", p[1])}), frozenset(), True
        if kind in ("field", "whole"):
            _, alloc = self.var(st, p[1])
            locs = self.owner_locs(alloc)
            if kind == "field":
                locs = frozenset({("h", alloc, p[2])})
            return locs, frozenset(), True
        if kind in ("pfield", "pwhole"):
            fields = (p[2],) if kind == "pfield" else ("a", "b")
            self.pair(st, p[1], fields)
            return self.pair_locs(p[1], fields), frozenset(), True
        if kind in ("deref", "rfield"):
            _, r = self.var(st, p[1])
            self.use_ref(st, r)
            locs = r.locs
            if kind == "rfield":
                locs = frozenset(lc for lc in locs if lc[-1] == p[2])
            return locs, r.loans, r.mut
        raise AssertionError(p)

    def access(self, st, p, write):
        locs, held, _ = self.place(st, p)
        st.kill(locs, write, held)
        return locs, held

    def int_expr(self, st, e):
        if e[0] == "lit":
            return
        if e[0] == "read":
            self.access(st, e[1], False)
            return
        if e[0] == "readcall":
            r = self.arg(st, e[1])
            self.call_arg(st, r)
            return
        raise AssertionError(e)

    def call_arg(self, st, r):
        """A reference passed to a call: used now, its referent accessed by the callee."""
        self.use_ref(st, r)
        st.kill(r.locs, r.mut, r.loans)

    def ref_expr(self, st, e):
        k = e[0]
        if k == "borrow":
            mut, p = e[1], e[2]
            locs, held = self.access(st, p, mut)
            lid = st.fresh_loan(locs, mut)
            if p[0] == "var" and st.vars[p[1]][0] == "res":
                pointee = "res"
            elif p[0] == "deref" and self._pointee(st, p[1]) in ("Item", "res"):
                pointee = self._pointee(st, p[1])
            else:
                pointee = "Item" if p[0] == "whole" else "i32"
            return Ref(locs, held | {lid}, mut, pointee)
        if k == "pass":
            # DF.3b slice 4: `pass<ref T>(x: T): T from x` returns its argument (same loans).
            return self.ref_expr(st, e[1])
        if k == "closure":
            # R4d d3 (D746): a borrowing closure literal holds a shared / exclusive loan on its
            # captured place (a whole owner for `x.a` captures) until its last call.
            return self.ref_expr(st, ("borrow", e[1], e[2]))
        if k in ("copy", "mover"):
            t, r = self.var(st, e[1])
            self.use_ref(st, r)
            if k == "mover":
                st.vars[e[1]] = (t, "moved", None)
            return r
        if k == "viewof":
            self.access(st, ("deref", e[1]), False)
            return Ref(frozenset({("e", e[1], "v")}), frozenset(), False, "i32")
        if k == "mviewof":
            self.access(st, ("deref", e[1]), False)
            locs = frozenset({("e", e[1], "m")})
            st.kill(locs, True)
            return Ref(locs, frozenset({st.fresh_loan(locs, True)}), True, "i32")
        if k in ("first", "g"):
            a = self.arg(st, e[1])
            b = self.arg(st, e[2])
            # Both arguments are used at the call; the result keeps the `from` argument's loans.
            self.call_arg(st, a)
            self.call_arg(st, b)
            if k == "g" and self.callee.from_set() == {"p", "q"} and (b.mut or not a.mut):
                # `from p, q` (R4-14): the result may point into either argument, so it keeps both
                # loans. A `&mut` result keeps only exclusive inputs (D-C246: `&` cannot reach it).
                return Ref(a.locs | b.locs, a.loans | b.loans, a.mut, a.pointee)
            return a
        raise AssertionError(e)

    def arg(self, st, e):
        # A `&mut` variable passed directly is an implicit call reborrow (spec section 5): a
        # fresh exclusive loan on its referent, which a returned borrow keeps.
        if e[0] == "copy" and st.vars[e[1]][0][0] == "&mut":
            e = ("borrow", True, ("deref", e[1]))
        return self.ref_expr(st, e)

    def _res_loc(self, st, lc):
        return lc[0] == "v" and len(lc) == 2 and st.vars.get(lc[1], (None,))[0] == "res"

    def _pointee(self, st, name):
        return st.vars[name][2].pointee

    # -- statements -----------------------------------------------------------
    def stmt(self, st, s, out):
        """Run s on st; append (kind, state) to out: 'n' normal, 'b' break, 'c' continue, 'r' return."""
        self.tick()
        k = s[0]
        if k == "decl":
            _, name, t, e = s
            if t == "int":
                self.int_expr(st, e)
                st.vars[name] = (t, "ok", None)
            elif t == "own":
                st.vars[name] = (t, "ok", self.own_expr(st, e))
            elif t == "pair":
                assert e == ("newpair",), e
                st.vars[name] = (t, "ok", frozenset())
            elif t == "res":
                assert e == ("mkres",), e
                st.vars[name] = (t, "ok", True)
            elif t == "mclo":
                # d4 (D751): `fn [move x]` owns x (a move), borrows nothing.
                st.vars[name] = (t, "ok", self.own_expr(st, e))
            else:
                st.vars[name] = (t, "ok", self.ref_expr(st, e))
            out.append(("n", st))
        elif k == "assign":
            self.int_expr(st, s[2])
            self.access(st, s[1], True)
            out.append(("n", st))
        elif k == "assign_own":
            alloc = self.own_expr(st, s[2])
            t, status, old = st.vars[s[1]]
            if t == "pair":
                st.kill(self.pair_locs(s[1]), True)
                alloc = frozenset()
            elif status == "ok":
                st.kill(self.owner_locs(old), True)
            st.vars[s[1]] = (t, "ok", alloc)
            out.append(("n", st))
        elif k == "assign_field":
            self.own_expr(st, s[3])
            t, status, moved = st.vars[s[1]]
            if status != "ok":
                raise Reject("moved", s[1])
            st.kill(self.pair_locs(s[1], (s[2],)), True)
            st.vars[s[1]] = (t, "ok", moved - {s[2]})
            out.append(("n", st))
        elif k == "take_field":
            self.own_expr(st, ("movef", s[1], s[2]))
            out.append(("n", st))
        elif k == "assign_ref":
            r = self.ref_expr(st, s[2])
            t, _, _ = st.vars[s[1]]
            st.vars[s[1]] = (t, "ok", r)
            out.append(("n", st))
        elif k == "store_through":
            r = self.ref_expr(st, s[2])
            self.use_ref(st, r)
            self.access(st, ("deref", s[1]), True)
            if not r.locs <= {("e", s[1], "v")}:
                raise Reject("escape", f"{s[1]}.v stores a loan its referent does not hold")
            out.append(("n", st))
        elif k == "move_restore":
            self.access(st, ("deref", s[1]), True)
            st.kill(frozenset({("e", s[1], "m")}), True)
            out.append(("n", st))
        elif k == "bump":
            r = self.arg(st, s[1])
            self.call_arg(st, r)
            out.append(("n", st))
        elif k == "callc":
            # A closure call uses its env loans and reads (Fn) / writes (FnMut) the captures.
            t, v = self.var(st, s[1])
            if t != "mclo":
                self.call_arg(st, v)
            out.append(("n", st))
        elif k == "take":
            self.own_expr(st, ("move", s[1]))
            out.append(("n", st))
        elif k in ("handle", "set_res"):
            locs, _ = self.access(st, s[1], k == "set_res")
            targets = [lc[1] for lc in locs if self._res_loc(st, lc)]
            for name in targets:
                if k == "set_res" and st.vars[name][2]:
                    raise Reject("unhandled", f"{name} overwritten while pending")
            # A match discharges only a single identified local referent; a store makes the
            # target pending (a maybe-target keeps whatever it had).
            if len(locs) == 1 and targets:
                st.vars[targets[0]] = ("res", "ok", k == "set_res")
            out.append(("n", st))
        elif k == "discard":
            self.var(st, s[1])
            st.vars[s[1]] = ("res", "ok", False)
            out.append(("n", st))
        elif k == "fill":
            r = self.arg(st, s[1])
            self.call_arg(st, r)
            for lc in r.locs:
                if self._res_loc(st, lc) and st.vars[lc[1]][2]:
                    raise Reject("unhandled", f"{lc[1]} may be overwritten by the callee while pending")
            for lc in r.locs:
                if self._res_loc(st, lc):
                    st.vars[lc[1]] = ("res", "ok", True)
            out.append(("n", st))
        elif k == "block":
            out.extend(self.block(st, s[1]))
        elif k == "if":
            out.extend(self.block(st.copy(), s[1]))
            if s[2] is None:
                out.append(("n", st))
            else:
                out.extend(self.block(st, s[2]))
        elif k == "while":
            out.extend(self.loop(st, s[1]))
        elif k == "break":
            out.append(("b", st))
        elif k == "continue":
            out.append(("c", st))
        elif k == "return":
            if s[1] is not None:
                r = self.ref_expr(st, s[1])
                self.check_return(r)
            out.append(("r", st))
        else:
            raise AssertionError(s)

    def own_expr(self, st, e):
        if e[0] == "new":
            return st.fresh_alloc()
        if e[0] == "movef":
            moved = self.pair(st, e[1], (e[2],))
            st.kill(self.pair_locs(e[1], (e[2],)), True)
            st.vars[e[1]] = ("pair", "ok", moved | {e[2]})
            return st.fresh_alloc()
        if e[0] == "move":
            t, alloc = self.var(st, e[1])
            if t == "pair":
                self.pair(st, e[1], ("a", "b"))
                st.kill(self.pair_locs(e[1]), True)
                st.vars[e[1]] = (t, "moved", None)
                return st.fresh_alloc()
            st.kill(self.owner_locs(alloc), True)
            st.vars[e[1]] = (t, "moved", None)
            return alloc
        raise AssertionError(e)

    def check_return(self, r):
        fn = self.current
        sources = fn.from_set()
        allowed = {lc for lc in r.locs if lc[0] == "e" and lc[1] in sources}
        if set(r.locs) != allowed:
            raise Reject("escape", "returned reference not derived from the `from` parameter")

    def block(self, st, body):
        before = set(st.vars)
        states = [("n", st)]
        for s in body:
            nxt = []
            for kind, cur in states:
                if kind != "n":
                    nxt.append((kind, cur))
                else:
                    self.stmt(cur, s, nxt)
            states = self.dedupe(nxt)
        return [(kind, self.scope_exit(cur, before)) for kind, cur in states]

    def scope_exit(self, st, before):
        for name in [n for n in st.vars if n not in before]:
            t, s, v = st.vars.pop(name)
            if t == "res" and v:
                raise Reject("unhandled", f"{name} leaves scope pending")
            if t in ("int", "res"):
                st.kill(frozenset({("v", name)}), True)
            elif t == "own" and s == "ok":
                st.kill(self.owner_locs(v), True)
            elif t == "pair" and s == "ok":
                st.kill(self.pair_locs(name), True)
        return st

    def loop(self, st, body):
        seen = {}
        key, cst = st.canon()
        seen[key] = cst
        frontier = [cst]
        exits = []
        while frontier:
            nxt = []
            for head in frontier:
                exits.append(("n", head.copy()))  # condition false
                for kind, out in self.block(head.copy(), body):
                    if kind in ("n", "c"):
                        nxt.append(out)
                    elif kind == "b":
                        exits.append(("n", out))
                    else:
                        exits.append((kind, out))
            frontier = []
            for s2 in nxt:
                key, cst = s2.canon()
                if key not in seen:
                    seen[key] = cst
                    frontier.append(cst)
            self.tick()
        return self.dedupe(exits)

    def dedupe(self, states):
        seen, out = set(), []
        for kind, st in states:
            key, cst = st.canon()
            if (kind, key) not in seen:
                seen.add((kind, key))
                out.append((kind, cst))
        return out

    # -- functions ------------------------------------------------------------
    def function(self, fn):
        self.current = fn
        st = State()
        for name, t in fn.params:
            pointee = t[1]
            if pointee == "Item":
                locs = {("e", name, "a"), ("e", name, "b")}
            elif pointee in ("View", "OView"):  # HX1.3: OView = View one field down
                locs = {("e", name, "vs")}
            elif pointee in ("MView", "OMView", "SMView"):  # nested / SliceMut field, same rules
                locs = {("e", name, "ms")}
            else:
                locs = {("e", name, None)}
            st.vars[name] = (t, "ok", Ref(frozenset(locs), frozenset(), t[0] == "&mut", pointee))
        self.block(st, fn.body)


@dataclass
class Verdict:
    ok: bool
    kind: str = ""
    detail: str = ""
    function: str = ""
    steps: int = 0


def check(program, budget=200_000):
    """-> Verdict(ok) or Verdict(not ok, kind, detail). Raises Budget past `budget` steps."""
    c = Checker(program, budget)
    for fn in program.funcs:
        try:
            c.function(fn)
        except Reject as r:
            return Verdict(False, r.kind, r.detail, fn.name, c.steps)
    return Verdict(True, steps=c.steps)
