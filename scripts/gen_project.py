"""Seeded, deterministic generator of a large Crux project plus reference twins (fast-builds P1
steps 1-2): C, C++, Rust, Go and C3.

All trees come from one internal program model, so they share semantics and exit code; a Python
reference evaluator runs the same model, proves every operation stays in range (Crux and Rust debug
trap on overflow and bounds, C does not) and records the expected exit code in `project.json`.

Twin layout (each mirrors the Crux package / module structure; build commands live in
scripts/benchmark_builds.py, which also matches debug info (none) and opt level per twin):
  crux/<pkg>/src/unit{k}.cx     crux packages with path dependencies
  c/pkg{p}/unit{k}.{h,c}        C11, plus c/sources.rsp
  cpp/pkg{p}/unit{k}.{hpp,cpp}  C++20: namespace per module, std::array, std::span, enum class
  rust/<pkg>/src/unit{k}.rs     cargo workspace, one crate per package, `mod` per module
  go/pkg{p}/unit{k}/unit{k}.go  one Go module, one package per Crux module
  c3/pkg{p}/unit{k}.c3          one C3 project (c3/project.json), module per Crux module

Shape (docs/architecture/fast-builds.md "Budgets"): ~500 formatted lines per module; 10k = 20
modules / 1 package, 100k = 200 / 4, 1M = 2000 / 16; import DAG depth 8-12 with every module
imported (the loader is import-driven), preferential fan-in plus one level-0 hub imported by ~5%
of modules. Generated text is `crux fmt` stable; a line is one newline-terminated line of
formatted output.

Execution: each module's `pub fn run{k}` calls every fn of its module once, then `run` of the
modules it owns (each module is owned by its lowest-index importer); `main` runs the DAG roots.
So every generated fn executes (equal twin exits cover all emitted code) and dynamic calls stay
linear in size; guarded cross-module calls (the fan-in) add a bounded cascade on top.

Edit ops are pure functions of (seed, shape, op): rerunning with `--edit OP` into an existing
output directory rewrites only the files whose bytes change (mtimes of the rest are kept), and
`--edit none` restores the base project. body / leaf / public always change the result
(`expected_total`); layout only permutes struct fields. Every op applies to every twin.
  body    `+ 1` in a private fn body of a mid-DAG module          (one source file per twin)
  public  extra parameter on a pub fn of a module imported by ~5% of modules (+ all call sites)
  layout  field order of a mid-DAG module's pub struct            (.cx, .h, .hpp, .rs, .go, .c3;
          C++ designated initializers follow declaration order, so its .cpp construction sites too)
  leaf    `+ 1` in a pub fn body of the most-imported leaf        (one source file per twin)
`--salt N` (default 1, body / leaf / public) makes the edit's constant N (`+ N`; public: call-site
arguments + N - 1), so repeated benchmark samples never hit a content-keyed cache. Salt 1 = the
plain op's bytes.

Step 1b removed cruxc's program-size caps (128 modules, 16 MiB of module source), so 100k / 1M
build as Crux too.

`--generics` (R4c c8, G9) adds to each Crux module a generic `Cell{k}<T>` with `pack{k}` / `pick{k}`
used at u64 and u32 (own module + each owned child: cross-module instances); `--generics mono` emits the
same code hand-monomorphized (`Cell{k}U64`, `pack{k}U32`, ..). Both are identities on the result, so
the twins and `expected_total` are unchanged; compare the two Crux trees for compile time + code size.

`--shape vortex` (fast-builds-p2.md a1): the generic-heavy Vortex project (Crux + C++ twins, ~400k
main lines + ~350k `test` lines, 1500 modules / 12 packages) from scripts/gen_vortex.py; `--size` is
ignored (size label "vortex"), `--edit` also takes `test`. The classic shape's bytes are unchanged.

Usage: python -I scripts/gen_project.py --size 10k --seed 1 --out DIR [--edit OP] [--salt N]
       [--generics [generic|mono]] [--shape classic|vortex]
"""
import argparse
import hashlib
import json
from pathlib import Path
import sys

# Rule: any change to the output bytes for a given (seed, shape, op) -> bump FORMAT_VERSION and
# re-pin the digests in tests/test_gen_project.py (benchmark results are only comparable across
# runs of the same format version). 2 = twins added; crux/ and c/ bytes identical to version 1.
# 3 = L1: crux/ slices with `xs[a..b]` (the `.slice(a, b)` method is gone, D-C205); c/ unchanged.
FORMAT_VERSION = 3
SIZES = {"10k": (10_000, 20, 1), "100k": (100_000, 200, 4), "1M": (1_000_000, 2000, 16)}
EDITS = ("none", "body", "public", "layout", "leaf")
MOD = 1000003          # every running total is reduced below this
U64 = (1 << 64) - 1
CALL_LIMIT = 2_000_000  # dynamic calls the reference evaluator accepts
CELLS = 8              # array length in the cell statements


class Rng:
    """splitmix64: stable across Python versions (unlike random.choice/shuffle/randrange)."""

    def __init__(self, seed):
        self.state = seed & U64

    def next(self):
        self.state = (self.state + 0x9E3779B97F4A7C15) & U64
        z = self.state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & U64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & U64
        return z ^ (z >> 31)

    def below(self, n):
        return self.next() % n

    def between(self, low, high):
        return low + self.below(high - low + 1)

    def pick(self, items):
        return items[self.below(len(items))]

    def weighted(self, items, weights):
        total = sum(weights)
        roll = self.below(total)
        for item, weight in zip(items, weights):
            if roll < weight:
                return item
            roll -= weight
        raise AssertionError("unreachable")


def check(value):
    """Reference-evaluator guard: Crux traps outside u64, so the model must never get there."""
    if not 0 <= value <= U64:
        raise OverflowError(f"generated program leaves u64: {value}")
    return value


# ---------------------------------------------------------------------------------------------
# Program model. Statements emit Crux and C text at an indent and execute in the evaluator.


class Ctx:
    def __init__(self, program):
        self.program = program
        self.calls = 0
        self.reached = set()  # Fn objects executed at least once


class Stmt:
    """One statement in every twin: crux / c / cpp / rust / go / c3 return lines, run executes."""

    def crux(self, fn):
        raise NotImplementedError

    def c(self, fn):
        raise NotImplementedError

    def cpp(self, fn):
        raise NotImplementedError

    def rust(self, fn):
        raise NotImplementedError

    def go(self, fn):
        raise NotImplementedError

    def c3(self, fn):
        raise NotImplementedError

    def run(self, env, ctx):
        raise NotImplementedError


class Seed(Stmt):
    """First statement of every fn; `offset` (0 in the base) is the body/leaf edits' constant."""

    def __init__(self, modulus):
        self.modulus = modulus
        self.offset = 0

    def crux(self, fn):
        extra = f" + {self.offset}" if self.offset else ""
        return [f"var total: u64 = value % {self.modulus} + record.alpha + (record.gamma as u64){extra};"]

    def c(self, fn):
        extra = f" + {self.offset}u" if self.offset else ""
        return [f"uint64_t total = value % {self.modulus}u + record.alpha + (uint64_t)record.gamma{extra};"]

    def cpp(self, fn):
        extra = f" + {self.offset}u" if self.offset else ""
        return [f"std::uint64_t total = value % {self.modulus}u + record.alpha + "
                f"std::uint64_t{{record.gamma}}{extra};"]

    def rust(self, fn):
        extra = f" + {self.offset}" if self.offset else ""
        return [f"let mut total: u64 = value % {self.modulus} + record.alpha + (record.gamma as u64){extra};"]

    def go(self, fn):
        extra = f" + {self.offset}" if self.offset else ""
        return [f"var total uint64 = value%{self.modulus} + record.Alpha + uint64(record.Gamma){extra}"]

    def c3(self, fn):
        extra = f" + {self.offset}" if self.offset else ""
        return [f"ulong total = value % {self.modulus} + record.alpha + (ulong)record.gamma{extra};"]

    def run(self, env, ctx):
        record = env["record"]
        env["total"] = check(env["value"] % self.modulus + record["alpha"] + record["gamma"] + self.offset)


