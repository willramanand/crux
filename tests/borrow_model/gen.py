"""Seeded program generator + Crux renderer for the reference borrow model (D108).

generate(seed) -> model.Program, deterministic per seed (random.Random(seed)). render(program)
-> Crux source text. Programs stay inside the model's core subset (model.py header) and are
well-typed, so any non-borrow compiler diagnostic is a generator bug.
"""

from __future__ import annotations

import random

from model import Func, Program

PRELUDE = (
    "module borrow_model;\n"
    "struct Item { a: i32; b: i32; }\n"
    "ref struct View { v: &i32; }\n"
    "ref struct MView { m: &mut i32; }\n"
    "fn read(p: &i32): i32 { return *p; }\n"
    "fn bump(p: &mut i32) { *p += 1; }\n"
    "fn first(p: &i32, q: &i32): &i32 from p { return p; }\n"
    "fn take(x: own Item) { discard x.a; }\n"
    # DF.3b slice 4: a `<ref T>` instance per reference type (identity: the result keeps x's loan).
    "fn pass<ref T>(x: T): T from x { return move x; }\n"
    # HX1.3 shapes (add_view_shapes): a nested view field and a SliceMut view field.
    "ref struct OView { i: View; }\n"
    "ref struct OMView { i: MView; }\n"
    "ref struct SMView { s: SliceMut<i32>; }\n"
)

I32S, I32M, ITS, ITM = ("&", "i32"), ("&mut", "i32"), ("&", "Item"), ("&mut", "Item")


# ---------------------------------------------------------------- rendering


def render_type(t):
    if t == "int":
        return "i32"
    if t == "own":
        return "own Item"
    return f"&mut {t[1]}" if t[0] == "&mut" else f"&{t[1]}"


def render_place(p):
    k = p[0]
    if k == "var":
        return p[1]
    if k == "field":
        return f"{p[1]}.{p[2]}"
    if k == "whole":
        return f"*{p[1]}"
    if k == "deref":
        return f"*{p[1]}"
    if k == "rfield":
        return f"{p[1]}.{p[2]}"
    raise AssertionError(p)


def render_expr(e):
    k = e[0]
    if k == "lit":
        return str(e[1])
    if k == "read":
        return render_place(e[1])
    if k == "readcall":
        return f"read({render_expr(e[1])})"
    if k == "new":
        return "new Item { a: 1, b: 2 }"
    if k == "move":
        return f"move {e[1]}"
    if k == "borrow":
        return ("&mut " if e[1] else "&") + render_place(e[2])
    if k == "copy":
        return e[1]
    if k == "viewof":
        return VIEW_FIELD[e[1]]
    if k == "mviewof":
        return f"&mut {e[1]}.s[0]" if e[1] == "xs" else f"&mut *{MVIEW_FIELD[e[1]]}"
    if k == "mover":
        return f"move {e[1]}"
    if k == "first":
        return f"first({render_expr(e[1])}, {render_expr(e[2])})"
    if k == "pass":
        return f"pass({render_expr(e[1])})"
    if k == "g":
        return f"g({render_expr(e[1])}, {render_expr(e[2])}, c)"
    if k == "closure":
        place = f"{e[2][1]}.a" if e[2][0] == "whole" else render_place(e[2])
        return f"fn() {{ {place} += 1; }}" if e[1] else f"fn(): i32 => {place}"
    raise AssertionError(e)


CLOSURE_TYPES = (("&", "fn"), ("&mut", "fn"), "mclo")
# View parameters by name (add_view_shapes renames `w` / `x`): the field each one stores into.
VIEW_FIELD = {"w": "w.v", "wo": "wo.i.v"}
MVIEW_FIELD = {"x": "x.m", "xo": "xo.i.m"}


