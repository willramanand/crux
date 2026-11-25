"""Borrow-checker probe shapes (borrow-sparse.md sp1).

One source of truth for the programs the borrow tests, the differential harness (borrow_diff.py) and the bench
(scripts/borrow_bench.py) feed the compiler: the D106 scaling shapes, the loan chain, the budget fixtures, and the
R4a+ additions (breaks / indirect / reborrows / defers). The probe builders return declarations without a `module`
line or `fn main()` (`loan_chain` and `liveness_depth_cases` are complete modules); `scaling_probes(n)` maps each
shape name to a body for `"module <name>; " + body` (`fn main() {}` included); `budget_cases()` bodies get
`"module <name>; " + body + " fn main() {}"`.
"""


BUDGET_LAYERS=("struct L0 { v: Result<u8, u8>; } "
               +"".join(f"struct L{i} {{ a: L{i - 1}; b: L{i - 1}; }} " for i in range(1, 17)))


def loan_chain(n, tail="", wrap=0):
    """Each round of this loop carries the loan of y one link further down the chain
    r0 <- r1 <- ... <- rN, so it takes N + 1 rounds to converge, and the verdict depends on
    reaching the end: writing y while rN is live is a conflict only once the loan reached rN.
    `wrap` nests the loop in that many enclosing loops; `tail` follows them."""
    loop="while (x < 10) {"+"".join(f"r{i} = r{i-1};" for i in range(n,0,-1))+"r0 = &y;}"
    for _ in range(wrap):
        loop="while (flag) {"+loop+"}"
    return ("module loop_rounds; fn f(flag: bool): i32 { var x: i32 = 0; var y: i32 = 0;"
            +"".join(f"var r{i}: &i32 = &x;" for i in range(n+1))+loop+tail
            +f"discard r{n}; return 0; }} fn main() {{}}")


def liveness_depth_cases(depth):
    """Audit #4 shapes (r4-foundations.md a3): one reference carried through `depth` nested
    loops, and a loan chain one link per loop level (borrow-stopgap.md "nested loops")."""
    nested=("module lw_nested; fn f(flag: bool) { var x: i32 = 0; var y: i32 = 0; var r: &i32 = &x;"
            +"while (flag) { discard r; r = &y; "*depth+"discard r; "+"} "*depth+"} fn main() {}")
    chain=("module lw_chain; fn f(c: bool) { var x: i32 = 0; var y: i32 = 0; "
           +"".join(f"var r{i}: &i32 = &x; " for i in range(depth+1))
           +"".join(f"while (c) {{ r{i} = r{i - 1}; " for i in range(1,depth+1))
           +"r0 = &y; "+"} "*depth+f"discard r{depth}; }} fn main() {{}}")
    return {"nested":nested,"chain":chain}


def nested_borrows(n):
    """`g`: n nested loops, loop i reading b_i = &a_i declared just before it (scaling probe
    nloops2): borrow work units cubic in n under the a4 engine (D142)."""
    return ("fn g(c: bool) { "
            +"".join(f"var a{i}: i32 = {i}; let b{i}: &i32 = &a{i}; while (c) {{ discard b{i}; " for i in range(n))
            +"} "*n+"}")


def borrowers(n):
    """`g`: n locals `let b_i: &i32 = &a;`, none used later, then n `if (c) { }` (scaling probe
    borrowers): every branch prunes the borrowers."""
    return ("fn g(c: bool) { var a: i32 = 0; "
            +"".join(f"let b{i}: &i32 = &a; " for i in range(n))+"if (c) { } "*n+"}")