class Bias(Stmt):
    """The `public` edit's new parameter, folded into the total."""

    def crux(self, fn):
        return ["total = (total + adjustment % 7) % 1000003;"]

    def c(self, fn):
        return ["total = (total + adjustment % 7u) % 1000003u;"]

    cpp = c

    def rust(self, fn):
        return ["total = (total + adjustment % 7) % 1000003;"]

    def go(self, fn):
        return ["total = (total + adjustment%7) % 1000003"]

    c3 = rust

    def run(self, env, ctx):
        env["total"] = check(env["total"] + env["adjustment"] % 7) % MOD


class Cells(Stmt):
    def __init__(self, slot, seed, factor, start, stop):
        self.slot, self.seed, self.factor, self.start, self.stop = slot, seed, factor, start, stop

    def crux(self, fn):
        name = f"cells{self.slot}"
        return [
            f"var {name}: u64[{CELLS}] = [total % {self.seed}; {CELLS}];",
            f"for (var index: usize = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = ({name}[index] * {self.factor} + (index as u64)) % 65521;",
            f"    total += {name}[index];",
            "}",
            f"total = (total + accumulate{fn.module.index}({name}[{self.start}..{self.stop}])) % 1000003;",
        ]

    def c(self, fn):
        name = f"cells{self.slot}"
        return [
            f"uint64_t {name}[{CELLS}];",
            f"for (size_t index = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = total % {self.seed}u;",
            "}",
            f"for (size_t index = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = ({name}[index] * {self.factor}u + (uint64_t)index) % 65521u;",
            f"    total += {name}[index];",
            "}",
            f"total = (total + accumulate{fn.module.index}({name} + {self.start}, "
            f"{self.stop - self.start})) % 1000003u;",
        ]

    def cpp(self, fn):
        name = f"cells{self.slot}"
        return [
            f"std::array<std::uint64_t, {CELLS}> {name};",
            f"{name}.fill(total % {self.seed}u);",
            f"for (std::size_t index = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = ({name}[index] * {self.factor}u + index) % 65521u;",
            f"    total += {name}[index];",
            "}",
            f"total = (total + accumulate{fn.module.index}(std::span<const std::uint64_t>({name})"
            f".subspan({self.start}, {self.stop - self.start}))) % 1000003u;",
        ]

    def rust(self, fn):
        name = f"cells{self.slot}"
        return [
            f"let mut {name}: [u64; {CELLS}] = [total % {self.seed}; {CELLS}];",
            f"for index in 0..{CELLS}usize {{",
            f"    {name}[index] = ({name}[index] * {self.factor} + (index as u64)) % 65521;",
            f"    total += {name}[index];",
            "}",
            f"total = (total + accumulate{fn.module.index}(&{name}[{self.start}..{self.stop}])) % 1000003;",
        ]

    def go(self, fn):
        name = f"cells{self.slot}"
        return [
            f"var {name} [{CELLS}]uint64",
            f"for index := 0; index < {CELLS}; index += 1 {{",
            f"\t{name}[index] = total % {self.seed}",
            "}",
            f"for index := 0; index < {CELLS}; index += 1 {{",
            f"\t{name}[index] = ({name}[index]*{self.factor} + uint64(index)) % 65521",
            f"\ttotal += {name}[index]",
            "}",
            f"total = (total + accumulate{fn.module.index}({name}[{self.start}:{self.stop}])) % 1000003",
        ]

    def c3(self, fn):
        name = f"cells{self.slot}"
        return [
            f"ulong[{CELLS}] {name};",
            f"for (usz index = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = total % {self.seed};",
            "}",
            f"for (usz index = 0; index < {CELLS}; index += 1) {{",
            f"    {name}[index] = ({name}[index] * {self.factor} + (ulong)index) % 65521;",
            f"    total += {name}[index];",
            "}",
            f"total = (total + accumulate{fn.module.index}({name}[{self.start}:{self.stop - self.start}]))"
            " % 1000003;",
        ]

    def run(self, env, ctx):
        total = env["total"]
        cells = [total % self.seed] * CELLS
        for index in range(CELLS):
            cells[index] = check(cells[index] * self.factor + index) % 65521
            total = check(total + cells[index])
        ctx.calls += 1
        env["total"] = check(total + sum(cells[self.start:self.stop])) % MOD


class Flag(Stmt):
    def __init__(self, slot, modulus, residue, limit, bonus, factor):
        self.slot, self.modulus, self.residue = slot, modulus, residue
        self.limit, self.bonus, self.factor = limit, bonus, factor

    def crux(self, fn):
        name = f"flag{self.slot}"
        return [
            f"let {name}: bool = total % {self.modulus} == {self.residue};",
            f"if ({name} || record.beta > {self.limit}) {{",
            f"    total = (total + {self.bonus}) % 1000003;",
            "} else {",
            f"    total = total * {self.factor} % 1000003;",
            "}",
        ]

    def c(self, fn):
        name = f"flag{self.slot}"
        return [
            f"bool {name} = total % {self.modulus}u == {self.residue}u;",
            f"if ({name} || record.beta > {self.limit}u) {{",
            f"    total = (total + {self.bonus}u) % 1000003u;",
            "} else {",
            f"    total = total * {self.factor}u % 1000003u;",
            "}",
        ]

    cpp = c

    def rust(self, fn):
        name = f"flag{self.slot}"
        return [
            f"let {name}: bool = total % {self.modulus} == {self.residue};",
            f"if {name} || record.beta > {self.limit} {{",
            f"    total = (total + {self.bonus}) % 1000003;",
            "} else {",
            f"    total = total * {self.factor} % 1000003;",
            "}",
        ]

    def go(self, fn):
        name = f"flag{self.slot}"
        return [
            f"{name} := total%{self.modulus} == {self.residue}",
            f"if {name} || record.Beta > {self.limit} {{",
            f"\ttotal = (total + {self.bonus}) % 1000003",
            "} else {",
            f"\ttotal = total * {self.factor} % 1000003",
            "}",
        ]

    def c3(self, fn):
        name = f"flag{self.slot}"
        return [
            f"bool {name} = total % {self.modulus} == {self.residue};",
            f"if ({name} || record.beta > {self.limit}) {{",
            f"    total = (total + {self.bonus}) % 1000003;",
            "} else {",
            f"    total = total * {self.factor} % 1000003;",
            "}",
        ]

    def run(self, env, ctx):
        total = env["total"]
        if total % self.modulus == self.residue or env["record"]["beta"] > self.limit:
            env["total"] = check(total + self.bonus) % MOD
        else:
            env["total"] = check(total * self.factor) % MOD


class Choose(Stmt):
    def __init__(self, slot, idle, modulus):
        self.slot, self.idle, self.modulus = slot, idle, modulus

    def crux(self, fn):
        k = fn.module.index
        return [
            f"let mode{self.slot} = classify{k}(total);",
            f"let bonus{self.slot}: u64 = match mode{self.slot} {{",
            f"    .idle => {self.idle},",
            f"    .scaled {{ factor }} => factor % {self.modulus},",
            "};",
            f"total = (total + bonus{self.slot}) % 1000003;",
        ]

    def c(self, fn):
        k = fn.module.index
        return [
            f"Mode{k} mode{self.slot} = classify{k}(total);",
            f"uint64_t bonus{self.slot} = mode{self.slot}.tag == 0 ? {self.idle}u : "
            f"mode{self.slot}.factor % {self.modulus}u;",
            f"total = (total + bonus{self.slot}) % 1000003u;",
        ]

    def cpp(self, fn):
        k = fn.module.index
        return [
            f"const Mode{k} mode{self.slot} = classify{k}(total);",
            f"const std::uint64_t bonus{self.slot} = mode{self.slot}.tag == ModeTag{k}::idle ? {self.idle}u : "
            f"mode{self.slot}.factor % {self.modulus}u;",
            f"total = (total + bonus{self.slot}) % 1000003u;",
        ]

    def rust(self, fn):
        k = fn.module.index
        return [
            f"let mode{self.slot} = classify{k}(total);",
            f"let bonus{self.slot}: u64 = match mode{self.slot} {{",
            f"    Mode{k}::Idle => {self.idle},",
            f"    Mode{k}::Scaled {{ factor }} => factor % {self.modulus},",
            "};",
            f"total = (total + bonus{self.slot}) % 1000003;",
        ]

    def go(self, fn):
        k = fn.module.index
        return [
            f"mode{self.slot} := classify{k}(total)",
            f"var bonus{self.slot} uint64 = {self.idle}",
            f"if mode{self.slot}.tag != 0 {{",
            f"\tbonus{self.slot} = mode{self.slot}.factor % {self.modulus}",
            "}",
            f"total = (total + bonus{self.slot}) % 1000003",
        ]

    def c3(self, fn):
        k = fn.module.index
        return [
            f"Mode{k} mode{self.slot} = classify{k}(total);",
            f"ulong bonus{self.slot} = mode{self.slot}.tag == 0 ? {self.idle} : "
            f"mode{self.slot}.factor % {self.modulus};",
            f"total = (total + bonus{self.slot}) % 1000003;",
        ]

    def run(self, env, ctx):
        ctx.calls += 1
        mode = classify(env["module"], env["total"])
        bonus = self.idle if mode is None else mode % self.modulus
        env["total"] = check(env["total"] + bonus) % MOD