def render_block(body, indent):
    pad = "    " * indent
    out = []
    for s in body:
        k = s[0]
        if k == "decl" and s[2] == "mclo":
            out.append(f"{pad}var {s[1]} = fn [move {s[3][1]}](): i32 => {s[3][1]}.a;")
        elif k == "decl" and s[2] in CLOSURE_TYPES:
            out.append(f"{pad}var {s[1]} = {render_expr(s[3])};")
        elif k == "callc":
            out.append(f"{pad}{s[1]}();" if s[2] == "mut" else f"{pad}discard {s[1]}();")
        elif k == "decl":
            out.append(f"{pad}var {s[1]}: {render_type(s[2])} = {render_expr(s[3])};")
        elif k == "assign":
            out.append(f"{pad}{render_place(s[1])} = {render_expr(s[2])};")
        elif k in ("assign_own", "assign_ref"):
            out.append(f"{pad}{s[1]} = {render_expr(s[2])};")
        elif k == "bump":
            out.append(f"{pad}bump({render_expr(s[1])});")
        elif k == "store_through":
            out.append(f"{pad}{VIEW_FIELD[s[1]]} = {render_expr(s[2])};")
        elif k == "move_restore":
            if s[1] == "xs":
                out.append(f"{pad}xs.s = (move xs.s)[0..1];")
            else:
                field = MVIEW_FIELD[s[1]]
                out.append(f"{pad}{field} = move {field};")
        elif k == "take":
            out.append(f"{pad}take(move {s[1]});")
        elif k == "block":
            out.append(pad + "{")
            out.extend(render_block(s[1], indent + 1))
            out.append(pad + "}")
        elif k == "if":
            out.append(pad + "if (c) {")
            out.extend(render_block(s[1], indent + 1))
            if s[2] is not None:
                out.append(pad + "} else {")
                out.extend(render_block(s[2], indent + 1))
            out.append(pad + "}")
        elif k == "while":
            out.append(pad + "while (c) {")
            out.extend(render_block(s[1], indent + 1))
            out.append(pad + "}")
        elif k in ("break", "continue"):
            out.append(f"{pad}{k};")
        elif k == "return":
            out.append(f"{pad}return;" if s[1] is None else f"{pad}return {render_expr(s[1])};")
        else:
            raise AssertionError(s)
    return out


def render_func(fn):
    params = "".join(f"{n}: {render_type(t)}, " for n, t in fn.params) + "c: bool"
    head = f"fn {fn.name}({params})"
    if fn.ret is not None:
        sources = ", ".join(fn.ret_from) if isinstance(fn.ret_from, tuple) else fn.ret_from
        head += f": {render_type(fn.ret)} from {sources}"
    return "\n".join([head + " {", *render_block(fn.body, 1), "}"])


def render(program):
    return PRELUDE + "".join(render_func(fn) + "\n" for fn in program.funcs) + "fn main() { }\n"


# ---------------------------------------------------------------- generation


class Scope:
    """Names visible at a point: name -> type, plus which are assignable / initialised."""

    def __init__(self, parent=None):
        self.parent = parent
        self.names = {}

    def all(self):
        out = dict(self.parent.all()) if self.parent else {}
        out.update(self.names)
        return out