def partial_moves(n, order=None):
    """`g`: a struct of n noncopyable fields, the first n - 1 moved out one by one (in `order`,
    default ascending), then the last read n times (scaling probe partialmoves; R4a.8 security
    review: every access scanned every moved field, n^2 off the meter)."""
    fields="".join(f"f{i}: own Item; " for i in range(n))
    init=", ".join(f"f{i}: new Item {{ v: {i} }}" for i in range(n))
    moves="".join(f"discard move s.f{i}; " for i in (order or range(n-1)))
    reads="".join(f"let r{i}: i32 = s.f{n-1}.v; " for i in range(n))
    return (f"struct Item {{ v: i32; }} struct Many {{ {fields}}} "
            f"fn g() {{ let s = Many {{ {init} }}; {moves}{reads}discard move s.f{n-1}; }}")


def live_borrowers(n):
    """`g`: borrowers(n) with every b_i used after the branches: all n stay live, so each
    prune scans them all (units quadratic in n: a budget shape, not a scaling probe)."""
    return ("fn g(c: bool) { var a: i32 = 0; "
            +"".join(f"let b{i}: &i32 = &a; " for i in range(n))+"if (c) { } "*n
            +"".join(f"discard b{i}; " for i in range(n))+"}")


def wide_match(n):
    """`g`: a statement `match` of n arms over an n-variant enum (scaling probe widematch): one
    block with n successors, each arm block joining the one predecessor edge."""
    return ("enum W { "+"".join(f"v{i}, " for i in range(n))+"} fn g(e: W) { var t: i32 = 0; match e { "
            +"".join(f".v{i} => {{ t += {i}; }} " for i in range(n))+"} }")


def breaks(n):
    """`g`: n references live around a loop with n `if (c) { break; }` (R4a+ probe breaks): every
    break leaves the loop with all n references live (each is read at the top of the body)."""
    return ("fn g(c: bool) { var a: i32 = 0; "
            +"".join(f"let b{i}: &i32 = &a; " for i in range(n))
            +"while (c) { "+"".join(f"discard b{i}; " for i in range(n))+"if (c) { break; } "*n+"} }")


def indirect(n):
    """`g`: n optionals each written through a `&mut` (R4a+ probe indirect): `var o_i: i32? = null; let
    r_i = &mut o_i; *r_i = 1;` is an indirect def of o_i (the Optional tag), n times."""
    return ("fn g() { "
            +"".join(f"var o{i}: i32? = null; let r{i} = &mut o{i}; *r{i} = 1; " for i in range(n))+"}")


def reborrows(n):
    """`g`: a chain of n reborrows `r_i = &mut *r_{i-1}` (R4a+ probe reborrows), the last one
    written: every link holds a loan of `x` through the one before it."""
    return ("fn g() { var x: i32 = 0; let r0: &mut i32 = &mut x; "
            +"".join(f"let r{i}: &mut i32 = &mut *r{i-1}; " for i in range(1,n))
            +f"*r{n-1} = 1; }}")


def defers(n):
    """`g`: n `defer` statements in one scope, each holding a loan of `a` (R4a+ probe defers): the
    deferred calls' arguments live until the scope exits, so n loans stay held."""
    return ("fn peek(x: &i32) {} fn g() { var a: i32 = 0; "
            +"".join("defer peek(&a); " for _ in range(n))+"}")


def repoint(n):
    """`g`: n references r_i = &x_i, each in turn repointed (`r_i = &y`) and its old target
    written, all read at the end (sp7 slice 4 probe repoint, D433 seam trigger): every write is
    a conflict query with n live holders. Not in scaling_probes (bench / diff corpus unchanged,
    D442): `gated_probes` feeds it to the borrow_scaling gate."""
    return ("fn g() { var y: i32 = 0; "
            +"".join(f"var x{i}: i32 = {i}; var r{i}: &i32 = &x{i}; " for i in range(n))
            +"".join(f"r{i} = &y; x{i} = 1; " for i in range(n))
            +"".join(f"discard r{i}; " for i in range(n))+"}")