class Spin(Stmt):
    def __init__(self, slot, rounds, factor):
        self.slot, self.rounds, self.factor = slot, rounds, factor

    def crux(self, fn):
        name = f"round{self.slot}"
        return [
            f"var {name}: u64 = 0;",
            f"while ({name} < {self.rounds}) {{",
            f"    total = (total * {self.factor} + {name}) % 1000003;",
            f"    {name} += 1;",
            "}",
        ]

    def c(self, fn):
        name = f"round{self.slot}"
        return [
            f"uint64_t {name} = 0;",
            f"while ({name} < {self.rounds}u) {{",
            f"    total = (total * {self.factor}u + {name}) % 1000003u;",
            f"    {name} += 1;",
            "}",
        ]

    def cpp(self, fn):
        return ["std::" + line if line.startswith("uint64_t") else line for line in self.c(fn)]

    def rust(self, fn):
        name = f"round{self.slot}"
        return [
            f"let mut {name}: u64 = 0;",
            f"while {name} < {self.rounds} {{",
            f"    total = (total * {self.factor} + {name}) % 1000003;",
            f"    {name} += 1;",
            "}",
        ]

    def go(self, fn):
        name = f"round{self.slot}"
        return [
            f"var {name} uint64 = 0",
            f"for {name} < {self.rounds} {{",
            f"\ttotal = (total*{self.factor} + {name}) % 1000003",
            f"\t{name} += 1",
            "}",
        ]

    def c3(self, fn):
        name = f"round{self.slot}"
        return [
            f"ulong {name} = 0;",
            f"while ({name} < {self.rounds}) {{",
            f"    total = (total * {self.factor} + {name}) % 1000003;",
            f"    {name} += 1;",
            "}",
        ]

    def run(self, env, ctx):
        total = env["total"]
        for index in range(self.rounds):
            total = check(total * self.factor + index) % MOD
        env["total"] = total


class Local(Stmt):
    """Unconditional call to an earlier private helper of the same module."""

    def __init__(self, callee, modulus):
        self.callee, self.modulus = callee, modulus

    def crux(self, fn):
        return [f"total = (total + {self.callee.name}(total % {self.modulus}, record)) % 1000003;"]

    def c(self, fn):
        return [f"total = (total + {self.callee.cname}(total % {self.modulus}u, record)) % 1000003u;"]

    cpp = c

    def rust(self, fn):
        return [f"total = (total + {self.callee.name}(total % {self.modulus}, record)) % 1000003;"]

    def go(self, fn):
        return [f"total = (total + {self.callee.goname}(total%{self.modulus}, record)) % 1000003"]

    c3 = rust

    def run(self, env, ctx):
        result = call(self.callee, env["total"] % self.modulus, env["record"], None, ctx)
        env["total"] = check(env["total"] + result) % MOD


class Cross(Stmt):
    """Guarded call to a pub fn of an imported module, building that module's record."""

    def __init__(self, slot, callee, modulus, residue, alpha, beta, gamma, adjustment):
        self.slot, self.callee, self.modulus, self.residue = slot, callee, modulus, residue
        self.alpha, self.beta, self.gamma, self.adjustment = alpha, beta, gamma, adjustment

    def args(self, fn, suffix, mod="total % 1000"):
        extra = f", {self.adjustment + self.callee.bias_extra}{suffix}" if self.callee.biased else ""
        return f"{mod}{suffix}, peer{self.slot}{extra}"

    def crux(self, fn):
        target = self.callee.module
        alias = target.name
        return [
            f"if (total % {self.modulus} == {self.residue}) {{",
            f"    let peer{self.slot} = {alias}::Record{target.index} {{ alpha: total % {self.alpha}, "
            f"beta: {self.beta}, gamma: {self.gamma} }};",
            f"    let reply{self.slot} = {alias}::{self.callee.name}({self.args(fn, '')});",
            f"    total = (total + reply{self.slot}) % 1000003;",
            "}",
        ]

    def c(self, fn):
        target = self.callee.module
        return [
            f"if (total % {self.modulus}u == {self.residue}u) {{",
            f"    Record{target.index} peer{self.slot} = {{ .alpha = total % {self.alpha}u, "
            f".beta = {self.beta}u, .gamma = {self.gamma}u }};",
            f"    uint64_t reply{self.slot} = {self.callee.cname}({self.args(fn, 'u')});",
            f"    total = (total + reply{self.slot}) % 1000003u;",
            "}",
        ]

    def values(self, suffix):
        return {"alpha": f"total % {self.alpha}{suffix}", "beta": f"{self.beta}{suffix}",
                "gamma": f"{self.gamma}{suffix}"}

    def cpp(self, fn):
        target = self.callee.module
        ns = target.name
        values = self.values("u")
        # C++20 designated initializers must follow declaration order (the `layout` edit's order).
        init = ", ".join(f".{field} = {values[field]}" for field in target.fields)
        return [
            f"if (total % {self.modulus}u == {self.residue}u) {{",
            f"    const {ns}::Record{target.index} peer{self.slot}{{{init}}};",
            f"    const std::uint64_t reply{self.slot} = {ns}::{self.callee.name}({self.args(fn, 'u')});",
            f"    total = (total + reply{self.slot}) % 1000003u;",
            "}",
        ]

    def rust(self, fn):
        target = self.callee.module
        path = rust_path(fn.module.package, target)
        return [
            f"if total % {self.modulus} == {self.residue} {{",
            f"    let peer{self.slot} = {path}::Record{target.index} {{ alpha: total % {self.alpha}, "
            f"beta: {self.beta}, gamma: {self.gamma} }};",
            f"    let reply{self.slot} = {path}::{self.callee.name}({self.args(fn, '')});",
            f"    total = (total + reply{self.slot}) % 1000003;",
            "}",
        ]

    def go(self, fn):
        target = self.callee.module
        alias = target.name
        return [
            f"if total%{self.modulus} == {self.residue} {{",
            f"\tpeer{self.slot} := {alias}.Record{target.index}{{Alpha: total % {self.alpha}, "
            f"Beta: {self.beta}, Gamma: {self.gamma}}}",
            f"\treply{self.slot} := {alias}.{self.callee.goname}({self.args(fn, '', 'total%1000')})",
            f"\ttotal = (total + reply{self.slot}) % 1000003",
            "}",
        ]

    def c3(self, fn):
        target = self.callee.module
        return [
            f"if (total % {self.modulus} == {self.residue}) {{",
            f"    Record{target.index} peer{self.slot} = {{ .alpha = total % {self.alpha}, "
            f".beta = {self.beta}, .gamma = {self.gamma} }};",
            f"    ulong reply{self.slot} = {target.name}::{self.callee.name}({self.args(fn, '')});",
            f"    total = (total + reply{self.slot}) % 1000003;",
            "}",
        ]

    def run(self, env, ctx):
        total = env["total"]
        if total % self.modulus != self.residue:
            return
        record = {"alpha": total % self.alpha, "beta": self.beta, "gamma": self.gamma}
        adjustment = self.adjustment + self.callee.bias_extra if self.callee.biased else None
        result = call(self.callee, total % 1000, record, adjustment, ctx)
        env["total"] = check(total + result) % MOD