class Gen:
    def __init__(self, seed):
        self.rng = random.Random(seed)
        self.seed = seed
        self.counter = 0
        self.params = set()
        self.callee = None

    def fresh(self, prefix):
        self.counter += 1
        return f"{prefix}{self.counter}"

    def pick(self, items):
        return self.rng.choice(items) if items else None

    # -- candidate expressions ----------------------------------------------
    def of(self, scope, pred):
        return [n for n, t in scope.all().items() if pred(t)]

    def places(self, scope, mut):
        """Borrowable places -> list of (place, pointee)."""
        out = []
        for n, t in scope.all().items():
            if t == "int":
                out.append((("var", n), "i32"))
            elif t == "own":
                out += [(("field", n, "a"), "i32"), (("field", n, "b"), "i32"), (("whole", n), "Item")]
            elif isinstance(t, tuple) and (t[0] == "&mut" or not mut):
                out.append((("deref", n), t[1]))
                if t[1] == "Item":
                    out += [(("rfield", n, "a"), "i32"), (("rfield", n, "b"), "i32")]
        return out

    def ref_expr(self, scope, t, call_arg=False):
        """An expression of reference type t, or None."""
        mut = t[0] == "&mut"
        options = []
        for place, pointee in self.places(scope, mut):
            if pointee == t[1]:
                options.append(("borrow", mut, place))
        same = self.of(scope, lambda u: u == t)
        for n in same:
            if not mut or call_arg:
                options.append(("copy", n))
            # `move` only on `&mut` (noncopyable): on a copyable shared reference cruxc treats
            # it as a copy, a spelling the spec leaves open, so the subset avoids it.
            if mut and (n not in self.params or self.rng.random() < 0.3):
                options.append(("mover", n))
        if t == I32S and not call_arg and self.rng.random() < 0.3:
            a = self.ref_expr(scope, I32S, True)
            b = self.ref_expr(scope, I32S, True)
            if a and b:
                options.append(("first", a, b))
        if self.callee and t == self.callee.ret and not call_arg and self.rng.random() < 0.4:
            a = self.ref_expr(scope, self.callee.params[0][1], True)
            b = self.ref_expr(scope, self.callee.params[1][1], True)
            if a and b:
                options.append(("g", a, b))
        return self.pick(options)

    def int_expr(self, scope):
        r = self.rng.random()
        if r < 0.2:
            return ("lit", self.rng.randrange(1, 9))
        if r < 0.75:
            options = [("read", p) for p, pointee in self.places(scope, False) if pointee == "i32"]
            return self.pick(options) or ("lit", 3)
        e = self.ref_expr(scope, I32S, True)
        return ("readcall", e) if e else ("lit", 4)

    # -- statements ------------------------------------------------------------
    def stmt(self, scope, depth, in_loop, ret):
        roll = self.rng.random()
        all_ = scope.all()
        refs = [n for n, t in all_.items() if isinstance(t, tuple)]
        owners = [n for n, t in all_.items() if t == "own"]
        if roll < 0.22:
            t = self.pick([I32S, I32S, I32M, I32M, ITS, ITM])
            e = self.ref_expr(scope, t)
            if e:
                name = self.fresh("r")
                scope.names[name] = t
                return ("decl", name, t, e)
        if roll < 0.34 and refs:
            n = self.pick([r for r in refs if r not in self.params] or [None])
            if n:
                e = self.ref_expr(scope, all_[n])
                if e and e != ("mover", n) and e != ("copy", n):
                    return ("assign_ref", n, e)
        if roll < 0.55:
            # Read or write an int place (direct, field, through a reference).
            places = [p for p, pointee in self.places(scope, False) if pointee == "i32"]
            p = self.pick(places)
            if p:
                writable = p[0] in ("var", "field") or all_[p[1]][0] == "&mut"
                if writable and self.rng.random() < 0.5:
                    return ("assign", p, self.int_expr(scope))
                name = self.fresh("v")
                scope.names[name] = "int"
                return ("decl", name, "int", ("read", p))
        if roll < 0.62:
            e = self.ref_expr(scope, I32M, True)
            if e:
                return ("bump", e)
        if roll < 0.66:
            name = self.fresh("v")
            e = self.ref_expr(scope, I32S, True)
            if e:
                scope.names[name] = "int"
                return ("decl", name, "int", ("readcall", e))
        if roll < 0.74 and owners:
            x = self.pick(owners)
            r = self.rng.random()
            if r < 0.4:
                return ("assign_own", x, ("new",))
            if r < 0.6:
                return ("take", x)
            if r < 0.8 and len(owners) > 1:
                y = self.pick([o for o in owners if o != x])
                return ("assign_own", x, ("move", y))
            name = self.fresh("x")
            scope.names[name] = "own"
            return ("decl", name, "own", ("move", x))
        if roll < 0.78:
            name = self.fresh("x" if self.rng.random() < 0.5 else "n")
            t = "own" if name[0] == "x" else "int"
            scope.names[name] = t
            return ("decl", name, t, ("new",) if t == "own" else ("lit", 1))
        if depth < 2:
            if roll < 0.88:
                then = self.block(scope, depth + 1, in_loop, ret, exits=True)
                other = self.block(scope, depth + 1, in_loop, ret, exits=True) if self.rng.random() < 0.5 else None
                return ("if", then, other)
            if roll < 0.96:
                return ("while", self.block(scope, depth + 1, True, ret, exits=True))
            return ("block", self.block(scope, depth + 1, in_loop, ret, exits=False))
        e = self.int_expr(scope)
        name = self.fresh("v")
        scope.names[name] = "int"
        return ("decl", name, "int", e)

    def exit_stmt(self, scope, in_loop, ret):
        options = ["return"] if self.rng.random() < 0.4 else []
        if in_loop:
            options += ["break", "continue"]
        k = self.pick(options)
        if k == "return":
            e = None
            if ret is not None:
                e = self.ref_expr(scope, ret)
                if e is None:
                    return None
            return ("return", e)
        return (k,) if k else None

    def block(self, parent, depth, in_loop, ret, exits):
        scope = Scope(parent)
        body = [self.stmt(scope, depth, in_loop, ret) for _ in range(self.rng.randrange(1, 4))]
        body = [s for s in body if s]
        if exits and self.rng.random() < 0.3:
            s = self.exit_stmt(scope, in_loop, ret)
            if s:
                body.append(s)
        return body or [("decl", self.fresh("v"), "int", ("lit", 0))]

    def function(self, name, params, ret):
        self.params = {n for n, _ in params}
        scope = Scope()
        for n, t in params:
            scope.names[n] = t
        body = []
        for _ in range(self.rng.randrange(1, 3)):
            n = self.fresh("n")
            scope.names[n] = "int"
            body.append(("decl", n, "int", ("lit", 1)))
        for _ in range(self.rng.randrange(1, 3)):
            x = self.fresh("x")
            scope.names[x] = "own"
            body.append(("decl", x, "own", ("new",)))
        for _ in range(self.rng.randrange(3, 10)):
            s = self.stmt(scope, 0, False, ret)
            if s:
                body.append(s)
        if name == "f":
            add_closures(random.Random(seed_closure(self.seed)), body)
            params = add_views(random.Random(seed_view(self.seed)), body, list(params))
            params = add_mviews(random.Random(f"mview:{self.seed}"), body, params)
            body = add_refs(random.Random(f"ref:{self.seed}"), body)
            add_ref_closures(random.Random(f"rclosure:{self.seed}"), body)
            body, params = add_view_shapes(random.Random(f"vshape:{self.seed}"), body, params)
        if ret is not None:
            e = self.ref_expr(scope, ret)
            while e is None or e[0] == "first":
                e = ("copy", "p") if ret[0] == "&" else ("mover", "p")
            body.append(("return", e))
        return Func(name, list(params), ret, body, "p" if ret is not None else None)

    def program(self):
        funcs = []
        if self.rng.random() < 0.35:
            pk = self.pick([I32S, I32M])
            qk = self.pick([I32S, I32M])
            sig = Func("g", [("p", pk), ("q", qk)], pk, [], "p")
            g = self.function("g", sig.params, pk)
            # `from p, q` (R4-14): drawn from a side stream so every other seed's program (and the
            # recorded baseline counts for it) stays the same; only the signature changes.
            if random.Random(seed_side(self.seed)).random() < 0.5:
                g.ret_from = ("p", "q")
            funcs.append(g)
            self.callee = g
        funcs.append(self.function("f", [], None))
        return Program(funcs)