def stores(n, reject=False):
    """`g`: n references r_i = &x_i, each repointed through `memory::replace(&mut r_i, &y)` and
    swapped with its neighbour (SA.12 store-into-`&mut` rule, sa12-store-loans.md): every r_i
    ends up holding loans of x_i, x_(i+1) and y, all read at the end. `reject` writes y while
    they live (E0202). A complete module body; not in scaling_probes (bench corpus unchanged)."""
    return ("import std::memory; fn g() { var y: i32 = 0; "
            +"".join(f"var x{i}: i32 = {i}; var r{i}: &i32 = &x{i}; " for i in range(n + 1))
            +"".join(f"let o{i} = memory::replace(&mut r{i}, &y); memory::swap(&mut r{i}, &mut r{i + 1}); "
                     for i in range(n))
            +("y = 1; " if reject else "")
            +"".join(f"discard r{i}; discard o{i}; " for i in range(n))+"} fn main() {}")


def matrix_shapes(n):
    """HX1.3 matrix shapes at size n (hx1-hardening.md HX1.3), each an accept and a reject (one
    conflicting access while everything is live): {name: complete module body}. Not in
    scaling_probes (bench corpus unchanged); borrow_diff's shapes corpus diffs them.
      ref_fields  n ref structs with a drop fn, a reborrow through each field, all written at the end
                  (reject: a field overwrite drops one under its live reborrow)
      closures    n `&i32` captured by copy + n `&mut i32` captured as reborrows, all called at the
                  end (reject: a write under a live copy capture)
      splits      split_first_mut peeled n times, every item written at the end (reject: an owner
                  write under live items). Sound but E0202 today: a chained split's result loan
                  covers the earlier items (precision row in hardening-debt.md, HX2)
      views       n StringViews of one String, all read at the end (reject: a push under them)"""
    def both(head, body, tail, bad):
        return {"": head + body + tail, "-reject": head + body + bad + tail}
    out = {}
    ref = both("ref struct G { r: &mut i32; } drop fn G(self: &mut G) { *self.r += 1; } fn g() { "
               + "".join(f"var x{i}: i32 = {i}; var y{i}: i32 = 0; var t{i} = G {{ r: &mut x{i} }}; "
                         f"let p{i} = &mut *t{i}.r; " for i in range(n)),
               "".join(f"*p{i} = 1; " for i in range(1, n)),
               "*p0 = 1; } fn main() {}", "t0 = G { r: &mut y0 }; ")
    clo = both("fn g() { "
               + "".join(f"var a{i}: i32 = {i}; var b{i}: i32 = {i}; let r{i} = &a{i}; let m{i} = &mut b{i}; "
                         f"let k{i} = fn(): i32 => *r{i}; var j{i} = fn() {{ *m{i} += 1; }}; "
                         for i in range(n)),
               "".join(f"j{i}(); " for i in range(n)),
               "".join(f"discard k{i}(); " for i in range(n)) + "} fn main() {}", "a0 = 7; ")
    spl = both("import std::slice; fn g() { var xs: i32[" + str(n + 1) + "] = [0; " + str(n + 1) + "]; "
               "let s0 = slice::split_first_mut<i32>(&mut xs); let p0 = move s0.first; "
               + "".join(f"let s{i} = slice::split_first_mut<i32>(move s{i - 1}.rest); "
                         f"let p{i} = move s{i}.first; " for i in range(1, n)),
               "",
               "".join(f"*p{i} += 1; " for i in range(n)) + "} fn main() {}", "xs[0] = 5; ")
    vw = both("import std::string::String; fn g() { var t: String = String.from(\"abc\"); "
              + "".join(f"let v{i} = t.view(); " for i in range(n)),
              "",
              "".join(f"discard v{i}.byte_len(); " for i in range(n)) + "} fn main() {}", "t.push('d'); ")
    for name, pair in (("ref_fields", ref), ("closures", clo), ("splits", spl), ("views", vw)):
        for suffix, text in pair.items():
            out[name + suffix] = text
    return out