class Fn:
    def __init__(self, module, slot, public):
        self.module, self.slot, self.public = module, slot, public
        kind = "process" if public else "blend"
        self.name = f"{kind}{module.index}_{slot}"
        self.cname = self.name
        self.goname = self.name[0].upper() + self.name[1:] if public else self.name  # Go exports
        self.body = []
        self.biased = False  # `public` edit: extra `adjustment` parameter
        self.bias_extra = 0  # `public` edit salt - 1, added to every argument passed for it

    def params(self, c):
        k = self.module.index
        if c:
            extra = ", uint64_t adjustment" if self.biased else ""
            return f"uint64_t value, Record{k} record{extra}"
        extra = ", adjustment: u64" if self.biased else ""
        return f"value: u64, record: Record{k}{extra}"

    def crux(self):
        head = f"{'pub ' if self.public else ''}fn {self.name}({self.params(False)}): u64 {{"
        lines = [head]
        for stmt in self.body:
            lines += ["    " + line for line in stmt.crux(self)]
        return lines + ["    return total % 1000003;", "}"]

    def c_prototype(self):
        return f"{'' if self.public else 'static '}uint64_t {self.cname}({self.params(True)})"

    def c(self):
        lines = [self.c_prototype() + " {"]
        for stmt in self.body:
            lines += ["    " + line for line in stmt.c(self)]
        return lines + ["    return total % 1000003u;", "}"]

    def cpp_prototype(self):
        k = self.module.index
        extra = ", std::uint64_t adjustment" if self.biased else ""
        return (f"{'' if self.public else 'static '}std::uint64_t {self.name}(std::uint64_t value, "
                f"Record{k} record{extra})")

    def cpp(self):
        lines = [self.cpp_prototype() + " {"]
        for stmt in self.body:
            lines += ["    " + line for line in stmt.cpp(self)]
        return lines + ["    return total % 1000003u;", "}"]

    def rust(self):
        k = self.module.index
        extra = ", adjustment: u64" if self.biased else ""
        lines = [f"{'pub ' if self.public else ''}fn {self.name}(value: u64, record: Record{k}{extra}) -> u64 {{"]
        for stmt in self.body:
            lines += ["    " + line for line in stmt.rust(self)]
        return lines + ["    total % 1000003", "}"]

    def go(self):
        k = self.module.index
        extra = ", adjustment uint64" if self.biased else ""
        lines = [f"func {self.goname}(value uint64, record Record{k}{extra}) uint64 {{"]
        for stmt in self.body:
            lines += ["\t" + line for line in stmt.go(self)]
        return lines + ["\treturn total % 1000003", "}"]

    def c3(self):
        k = self.module.index
        extra = ", ulong adjustment" if self.biased else ""
        private = "" if self.public else " @private"
        lines = [f"fn ulong {self.name}(ulong value, Record{k} record{extra}){private} {{"]
        for stmt in self.body:
            lines += ["    " + line for line in stmt.c3(self)]
        return lines + ["    return total % 1000003;", "}"]


class Module:
    def __init__(self, index, level):
        self.index, self.level = index, level
        self.name = f"unit{index}"
        self.package = None
        self.imports = []   # Module objects, in import order
        self.importers = []
        self.children = []  # modules whose run{k} this module's run{k} calls (spanning tree)
        self.fns = []
        self.fields = ["alpha", "beta", "gamma"]  # `layout` edit rotates this order
        self.classify_factor = 0

    def pubs(self):
        return [fn for fn in self.fns if fn.public]

    def import_path(self, owner):
        if owner.package is self.package:
            return self.name
        return f"{self.package.alias}::{self.name}"


class Package:
    def __init__(self, index, app):
        self.index, self.app = index, app
        self.alias = f"pkg{index}"
        self.modules = []
        self.dependencies = []


FIELD_TYPES = {"alpha": ("u64", "uint64_t"), "beta": ("u64", "uint64_t"), "gamma": ("u32", "uint32_t")}


def classify(module, value):
    """Evaluator twin of classify{k}: None = .idle, else the .scaled factor."""
    if value % 3 == 0:
        return None
    return check(value * module.classify_factor) % 65521


def tick(ctx):
    ctx.calls += 1
    if ctx.calls > CALL_LIMIT:
        raise RuntimeError(f"dynamic call count exceeds {CALL_LIMIT}")


def call(fn, value, record, adjustment, ctx):
    tick(ctx)
    ctx.reached.add(fn)
    if (adjustment is not None) != fn.biased:
        raise AssertionError(f"argument mismatch calling {fn.name}")
    env = {"value": value, "record": record, "module": fn.module, "adjustment": adjustment}
    for stmt in fn.body:
        stmt.run(env, ctx)
    return env["total"] % MOD


RUN_ADJUSTMENT = 5  # `public` edit: the argument run{k} passes for the new parameter


def run_adjustment(fn):
    return RUN_ADJUSTMENT + fn.bias_extra


def run_record(fn):
    """Fixed per-call record constants of run{k} (no RNG, so they never shift the base)."""
    return {"alpha": None, "beta": (fn.slot * 7 + fn.module.index) % 99 + 1, "gamma": fn.slot % 50 + 1}


def run_module(module, value, ctx):
    """Evaluator twin of run{k}: every fn of the module once, then the owned modules' run."""
    tick(ctx)
    total = value
    for fn in module.fns:
        record = dict(run_record(fn), alpha=total % 1000)
        result = call(fn, total, record, run_adjustment(fn) if fn.biased else None, ctx)
        total = check(total + result) % MOD
    for child in module.children:
        total = check(total + run_module(child, total, ctx)) % MOD
    return total


# ---------------------------------------------------------------------------------------------
# Shape: levels, imports, packages, bodies. RNG consumption never depends on the edit op.