def seed_side(seed):
    """Seed of the side stream for choices added after the baseline was recorded."""
    return f"side:{seed}"


def seed_closure(seed):
    """Seed of the closure-shape stream (R4d d3 slice 7): seeds it skips render as before."""
    return f"closure:{seed}"


def add_closures(rng, body):
    """Insert up to two closures over top-level `int` / `own` locals of f, each called once or
    twice later (top level, or first thing in a later `if` / `while` body: loop-carried loans).
    Only this stream's draws decide, so a seed it skips keeps its program byte-identical."""
    if rng.random() >= 0.45:
        return
    for k in range(rng.randrange(1, 3)):
        spots = []
        for i in range(len(body) + 1):
            names = [(s[1], s[2]) for s in body[:i] if s[0] == "decl" and s[2] in ("int", "own")]
            if names:
                spots.append((i, names))
        if not spots:
            return
        i, names = rng.choice(spots)
        n, t = rng.choice(names)
        kind = rng.choice(["fn", "mut", "move"] if t == "own" else ["fn", "mut"])
        c = f"k{k + 1}"
        if kind == "move":
            decl = ("decl", c, "mclo", ("move", n))
        else:
            place = ("whole", n) if t == "own" else ("var", n)
            decl = ("decl", c, ("&mut", "fn") if kind == "mut" else ("&", "fn"), ("closure", kind == "mut", place))
        body.insert(i, decl)
        call = ("callc", c, kind)
        for _ in range(rng.randrange(1, 3)):
            j = rng.randrange(i + 1, len(body) + 1)
            target = body[j] if j < len(body) else None
            if target and target[0] in ("while", "if") and rng.random() < 0.5:
                body[j] = (target[0], [call, *target[1]], *target[2:])
            else:
                body.insert(j, call)


def seed_view(seed):
    """Seed of the same-loan-store stream (DF.2): seeds it skips render as before."""
    return f"view:{seed}"


def add_views(rng, body, params):
    """DF.2 (D128): give f a `w: &mut View` parameter and one or two top-level `w.v = ..`
    stores of its own loan (`w.v`, or a local copy of it taken earlier) or of a local's loan
    (`&n`: a reject). Only this stream's draws decide, so a seed it skips keeps its program."""
    if rng.random() >= 0.3:
        return params
    for k in range(rng.randrange(1, 3)):
        i = rng.randrange(len(body) + 1)
        ints = [s[1] for s in body[:i] if s[0] == "decl" and s[2] == "int"]
        roll = rng.random()
        if roll < 0.4:
            body.insert(i, ("store_through", "w", ("viewof", "w")))
        elif roll < 0.7:
            v = f"w{k + 1}"
            body.insert(i, ("decl", v, I32S, ("viewof", "w")))
            j = rng.randrange(i + 1, len(body) + 1)
            body.insert(j, ("store_through", "w", ("copy", v)))
        elif ints:
            body.insert(i, ("store_through", "w", ("borrow", False, ("var", rng.choice(ints)))))
    return [*params, ("w", ("&mut", "View"))]