def gated_probes(n):
    """scaling_probes(n) + the gate-only probes (repoint): {shape name: body}, same form."""
    return scaling_probes(n) | {"repoint":repoint(n)+" fn main() {}"}


def scaling_probes(n):
    """D106 shapes (borrow-stopgap.md S1 table + audit #4) + the R4a+ probes at size n: {shape name: body}, each
    body completed by `"module <name>; " + body` (its own `fn main() {}` included)."""
    layers=BUDGET_LAYERS
    depth=liveness_depth_cases(n)
    return {
        "whiles":layers+"fn g(x: L16, c: bool) { "+"while (c) {} "*n+"discard x; } fn main() {}",
        "seqloops":"fn g(c: bool) { "+"".join(f"var a{i}: i32 = 0; while (c) {{ a{i} += 1; }} " for i in range(n))+"} fn main() {}",
        "widematch":wide_match(n)+" fn main() {}",
        "borrowers":borrowers(n)+" fn main() {}",
        "partialmoves":partial_moves(n)+" fn main() {}",
        "nloops2":nested_borrows(n)+" fn main() {}",
        "nloops3":depth["chain"].split(";",1)[1],
        "discards":layers+"fn mk(): L16 { return mk(); } fn g() { "+"discard mk(); "*n+"} fn main() {}",
        "chain":loan_chain(n).split(";",1)[1],
        "depth":depth["nested"].split(";",1)[1],
        "breaks":breaks(n)+" fn main() {}",
        "indirect":indirect(n)+" fn main() {}",
        "reborrows":reborrows(n)+" fn main() {}",
        "defers":defers(n)+" fn main() {}",
    }


def budget_cases():
    """Over-budget shapes under the a4 engine (D142: superlinear, bounded by the budget). The
    borrow-stopgap.md Problem shapes whiles / seqloops / discards now fit (linear, gated by
    test_borrow_scaling). R4a.5 recalibration (borrow-stopgap.md Notes R4a.5): every
    over-budget shape refuses within D87's 10 s Debug CPU, the loan chain included (~2.1 s;
    the ~10 s seen at a4 did not reproduce). R4a+.7 (sp7g, borrow-stopgap.md Notes): under the
    sparse engine only live borrowers still refuses (1.7 s Debug); loan chain / nested loops fit."""
    chain="var x: i32 = 0; var y: i32 = 0; "+"".join(f"var r{i}: &i32 = &x; " for i in range(481))
    for i in range(1,481):
        chain+=f"while (c) {{ r{i} = r{i - 1}; "
    chain+="r0 = &y; "+"}"*480+" discard r480;"
    return {
        # 240-link loan chain (10.5M units lifted): ~3 s Debug to refuse. sp3: was 160 links
        # (21.5M), most of it the a3 liveness worklist; without it 160 links fit the budget.
        # sp6e3 (D409): the sparse engine fits it (186K units; borrow_diff `expected budget`,
        # test_borrow_work_budget expects accept under SPARSE);
        # 1920 links refuse under both but CROSSCHECK's shadow takes > 90 s per run there.
        "loan chain": ("f",loan_chain(240).split(";",1)[1].rsplit(" fn main()",1)[0]),
        # A loan chain carried one level per nested loop (nloops3), 480 levels (6.3M units
        # lifted): ~7 s Debug to refuse. sp3: was 240 levels (7.6M, ~0.8 s), most of it the a3
        # liveness worklist's cheap units; its forward units cost more CPU each (sp7 recalibrates).
        # sp7g (D446): the sparse engine fits it (157988 units, linear since sp7 3b-4b): an
        # accept pin under SPARSE, a refusal under DENSE.
        "nested loops": ("g","fn g(c: bool) { "+chain+" }"),
        # 3000 borrowers all live across 3000 branches: every prune scans them (n^2 units,
        # refused after ~1 s Debug). Before the scans were metered it was accepted: 10.6 s
        # Debug at 2000, units linear.
        "live borrowers": ("g",live_borrowers(3000)),
    }