def build_model(seed, lines, modules, packages):
    rng = Rng(seed)
    depth = min(rng.between(8, 12), modules)
    units = [Module(i, i * depth // modules) for i in range(modules)]
    by_level = [[m for m in units if m.level == level] for level in range(depth)]

    # Imports: a chain edge to the level below (realizes the depth), cover every lower module
    # with at least one importer from the next level, then preferential extra edges (fan-in).
    def add(importer, imported):
        if imported not in importer.imports:
            importer.imports.append(imported)
            imported.importers.append(importer)

    for level in range(1, depth):
        for module in by_level[level]:
            add(module, rng.pick(by_level[level - 1]))
        for module in by_level[level - 1]:
            if not module.importers:
                add(rng.pick(by_level[level]), module)
    for module in units[len(by_level[0]):]:
        lower = units[:by_level[module.level][0].index]
        for _ in range(rng.between(1, 3)):
            if len(module.imports) >= 6:
                break
            add(module, rng.weighted(lower, [1 + 2 * len(m.importers) for m in lower]))
    # Preferential fan-in peaks near sqrt(modules) (34 of 2000 at 1M), below the `public` op's ~5%:
    # one level-0 hub (a shared utility module) is imported by ~5% of the upper modules.
    hub = min(by_level[0], key=lambda m: (len(m.importers), m.index))
    for module in units[len(by_level[0]):]:
        if rng.below(100) < 5:
            add(module, hub)
    for module in units:
        module.imports.sort(key=lambda m: m.index)
    # Execution tree: each imported module is run by its lowest-index importer, so every fn runs
    # once per program and dynamic calls stay linear in size despite the DAG's fan-in.
    for module in units:
        if module.importers:
            min(module.importers, key=lambda m: m.index).children.append(module)
    for module in units:
        module.children.sort(key=lambda m: m.index)

    # Packages: contiguous index ranges, so package dependencies form a DAG; last = app.
    groups = [Package(p, p == packages - 1) for p in range(packages)]
    for module in units:
        module.package = groups[module.index * packages // modules]
        module.package.modules.append(module)
    for group in groups:
        found = {m.package.index for module in group.modules for m in module.imports}
        if group.app:  # main imports the roots, which can sit in earlier packages
            found |= {m.package.index for m in units if not m.importers}
        group.dependencies = [groups[p] for p in sorted(found) if p != group.index]

    # Bodies: grow functions until the module reaches its share of the formatted lines.
    per_module = max(60, lines // modules)
    for module in units:
        module.classify_factor = rng.between(3, 97)
        cross_targets = list(module.imports)  # each import's process_0 is called at least once
        slot = 0
        used = len(crux_module(module).splitlines())
        while used < per_module or len(module.fns) < 2:  # >= 1 pub + 1 private fn for every edit op
            public = len(module.fns) % 3 == 0
            fn = Fn(module, len(module.fns), public)
            fn.body.append(Seed(rng.pick([65521, 32749, 16381, 8191])))
            helpers = [f for f in module.fns if not f.public]
            for _ in range(rng.between(3, 5)):
                kind = rng.below(4)
                slot += 1
                if kind == 0:
                    start = rng.between(0, CELLS - 2)
                    fn.body.append(Cells(slot, rng.between(50, 999), rng.between(3, 31), start,
                                         rng.between(start + 1, CELLS)))
                elif kind == 1:
                    fn.body.append(Flag(slot, rng.between(3, 9), rng.between(0, 2), rng.between(10, 90),
                                        rng.between(1, 9999), rng.between(2, 97)))
                elif kind == 2:
                    fn.body.append(Choose(slot, rng.between(1, 999), rng.between(100, 9999)))
                else:
                    fn.body.append(Spin(slot, rng.between(2, 6), rng.between(2, 97)))
            if helpers and (public or rng.below(2) == 0):
                fn.body.append(Local(helpers[-1 - rng.below(min(3, len(helpers)))], rng.between(500, 5000)))
            if public and module.imports:
                # (callee) pairs: the next import whose process_0 still needs a caller, then
                # sometimes one more random pub fn of a random import.
                callees = [cross_targets.pop(0).pubs()[0]] if cross_targets else []
                if rng.below(2) == 0:
                    callees.append(rng.pick(rng.pick(module.imports).pubs()))
                for callee in callees:
                    slot += 1
                    fn.body.append(Cross(slot, callee, rng.between(2, 3), rng.below(2), rng.between(11, 97),
                                         rng.between(1, 99), rng.between(1, 99), rng.between(1, 99)))
            module.fns.append(fn)
            used += 1 + len(fn.crux()) + 2  # blank line, body, its two lines in run{k}
        while cross_targets:  # small modules: flush remaining required calls into process_0
            target = cross_targets.pop(0)
            slot += 1
            module.pubs()[0].body.append(Cross(slot, target.pubs()[0], rng.between(2, 3), rng.below(2),
                                               rng.between(11, 97), rng.between(1, 99), rng.between(1, 99),
                                               rng.between(1, 99)))
    return {"depth": depth, "modules": units, "packages": groups, "main": rng.between(1, 999)}


# ---------------------------------------------------------------------------------------------
# Emission.


GENERICS = ("generic", "mono")


def crux_cells(k, generics):
    """R4c c8 G9 (`--generics`): one generic cell + two generic fns per module (`generic`), or the
    hand-monomorphized u64 / u32 twin of the same code (`mono`). Identity on the result."""
    if generics == "generic":
        return [f"pub struct Cell{k}<T> {{", "    pub value: T;", "    pub weight: u64;", "}", "",
                f"pub fn pack{k}<T: Copy>(value: T, weight: u64): Cell{k}<T> {{",
                f"    return Cell{k} {{ value: value, weight: weight }};", "}", "",
                f"pub fn pick{k}<T: Copy>(cell: Cell{k}<T>, other: T): T {{",
                "    if (cell.weight % 2 == 0) {", "        return cell.value;", "    }", "    return other;", "}",
                ""]
    out = []
    for suffix, ty in (("U64", "u64"), ("U32", "u32")):
        out += [f"pub struct Cell{k}{suffix} {{", f"    pub value: {ty};", "    pub weight: u64;", "}", "",
                f"pub fn pack{k}{suffix}(value: {ty}, weight: u64): Cell{k}{suffix} {{",
                f"    return Cell{k}{suffix} {{ value: value, weight: weight }};", "}", "",
                f"pub fn pick{k}{suffix}(cell: Cell{k}{suffix}, other: {ty}): {ty} {{",
                "    if (cell.weight % 2 == 0) {", "        return cell.value;", "    }", "    return other;", "}",
                ""]
    return out


def crux_cell_uses(prefix, k, generics):
    """Calls into module k's cells (own module: prefix ""; a child: "unitK::")."""
    u64, u32 = ("", "") if generics == "generic" else ("U64", "U32")
    return [f"    total = {prefix}pick{k}{u64}({prefix}pack{k}{u64}(total, 2), total);",
            f"    let low{k}: u32 = {prefix}pick{k}{u32}({prefix}pack{k}{u32}((total % 1000) as u32, 4), 0);",
            f"    total = total - total % 1000 + low{k} as u64;"]


def crux_module(module, generics=None):
    k = module.index
    out = [f"module {module.name};", ""]
    if module.imports:
        out += [f"import {m.import_path(module)};" for m in module.imports] + [""]
    if generics:
        out += crux_cells(k, generics)
    out += [f"pub struct Record{k} {{"]
    out += [f"    pub {field}: {FIELD_TYPES[field][0]};" for field in module.fields]
    out += ["}", "", f"pub enum Mode{k} {{", "    idle,", "    scaled { pub factor: u64 },", "}", ""]
    out += [f"fn classify{k}(value: u64): Mode{k} {{",
            "    if (value % 3 == 0) {",
            f"        return Mode{k}.idle;",
            "    }",
            f"    return Mode{k}.scaled {{ factor: value * {module.classify_factor} % 65521 }};",
            "}", ""]
    out += [f"fn accumulate{k}(view: Slice<u64>): u64 {{",
            "    var sum: u64 = 0;",
            "    var index: usize = 0;",
            "    while (index < view.len()) {",
            "        sum += view[index];",
            "        index += 1;",
            "    }",
            "    return sum;",
            "}"]
    for fn in module.fns:
        out += [""] + fn.crux()
    out += ["", f"pub fn run{k}(value: u64): u64 {{", "    var total: u64 = value;"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}" if fn.biased else ""
        out += [f"    let input{fn.slot} = Record{k} {{ alpha: total % 1000, beta: {record['beta']}, "
                f"gamma: {record['gamma']} }};",
                f"    total = (total + {fn.name}(total, input{fn.slot}{extra})) % 1000003;"]
    out += [f"    total = (total + {c.name}::run{c.index}(total)) % 1000003;" for c in module.children]
    if generics:
        out += crux_cell_uses("", k, generics)
        for c in module.children:
            out += crux_cell_uses(f"{c.name}::", c.index, generics)
    out += ["    return total;", "}"]
    return "\n".join(out) + "\n"


def c_run(module):
    k = module.index
    out = [f"uint64_t run{k}(uint64_t value) {{", "    uint64_t total = value;"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}u" if fn.biased else ""
        out += [f"    Record{k} input{fn.slot} = {{ .alpha = total % 1000u, .beta = {record['beta']}u, "
                f".gamma = {record['gamma']}u }};",
                f"    total = (total + {fn.cname}(total, input{fn.slot}{extra})) % 1000003u;"]
    out += [f"    total = (total + run{c.index}(total)) % 1000003u;" for c in module.children]
    return out + ["    return total;", "}"]


def c_header(module):
    k = module.index
    guard = f"GEN_UNIT{k}_H"
    out = [f"#ifndef {guard}", f"#define {guard}", "", "#include <stdbool.h>", "#include <stddef.h>",
           "#include <stdint.h>", "", f"typedef struct Record{k} {{"]
    out += [f"    {FIELD_TYPES[field][1]} {field};" for field in module.fields]
    out += [f"}} Record{k};", ""]
    out += [fn.c_prototype() + ";" for fn in module.pubs()]
    out += [f"uint64_t run{k}(uint64_t value);"]
    return "\n".join(out + ["", "#endif", ""])


def c_include(owner_package, module):
    if owner_package is module.package:
        return f'#include "{module.name}.h"'
    return f'#include "../{module.package.alias}/{module.name}.h"'


def c_module(module):
    k = module.index
    out = [c_include(module.package, module)]
    out += [c_include(module.package, m) for m in module.imports]
    out += ["", f"typedef struct Mode{k} {{", "    uint32_t tag;", "    uint64_t factor;", f"}} Mode{k};", "",
            f"static Mode{k} classify{k}(uint64_t value) {{",
            "    if (value % 3u == 0u) {",
            f"        return (Mode{k}){{ .tag = 0, .factor = 0 }};",
            "    }",
            f"    return (Mode{k}){{ .tag = 1, .factor = value * {module.classify_factor}u % 65521u }};",
            "}", "",
            f"static uint64_t accumulate{k}(const uint64_t *view, size_t length) {{",
            "    uint64_t sum = 0;",
            "    for (size_t index = 0; index < length; index += 1) {",
            "        sum += view[index];",
            "    }",
            "    return sum;",
            "}"]
    out += [""] + [fn.c_prototype() + ";" for fn in module.fns if not fn.public]
    for fn in module.fns:
        out += [""] + fn.c()
    out += [""] + c_run(module)
    return "\n".join(out) + "\n"


def roots(model):
    """Modules nothing imports (the DAG's top level): main imports and runs these."""
    return [m for m in model["modules"] if not m.importers]


def crux_main(model):
    top, start = roots(model), model["main"]
    app = model["packages"][-1]
    out = ["module main;", ""] + [f"import {m.import_path(app.modules[0])};" for m in top] + [""]
    out += ["fn main(): i32 {", f"    var total: u64 = {start};"]
    out += [f"    total = (total + {m.name}::run{m.index}(total)) % 1000003;" for m in top]
    out += ["    return (total % 200) as i32;", "}"]
    return "\n".join(out) + "\n"


def c_main(model):
    top, start = roots(model), model["main"]
    out = [c_include(model["packages"][-1], m) for m in top]
    out += ["", "int main(void) {", f"    uint64_t total = {start};"]
    out += [f"    total = (total + run{m.index}(total)) % 1000003u;" for m in top]
    out += ["    return (int)(total % 200u);", "}"]
    return "\n".join(out) + "\n"


# C++ twin: one namespace per module, std::array / std::span / enum class (C++20 for span and
# designated initializers), so clang++ pays for real standard headers like an idiomatic project.


def cpp_include(owner_package, module):
    if owner_package is module.package:
        return f'#include "{module.name}.hpp"'
    return f'#include "../{module.package.alias}/{module.name}.hpp"'


def cpp_header(module):
    k = module.index
    guard = f"GEN_UNIT{k}_HPP"
    out = [f"#ifndef {guard}", f"#define {guard}", "", "#include <cstdint>", "", f"namespace {module.name} {{", "",
           f"struct Record{k} {{"]
    out += [f"    std::{FIELD_TYPES[field][1]} {field};" for field in module.fields]
    out += ["};", ""]
    out += [fn.cpp_prototype() + ";" for fn in module.pubs()]
    out += [f"std::uint64_t run{k}(std::uint64_t value);", "", f"}}  // namespace {module.name}", "", "#endif"]
    return "\n".join(out) + "\n"


def cpp_record(module, values):
    """Designated initializer in declaration order (C++20 rejects any other order)."""
    return ", ".join(f".{field} = {values[field]}" for field in module.fields)


def cpp_module(module):
    k = module.index
    out = [cpp_include(module.package, module)]
    out += [cpp_include(module.package, m) for m in module.imports]
    out += ["", "#include <array>", "#include <cstddef>", "#include <cstdint>", "#include <span>", "",
            f"namespace {module.name} {{", "",
            f"enum class ModeTag{k} : std::uint32_t {{ idle, scaled }};", "",
            f"struct Mode{k} {{", f"    ModeTag{k} tag;", "    std::uint64_t factor;", "};", "",
            f"static Mode{k} classify{k}(std::uint64_t value) {{",
            "    if (value % 3u == 0u) {",
            f"        return Mode{k}{{ModeTag{k}::idle, 0u}};",
            "    }",
            f"    return Mode{k}{{ModeTag{k}::scaled, value * {module.classify_factor}u % 65521u}};",
            "}", "",
            f"static std::uint64_t accumulate{k}(std::span<const std::uint64_t> view) {{",
            "    std::uint64_t sum = 0;",
            "    for (const std::uint64_t item : view) {",
            "        sum += item;",
            "    }",
            "    return sum;",
            "}"]
    out += [""] + [fn.cpp_prototype() + ";" for fn in module.fns if not fn.public]
    for fn in module.fns:
        out += [""] + fn.cpp()
    out += ["", f"std::uint64_t run{k}(std::uint64_t value) {{", "    std::uint64_t total = value;"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}u" if fn.biased else ""
        values = {"alpha": "total % 1000u", "beta": f"{record['beta']}u", "gamma": f"{record['gamma']}u"}
        out += [f"    const Record{k} input{fn.slot}{{{cpp_record(module, values)}}};",
                f"    total = (total + {fn.name}(total, input{fn.slot}{extra})) % 1000003u;"]
    out += [f"    total = (total + {c.name}::run{c.index}(total)) % 1000003u;" for c in module.children]
    out += ["    return total;", "}", "", f"}}  // namespace {module.name}"]
    return "\n".join(out) + "\n"


def cpp_main(model):
    top, start = roots(model), model["main"]
    out = [cpp_include(model["packages"][-1], m) for m in top]
    out += ["", "#include <cstdint>", "", "int main() {", f"    std::uint64_t total = {start};"]
    out += [f"    total = (total + {m.name}::run{m.index}(total)) % 1000003u;" for m in top]
    out += ["    return static_cast<int>(total % 200u);", "}"]
    return "\n".join(out) + "\n"


# Rust twin: a cargo workspace, one crate per Crux package (the app crate is the binary), one
# `mod` file per Crux module; crate-wide `allow(warnings)` (generated names are not snake_case).


def rust_path(owner_package, module):
    if owner_package is module.package:
        return f"crate::{module.name}"
    return f"{module.package.alias}::{module.name}"


def rust_module(module):
    k = module.index
    out = ["#[derive(Clone, Copy)]", f"pub struct Record{k} {{"]
    out += [f"    pub {field}: {FIELD_TYPES[field][0]}," for field in module.fields]
    out += ["}", "", f"enum Mode{k} {{", "    Idle,", "    Scaled { factor: u64 },", "}", "",
            f"fn classify{k}(value: u64) -> Mode{k} {{",
            "    if value % 3 == 0 {",
            f"        return Mode{k}::Idle;",
            "    }",
            f"    Mode{k}::Scaled {{ factor: value * {module.classify_factor} % 65521 }}",
            "}", "",
            f"fn accumulate{k}(view: &[u64]) -> u64 {{",
            "    let mut sum: u64 = 0;",
            "    let mut index: usize = 0;",
            "    while index < view.len() {",
            "        sum += view[index];",
            "        index += 1;",
            "    }",
            "    sum",
            "}"]
    for fn in module.fns:
        out += [""] + fn.rust()
    out += ["", f"pub fn run{k}(value: u64) -> u64 {{", "    let mut total: u64 = value;"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}" if fn.biased else ""
        out += [f"    let input{fn.slot} = Record{k} {{ alpha: total % 1000, beta: {record['beta']}, "
                f"gamma: {record['gamma']} }};",
                f"    total = (total + {fn.name}(total, input{fn.slot}{extra})) % 1000003;"]
    out += [f"    total = (total + {rust_path(module.package, c)}::run{c.index}(total)) % 1000003;"
            for c in module.children]
    out += ["    total", "}"]
    return "\n".join(out) + "\n"


def rust_manifest(package):
    out = ["[package]", f'name = "{"app" if package.app else package.alias}"', 'version = "0.1.0"',
           'edition = "2021"']
    if package.dependencies:
        out += ["", "[dependencies]"]
        out += [f'{d.alias} = {{ path = "../{d.alias}" }}' for d in package.dependencies]
    return "\n".join(out) + "\n"


def rust_workspace(model):
    members = ", ".join(f'"{package_dir(p)}"' for p in model["packages"])
    # Profiles: no debug info in either (the budgets' rule); O2 = opt-level 2, not cargo's default 3.
    return "\n".join([
        "[workspace]", 'resolver = "2"', f"members = [{members}]", "",
        "[profile.dev]", "opt-level = 0", "debug = 0", "incremental = true", "",
        "[profile.release]", "opt-level = 2", "debug = 0", "incremental = false", ""])


def rust_crate_root(package, model):
    mods = [f"{'' if package.app else 'pub '}mod {m.name};" for m in package.modules]
    out = ["#![allow(warnings)]", ""] + mods
    if package.app:
        top, start = roots(model), model["main"]
        out += ["", "fn main() {", f"    let mut total: u64 = {start};"]
        out += [f"    total = (total + {rust_path(package, m)}::run{m.index}(total)) % 1000003;" for m in top]
        out += ["    std::process::exit((total % 200) as i32);", "}"]
    return "\n".join(out) + "\n"


# Go twin: one module (`gen`), one package per Crux module (Go's unit of incremental build).

GO_MODULE = "gen"


def go_import(module):
    return f'"{GO_MODULE}/{module.package.alias}/{module.name}"'


def go_module(module):
    k = module.index
    out = [f"package {module.name}", ""]
    if module.imports:
        out += ["import ("] + [f"\t{go_import(m)}" for m in module.imports] + [")", ""]
    out += [f"type Record{k} struct {{"]
    out += [f"\t{field.capitalize()} {FIELD_TYPES[field][1][:-2]}" for field in module.fields]
    out += ["}", "", f"type mode{k} struct {{", "\ttag    uint32", "\tfactor uint64", "}", "",
            f"func classify{k}(value uint64) mode{k} {{",
            "\tif value%3 == 0 {",
            f"\t\treturn mode{k}{{tag: 0, factor: 0}}",
            "\t}",
            f"\treturn mode{k}{{tag: 1, factor: value * {module.classify_factor} % 65521}}",
            "}", "",
            f"func accumulate{k}(view []uint64) uint64 {{",
            "\tvar sum uint64 = 0",
            "\tfor index := 0; index < len(view); index += 1 {",
            "\t\tsum += view[index]",
            "\t}",
            "\treturn sum",
            "}"]
    for fn in module.fns:
        out += [""] + fn.go()
    out += ["", f"func Run{k}(value uint64) uint64 {{", "\tvar total uint64 = value"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}" if fn.biased else ""
        out += [f"\tinput{fn.slot} := Record{k}{{Alpha: total % 1000, Beta: {record['beta']}, "
                f"Gamma: {record['gamma']}}}",
                f"\ttotal = (total + {fn.goname}(total, input{fn.slot}{extra})) % 1000003"]
    out += [f"\ttotal = (total + {c.name}.Run{c.index}(total)) % 1000003" for c in module.children]
    out += ["\treturn total", "}"]
    return "\n".join(out) + "\n"


def go_main(model):
    top, start = roots(model), model["main"]
    out = ["package main", "", "import (", '\t"os"', ""] + [f"\t{go_import(m)}" for m in top] + [")", ""]
    out += ["func main() {", f"\tvar total uint64 = {start}"]
    out += [f"\ttotal = (total + {m.name}.Run{m.index}(total)) % 1000003" for m in top]
    out += ["\tos.Exit(int(total % 200))", "}"]
    return "\n".join(out) + "\n"


# C3 twin: one project, one C3 module per Crux module (C3 has no package / incremental unit).


def c3_module(module):
    k = module.index
    out = [f"module {module.name};", ""]
    if module.imports:
        out += [f"import {m.name};" for m in module.imports] + [""]
    out += [f"struct Record{k} {{"]
    c3_types = {"u64": "ulong", "u32": "uint"}
    out += [f"    {c3_types[FIELD_TYPES[field][0]]} {field};" for field in module.fields]
    out += ["}", "", f"struct Mode{k} {{", "    uint tag;", "    ulong factor;", "}", "",
            f"fn Mode{k} classify{k}(ulong value) @private {{",
            "    if (value % 3 == 0) {",
            "        return { .tag = 0, .factor = 0 };",
            "    }",
            f"    return {{ .tag = 1, .factor = value * {module.classify_factor} % 65521 }};",
            "}", "",
            f"fn ulong accumulate{k}(ulong[] view) @private {{",
            "    ulong sum = 0;",
            "    for (usz index = 0; index < view.len; index += 1) {",
            "        sum += view[index];",
            "    }",
            "    return sum;",
            "}"]
    for fn in module.fns:
        out += [""] + fn.c3()
    out += ["", f"fn ulong run{k}(ulong value) {{", "    ulong total = value;"]
    for fn in module.fns:
        record = run_record(fn)
        extra = f", {run_adjustment(fn)}" if fn.biased else ""
        out += [f"    Record{k} input{fn.slot} = {{ .alpha = total % 1000, .beta = {record['beta']}, "
                f".gamma = {record['gamma']} }};",
                f"    total = (total + {fn.name}(total, input{fn.slot}{extra})) % 1000003;"]
    out += [f"    total = (total + {c.name}::run{c.index}(total)) % 1000003;" for c in module.children]
    out += ["    return total;", "}"]
    return "\n".join(out) + "\n"


def c3_main(model):
    top, start = roots(model), model["main"]
    out = ["module main;", ""] + [f"import {m.name};" for m in top] + [""]
    out += ["fn int main() {", f"    ulong total = {start};"]
    out += [f"    total = (total + {m.name}::run{m.index}(total)) % 1000003;" for m in top]
    out += ["    return (int)(total % 200);", "}"]
    return "\n".join(out) + "\n"


def c3_project(model):
    sources = [f"{p.alias}/**" for p in model["packages"]] + ["app/**"]
    project = {"langrev": "1", "version": "0.1.0", "authors": [], "sources": sources,
               "targets": {"app": {"type": "executable"}}}
    return json.dumps(project, indent=2) + "\n"


def evaluate(model):
    """Returns (exit code, final total before `% 200`, dynamic calls, fns reached)."""
    ctx = Ctx(model)
    total = model["main"]
    for m in roots(model):
        total = check(total + run_module(m, total, ctx)) % MOD
    return total % 200, total, ctx.calls, len(ctx.reached)


def manifest(package):
    entry = "src/main.cx" if package.app else "src/lib.cx"
    name = "app" if package.app else package.alias
    out = ["[package]", f'name = "{name}"', 'version = "0.1.0"', f'entry = "{entry}"']
    if package.dependencies:
        out += ["", "[dependencies]"]
        out += [f'{d.alias} = {{ path = "../{d.alias}", version = "0.1.0" }}' for d in package.dependencies]
    return "\n".join(out) + "\n"


def package_dir(package):
    return "app" if package.app else package.alias


def emit(model, generics=None):
    """Returns {relative posix path: bytes} for the whole output tree except project.json."""
    files = {}
    rsp = []
    for package in model["packages"]:
        root = f"crux/{package_dir(package)}"
        files[f"{root}/crux.toml"] = manifest(package)
        files[f"{root}/.gitignore"] = "/.crux/\n"
        if package.app:
            files[f"{root}/src/main.cx"] = crux_main(model)
        else:
            files[f"{root}/src/lib.cx"] = (f"module lib;\n\npub fn package_index(): u64 {{\n"
                                           f"    return {package.index};\n}}\n")
        croot = f"c/{package.alias}"
        rust_root = f"rust/{package_dir(package)}"
        files[f"{rust_root}/Cargo.toml"] = rust_manifest(package)
        files[f"{rust_root}/src/{'main' if package.app else 'lib'}.rs"] = rust_crate_root(package, model)
        for module in package.modules:
            files[f"{root}/src/{module.name}.cx"] = crux_module(module, generics)
            files[f"{croot}/{module.name}.h"] = c_header(module)
            files[f"{croot}/{module.name}.c"] = c_module(module)
            rsp.append(f"{package.alias}/{module.name}.c")
            files[f"cpp/{package.alias}/{module.name}.hpp"] = cpp_header(module)
            files[f"cpp/{package.alias}/{module.name}.cpp"] = cpp_module(module)
            files[f"{rust_root}/src/{module.name}.rs"] = rust_module(module)
            files[f"go/{package.alias}/{module.name}/{module.name}.go"] = go_module(module)
            files[f"c3/{package.alias}/{module.name}.c3"] = c3_module(module)
    app = model["packages"][-1]
    files[f"c/{app.alias}/main.c"] = c_main(model)
    rsp.append(f"{app.alias}/main.c")
    files["c/sources.rsp"] = "\n".join(rsp) + "\n"
    files[f"cpp/{app.alias}/main.cpp"] = cpp_main(model)
    files["cpp/sources.rsp"] = "\n".join(path[:-2] + ".cpp" for path in rsp) + "\n"
    files["rust/Cargo.toml"] = rust_workspace(model)
    files["go/go.mod"] = f"module {GO_MODULE}\n\ngo 1.22\n"
    files["go/app/main.go"] = go_main(model)
    files["c3/project.json"] = c3_project(model)
    files["c3/app/main.c3"] = c3_main(model)
    return {path: text.encode() for path, text in files.items()}


# Where each twin lives (project.json "twins"); build commands: scripts/benchmark_builds.py.
TWINS = {
    "crux": {"directory": "crux", "manifest": "crux/app/crux.toml"},
    "c": {"directory": "c", "response_file": "sources.rsp", "std": "c11"},
    "cpp": {"directory": "cpp", "response_file": "sources.rsp", "std": "c++20"},
    "rust": {"directory": "rust", "manifest": "rust/Cargo.toml", "binary": "app", "edition": "2021"},
    "go": {"directory": "go", "module": GO_MODULE, "main": "./app"},
    "c3": {"directory": "c3", "project": "c3/project.json", "target": "app"},
}


# ---------------------------------------------------------------------------------------------
# Edit ops (applied to the model after the RNG is done, so the base never shifts).


def pick_edit(model, op, salt=1):
    modules, depth = model["modules"], model["depth"]
    mid = [m for m in modules if m.level == depth // 2]
    if op == "body":
        module = mid[0]
        fn = next((f for f in module.fns if not f.public), None)
        if fn is None:  # build_model gives every module a private fn; keep the failure readable
            raise SystemExit(f"edit body: {module.name} has no private fn")
        fn.body[0].offset = salt
        return {"module": module.name, "function": fn.name}
    if op == "public":
        want = max(1, round(0.05 * len(modules)))
        candidates = [m for m in modules if m.importers]
        module = min(candidates, key=lambda m: (abs(len(m.importers) - want), m.index))
        fn = module.pubs()[0]
        fn.biased = True
        fn.bias_extra = salt - 1
        fn.body.insert(1, Bias())
        return {"module": module.name, "function": fn.name, "importers": len(module.importers),
                "importer_fraction": round(len(module.importers) / len(modules), 4),
                "importer_modules": [m.name for m in module.importers]}
    if op == "layout":
        module = max(mid, key=lambda m: (len(m.importers), -m.index))
        module.fields = module.fields[1:] + module.fields[:1]
        # Importers build this Record (C++ designated initializers follow the new order).
        return {"module": module.name, "struct": f"Record{module.index}", "fields": module.fields,
                "importers": len(module.importers), "importer_modules": [m.name for m in module.importers]}
    if op == "leaf":
        leaves = [m for m in modules if m.level == 0]
        module = max(leaves, key=lambda m: (len(m.importers), -m.index))
        fn = module.pubs()[0]
        fn.body[0].offset = salt
        return {"module": module.name, "function": fn.name, "importers": len(module.importers)}
    return None


SALTED = ("body", "public", "leaf")
SHAPES = ("classic", "vortex")


def generate(seed, size, lines=None, modules=None, packages=None, edit="none", salt=1, generics=None):
    base_lines, base_modules, base_packages = SIZES[size]
    lines = base_lines if lines is None else lines
    modules = base_modules if modules is None else modules
    packages = base_packages if packages is None else packages
    if not (lines >= 1 and 1 <= packages <= modules):
        raise ValueError("need lines >= 1 and 1 <= packages <= modules")
    if salt < 1 or (salt != 1 and edit not in SALTED):
        raise ValueError(f"--salt must be >= 1 and only differs from 1 for {', '.join(SALTED)}")
    model = build_model(seed, lines, modules, packages)
    edit_info = pick_edit(model, edit, salt)
    if generics not in (None, *GENERICS):
        raise ValueError(f"--generics must be one of {', '.join(GENERICS)}")
    files = emit(model, generics)
    exit_code, final_total, calls, reached = evaluate(model)
    crux_files = [data for path, data in files.items() if path.endswith(".cx")]
    crux_bytes = sum(len(data) for data in crux_files)
    crux_lines = sum(data.count(b"\n") for data in crux_files)
    importers = sorted(len(m.importers) for m in model["modules"])
    info = {
        "format_version": FORMAT_VERSION,
        "generator": "scripts/gen_project.py",
        "seed": seed,
        "size": size,
        "edit": edit,
        "edit_salt": salt,
        "edit_target": edit_info,
        "shape": {"lines_target": lines, "modules": modules, "packages": packages, "depth": model["depth"],
                  "imports": sum(len(m.imports) for m in model["modules"]),
                  "max_fan_in": importers[-1], "median_fan_in": importers[len(importers) // 2],
                  "functions": sum(len(m.fns) for m in model["modules"])},
        "crux": {"manifest": "crux/app/crux.toml", "files": len(crux_files), "lines": crux_lines,
                 "bytes": crux_bytes, "bytes_per_line": round(crux_bytes / crux_lines, 2)},
        "c": {"directory": "c", "response_file": "sources.rsp"},
        "twins": TWINS,
        "expected_exit": exit_code,
        "expected_total": final_total,
        "dynamic_calls": calls,
        "functions_reached": reached,
    }
    if generics:
        info["generics"] = generics  # absent by default, so the base tree's bytes are unchanged
    files["project.json"] = (json.dumps(info, indent=2, sort_keys=True) + "\n").encode()
    return files, info


def tree_digest(files):
    digest = hashlib.sha256()
    for path in sorted(files):
        digest.update(path.encode() + b"\0" + hashlib.sha256(files[path]).digest())
    return digest.hexdigest()


def write(out, files):
    """Writes only files whose bytes differ; refuses a directory holding a different project."""
    out = Path(out)
    previous = out / "project.json"
    if previous.exists():
        try:
            old = json.loads(previous.read_text())
        except (json.JSONDecodeError, UnicodeDecodeError):
            old = None
        new = json.loads(files["project.json"])
        same = isinstance(old, dict) and all(old.get(key) == new.get(key)
                                             for key in ("format_version", "seed", "size"))
        same = same and old.get("shape") == new["shape"]
        if not same:
            raise SystemExit(f"{out} holds a different generated project; use an empty directory")
    elif out.exists() and any(out.iterdir()):
        raise SystemExit(f"{out} is not empty and holds no generated project")
    changed = []
    for path in sorted(files):
        target = out / path
        if target.exists() and target.read_bytes() == files[path]:
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(files[path])
        changed.append(path)
    return changed


def positive(text):
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError(f"must be >= 1, got {value}")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", choices=sorted(SIZES), default="10k")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--out", required=True)
    parser.add_argument("--edit", choices=EDITS + ("test",), default="none",
                        help="edit op ('test' = vortex shape only)")
    parser.add_argument("--shape", choices=SHAPES, default="classic",
                        help="classic (default) or vortex (scripts/gen_vortex.py; --size ignored)")
    parser.add_argument("--lines", type=positive, help="override the size's line target")
    parser.add_argument("--modules", type=positive, help="override the size's module count")
    parser.add_argument("--packages", type=positive, help="override the size's package count")
    parser.add_argument("--salt", type=positive, default=1,
                        help="edit constant for body / leaf / public (1 = the plain op; see above)")
    parser.add_argument("--generics", nargs="?", const="generic", choices=GENERICS,
                        help="add generic cells to the Crux tree (G9); 'mono' = the hand-monomorphized twin")
    args = parser.parse_args(argv)
    sys.setrecursionlimit(10_000)
    try:
        if args.shape == "vortex":
            if args.generics:
                raise ValueError("--generics is classic-shape only")
            sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
            import gen_vortex  # it imports this module
            files, info = gen_vortex.generate(args.seed, args.edit, args.salt, args.modules, args.packages,
                                              args.lines)
        elif args.edit == "test":
            raise ValueError("--edit test needs --shape vortex")
        else:
            files, info = generate(args.seed, args.size, args.lines, args.modules, args.packages, args.edit,
                                   args.salt, args.generics)
    except ValueError as error:
        parser.error(str(error))
    existed = (Path(args.out) / "project.json").exists()
    changed = write(args.out, files)
    keys = ("expected_exit", "expected_total", "dynamic_calls", "functions_reached", "crux", "shape", "edit_target")
    # Rewrites of an existing project list every changed path; a fresh tree reports its file count.
    summary = {"digest": tree_digest(files), "changed": changed if existed else len(changed)}
    print(json.dumps(summary | {key: info[key] for key in keys}, indent=1))


if __name__ == "__main__":
    main()