def add_mviews(rng, body, params):
    """DF.2b (D759): give f an `x: &mut MView` parameter, one or two top-level
    `x.m = move x.m;` and maybe a reborrow `&mut *x.m` used before or after one of them (after:
    a reject). Own stream, so a seed it skips keeps its program."""
    if rng.random() >= 0.2:
        return params
    for _ in range(rng.randrange(1, 3)):
        body.insert(rng.randrange(len(body) + 1), ("move_restore", "x"))
    if rng.random() < 0.6:
        i = rng.randrange(len(body) + 1)
        body.insert(i, ("decl", "m1", I32M, ("mviewof", "x")))
        body.insert(rng.randrange(i + 1, len(body) + 1), ("bump", ("copy", "m1")))
    return [*params, ("x", ("&mut", "MView"))]


def add_refs(rng, body):
    """DF.3b slice 4: route some reference locals' fresh borrows through `pass<ref T>`
    (`var r: &mut i32 = pass(&mut n);`), so each reference type gets a `ref T` instance whose
    result must keep the argument's loan. Own stream, so a seed it skips keeps its program."""
    if rng.random() >= 0.25:
        return body

    def walk(stmts):
        out = []
        for s in stmts:
            if (s[0] == "decl" and isinstance(s[2], tuple) and s[2][1] in ("i32", "Item")
                    and s[3][0] == "borrow" and rng.random() < 0.5):
                s = (*s[:3], ("pass", s[3]))
            else:
                s = tuple(walk(part) if isinstance(part, list) else part for part in s)
            out.append(s)
        return out

    return walk(body)


def add_ref_closures(rng, body):
    """HX1.3: a closure over a top-level reference local: `fn(): i32 => *r` (a `&i32`, captured
    by copy) or `fn() { *m += 1; }` (a `&mut i32`, captured as a reborrow of its referent),
    called once or twice later. Own stream, so a seed it skips keeps its program."""
    if rng.random() >= 0.3:
        return
    for k in range(rng.randrange(1, 3)):
        spots = []
        for i in range(len(body) + 1):
            names = [(s[1], s[2]) for s in body[:i] if s[0] == "decl" and s[2] in (I32S, I32M)]
            if names:
                spots.append((i, names))
        if not spots:
            return
        i, names = rng.choice(spots)
        r, t = rng.choice(names)
        mut = t == I32M
        c = f"kr{k + 1}"
        body.insert(i, ("decl", c, ("&mut", "fn") if mut else ("&", "fn"), ("closure", mut, ("deref", r))))
        call = ("callc", c, "mut" if mut else "fn")
        for _ in range(rng.randrange(1, 3)):
            j = rng.randrange(i + 1, len(body) + 1)
            target = body[j] if j < len(body) else None
            if target and target[0] in ("while", "if") and rng.random() < 0.5:
                body[j] = (target[0], [call, *target[1]], *target[2:])
            else:
                body.insert(j, call)


def add_view_shapes(rng, body, params):
    """HX1.3: render the DF.2 / DF.2b view parameters as other shapes with the same model
    semantics: `w` -> `wo: &mut OView` (store through a nested field `wo.i.v`), `x` -> `xo:
    &mut OMView` (`xo.i.m = move xo.i.m`) or `xs: &mut SMView` (a SliceMut field:
    `xs.s = (move xs.s)[0..1]`, reborrow `&mut xs.s[0]`). Own stream; renames only."""
    names = {n for n, _ in params}
    rename = {}
    if "w" in names and rng.random() < 0.5:
        rename["w"] = ("wo", ("&mut", "OView"))
    if "x" in names:
        roll = rng.random()
        if roll < 0.35:
            rename["x"] = ("xo", ("&mut", "OMView"))
        elif roll < 0.7:
            rename["x"] = ("xs", ("&mut", "SMView"))
    if not rename:
        return body, params

    def walk(v):
        if isinstance(v, str):
            return rename[v][0] if v in rename else v
        if isinstance(v, list):
            return [walk(x) for x in v]
        if isinstance(v, tuple):
            return tuple(walk(x) for x in v)
        return v

    params = [(rename[n][0], rename[n][1]) if n in rename else (n, t) for n, t in params]
    return walk(body), params


def generate(seed):
    return Gen(seed).program()
