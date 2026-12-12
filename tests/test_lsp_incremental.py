"""Root recheck equivalence (editor-tooling-r3.md R3c.2, D241-D244).

Seeded edit sequences against a real `crux lsp --stdio`: scripts/gen_project.py projects (its edit
ops plus random in-body edits of the mid-DAG module) and a result-shape fixture (aliases and
`Result` spellings shared with an import, D242). After every edit the document's analysis
(`crux/dumpAnalysis`) must equal a fresh full analysis of the same text, and an edit that changes
neither the document's imports nor an imported module must be a root recheck: one unit checked
(`crux/stats` units_rechecked + 1).

Usage: test_lsp_incremental.py <crux> <work dir> [--sequences N] [--seed N]
"""
import argparse
import json
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import gen_project  # noqa: E402
import lsp_bench  # noqa: E402
sys.path.insert(0, str(ROOT / "tests"))
from host_timing import SCALE  # noqa: E402

lsp_bench.SHUTDOWN_S *= SCALE  # hang guard x shared-host load (D337)

TIMEOUT_S = 600

LIB = """module lib;

pub enum E { bad, }

pub type R = Result<u64, E>;

pub const N: usize = 4;

pub struct Cells {
    pub r: Result<u64[N], E>;
}

pub struct Holder {
    pub r: Result<u32, E>;
}

pub fn make(v: u64): Result<u64, E> {
    if (v > 3) {
        return ok(v);
    }
    return err(.bad);
}

pub fn keep(): u64 {
    let inner: Result<bool, E> = ok(true);
    return match inner {
        ok(flag) => 1,
        err(e) => 0,
    };
}

pub struct Pair<A, B> {
    pub a: A;
    pub b: B;
}

pub enum Opt<T> { some { v: T }, none }

pub struct Wrap<T> {
    pub p: Pair<T, u8>;
}

pub type Twin<T> = Pair<T, T>;

pub struct Held {
    pub p: Pair<u64, u32>;
    pub o: Opt<u8>;
}

pub fn total(h: Held): u64 {
    return h.p.a + h.p.b as u64;
}

pub interface Measure {
    fn measure(self: &Self): u64;
}

pub fn measured<T: Measure>(x: &T): u64 {
    return x.measure();
}
"""

MAIN = """module main;

import lib;

type Mine = lib::E;

fn take(r: lib::R): u64 {
    return match r {
        ok(n) => n,
        err(e) => 0,
    };
}

fn main(): i32 {
    let made = lib::make(5);
    return take(made) as i32;
}
"""

# Declarations the result fixture inserts / removes (D242: who resolves which shape first, with
# which spellings): constants-phase aliases, signature-phase fields / parameters, body locals.
SHAPE_LINES = [
    "type T{n} = Result<u64, Mine>;",
    "type U{n} = Result<u32, lib::E>;",
    "type V{n} = lib::R;",
    "struct S{n} {{ f: Result<u64, lib::E>; }}",
    "struct W{n} {{ f: Result<u32, Mine>; }}",
    "struct X{n} {{ f: lib::R; }}",
    "fn a{n}(r: Result<u64, lib::E>): u64 {{ return 0; }}",
    "fn b{n}(r: Result<u64, Mine>): u64 {{ return 0; }}",
    "fn c{n}(): u64 {{ let x: Result<u64, Mine> = lib::make({n}); return take(x); }}",
    "fn d{n}(r: Result<bool, Mine>): u64 {{ return 0; }}",
    "fn e{n}(): u64 {{ let y: Result<bool, lib::E> = ok(false); return match y {{ ok(v) => 1, err(e) => 0, }}; }}",
    "fn g{n}(r: Result<i64, Mine>): u64 {{ return 0; }}",
    "fn h{n}(): u64 {{ return take(lib::make({n})); }}",
    "fn k{n}(): u64 {{ let q: lib::R = err(.bad); return take(q); }}",
    # Array lengths spelled by a constant or a literal (one shape, two spellings).
    "struct Y{n} {{ f: Result<u64[4], Mine>; }}",
    "struct Z{n} {{ f: Result<u64[lib::N], lib::E>; }}",
    "fn m{n}(): u64 {{ let w: Result<u64[4], Mine> = true; return 0; }}",
    "fn p{n}(c: lib::Cells): u64 {{ let w: bool = c.r; return 0; }}",
    # Generic instances: lib's own (kept by a root recheck) and root-made ones (full check).
    "fn q{n}(h: lib::Held): u64 {{ return lib::total(h); }}",
    "fn r{n}(h: lib::Held): u64 {{ return h.p.a; }}",
    "struct G{n} {{ p: lib::Pair<u64, u32>; }}",
    "struct H{n} {{ p: lib::Pair<Mine, u8>; }}",
    "fn s{n}(o: lib::Opt<u16>): u64 {{ return 0; }}",
    "fn t{n}<T>(w: &lib::Wrap<T>): u64 {{ return 0; }}",
    "fn u{n}(h: lib::Held): u64 {{ let o: lib::Opt<u8> = h.o; let w: bool = o; return 0; }}",
    # A root use through lib's generic alias resolves in lib's unit; the instance is the root's.
    "fn v{n}(t: lib::Twin<u16>): u64 {{ return 0; }}",
    "fn w{n}(t: lib::Twin<Mine>): u64 {{ return 0; }}",
]


def uri(path):
    return lsp_bench.uri(path)


def start_server(crux, root, env=None):
    server = lsp_bench.Server(crux, root, env)
    server.request("initialize", {"processId": None, "rootUri": uri(root), "capabilities": {},
                                  "initializationOptions": {"crux": {"testing": True}}})
    server.notify("initialized", {})
    return server


class Session:
    """The server under test plus, unless `oracle` is False, a second `crux lsp` with the same
    documents open whose full analyses are the reference. A full analysis on the server under
    test would reset its per-thread type table and its spend, so the rechecks compared would
    always start from a fresh table; with the oracle apart they run back to back over a live one
    (the common case while typing)."""

    def __init__(self, crux, root, oracle=True, env=None):
        self.server = start_server(crux, root, env)  # `env` only for the server under test
        self.oracle = start_server(crux, root) if oracle else None
        self.versions = {}
        self.rechecks_before = {}

    def _both(self, method, params):
        self.server.notify(method, params)
        if self.oracle:
            self.oracle.notify(method, params)

    def open(self, path, text):
        self.versions[path] = 1
        self._both("textDocument/didOpen", {"textDocument": {
            "uri": uri(path), "languageId": "crux", "version": 1, "text": text}})

    def change(self, path, text):
        # The worker can finish a background analysis as soon as it sees didChange.
        # Take the baseline before sending, even if dumpAnalysis later hits the cache.
        if self.oracle:
            self.rechecks_before[path] = self.stats()["units_rechecked"]
        self.versions[path] += 1
        self._both("textDocument/didChange", {
            "textDocument": {"uri": uri(path), "version": self.versions[path]},
            "contentChanges": [{"text": text}]})

    def close(self, path):
        del self.versions[path]
        self.rechecks_before.pop(path, None)
        self._both("textDocument/didClose", {"textDocument": {"uri": uri(path)}})

    def dump(self, path, full=False):
        server = self.oracle if full else self.server
        return server.request("crux/dumpAnalysis", {"textDocument": {"uri": uri(path)}, "full": full})

    def stats(self):
        return self.server.request("crux/stats", {})

    def stop(self):
        self.server.stop()
        if self.oracle:
            self.oracle.stop()


class Checker:
    def __init__(self):
        self.edits = self.rechecks = self.failures = 0
        self.fallbacks = {}

    def check(self, session, path, label, root_only, allowed=()):
        current = session.dump(path)
        if root_only:
            rechecked = session.stats()["units_rechecked"] - session.rechecks_before.pop(path)
        full = session.dump(path, full=True)
        self.edits += 1
        problems = []
        if current is None or full is None:
            problems.append("no analysis")
        else:
            if current["state"] != full["state"]:
                keys = sorted(k for k in set(current["state"]) | set(full["state"])
                              if current["state"].get(k) != full["state"].get(k))
                problems.append("state differs from a full analysis in " + ", ".join(keys))
                for key in keys[:3]:
                    problems.append(f"  {key}: incremental={current['state'].get(key)!r:.600}")
                    problems.append(f"  {key}: full       ={full['state'].get(key)!r:.600}")
            if current["fallback"]:
                self.fallbacks[current["fallback"]] = self.fallbacks.get(current["fallback"], 0) + 1
            if current["incremental"]:
                self.rechecks += 1
            # A text that does not parse loads nothing: there is no unit to recheck.
            loaded = "units" in full["state"]
            if root_only and loaded and current["fallback"] not in allowed:
                if not current["incremental"] or current["units_checked"] != 1 or rechecked != 1:
                    problems.append(f"expected a root recheck: incremental={current['incremental']} "
                                    f"units_checked={current['units_checked']} units_rechecked+{rechecked} "
                                    f"fallback={current['fallback']!r}")
        if problems:
            self.failures += 1
            print(f"FAIL {label}")
            for line in problems:
                print("  " + line)
        return not problems


# ----- generated projects -----
def write_project(seed, out, crux):
    if out.exists():
        shutil.rmtree(out)
    files, _ = gen_project.generate(seed, "10k", lines=900, modules=7, packages=2)
    for name, data in files.items():
        if name.startswith("crux/"):
            target = out / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
    for manifest in sorted((out / "crux").glob("*/crux.toml")):
        subprocess.run([str(crux), "fetch"], cwd=manifest.parent, check=True, stdout=subprocess.DEVNULL,
                       timeout=TIMEOUT_S)
    texts, imports = {}, {}
    for path in sorted((out / "crux").glob("*/src/*.cx")):
        text = path.read_text(encoding="utf-8")
        texts[path] = text
        if path.stem.startswith("unit"):
            imports[path.stem] = re.findall(r"^import (?:\w+::)?(unit\d+);", text, flags=re.M)
    active_name = lsp_bench.mid_dag_module(imports)
    active = next(path for path in texts if path.stem == active_name)
    return out / "crux", active, texts


def op_files(seed, op, salt):
    files, _ = gen_project.generate(seed, "10k", lines=900, modules=7, packages=2, edit=op, salt=salt)
    return {name: data.decode() for name, data in files.items() if name.startswith("crux/") and name.endswith(".cx")}


def import_lines(text):
    return [line for line in text.split("\n") if line.startswith("import ")]


def body_ranges(text):
    """(start, end) offsets of every fn body."""
    ranges = []
    for match in re.finditer(r"^(?:pub )?fn [^\n]*\{\n", text, flags=re.M):
        end = text.find("\n}\n", match.end())
        if end > 0:
            ranges.append((match.end(), end + 1))
    return ranges


def random_body_edit(rng, text, serial):
    """One in-body (or new declaration) edit that keeps the imports."""
    kind = rng.choice(["literal", "let", "wrong", "semicolon", "delete", "helper", "struct", "alias",
                       "result", "rename"])
    bodies = body_ranges(text)
    if kind in ("literal", "let", "wrong", "semicolon", "delete", "rename") and not bodies:
        kind = "helper"
    if kind == "literal":
        start, end = rng.choice(bodies)
        numbers = [m for m in re.finditer(r"\b\d+\b", text[start:end])]
        if numbers:
            number = rng.choice(numbers)
            at = start + number.start()
            return kind, text[:at] + str(rng.randrange(0, 5000)) + text[start + number.end():]
        kind = "let"
    if kind in ("let", "wrong"):
        start, end = rng.choice(bodies)
        returns = [m.start() for m in re.finditer(r"^    return ", text[start:end], flags=re.M)]
        at = start + (rng.choice(returns) if returns else 0)
        line = (f"    let extra{serial}: u64 = {rng.randrange(1, 99)};\n" if kind == "let"
                else f"    let wrong{serial}: bool = {rng.randrange(1, 99)};\n")
        return kind, text[:at] + line + text[at:]
    if kind == "semicolon":
        start, end = rng.choice(bodies)
        semis = [m.start() for m in re.finditer(";", text[start:end])]
        if semis:
            at = start + rng.choice(semis)
            return kind, text[:at] + text[at + 1:]
        kind = "helper"
    if kind == "delete":
        start, end = rng.choice(bodies)
        lines = [m.start() for m in re.finditer(r"^    \S[^\n]*\n", text[start:end], flags=re.M)]
        if lines:
            at = start + rng.choice(lines)
            return kind, text[:at] + text[text.index("\n", at) + 1:]
        kind = "helper"
    if kind == "rename":
        start, end = rng.choice(bodies)
        names = sorted(set(re.findall(r"\b(total|value|record|index|sum)\b", text[start:end])))
        if names:
            name = rng.choice(names)
            return kind, text[:start] + re.sub(rf"\b{name}\b", name + "x", text[start:end]) + text[end:]
        kind = "helper"
    tail = {
        "helper": f"\nfn helper{serial}(v: u64): u64 {{\n    return v + {rng.randrange(1, 99)};\n}}\n",
        "struct": f"\nstruct Extra{serial} {{\n    a: u64;\n    b: u32;\n}}\n",
        "alias": f"\ntype Alias{serial} = u64;\n",
        "result": f"\nfn result{serial}(v: u64): Result<u64, bool> {{\n    return ok(v);\n}}\n",
    }[kind]
    return kind, text + tail


def run_generated(crux, work, seed, sequences, rng, checker):
    root, active, texts = write_project(seed, work / f"gen-{seed}", crux)
    original = texts[active]
    active_name = "crux/" + active.relative_to(root).as_posix()
    session = Session(crux, root)
    try:
        session.open(active, original)
        checker.check(session, active, f"gen seed {seed} open", root_only=False)
        for sequence in range(sequences):
            text = original
            opened = []
            session.change(active, text)
            # Back to the original text: a root recheck too (unless an import was edited).
            checker.check(session, active, f"gen seed {seed} seq {sequence} reset", root_only=False)
            for step in range(rng.randrange(2, 6)):
                label = f"gen seed {seed} seq {sequence} step {step}"
                roll = rng.random()
                if roll < 0.15:
                    op = rng.choice(["body", "public", "layout", "leaf"])
                    salt = rng.randrange(1, 9) if op in gen_project.SALTED else 1
                    edited = op_files(seed, op, salt)
                    changed = [name for name, body in edited.items()
                               if body != texts[root.parent / name]]
                    previous, imported = text, False
                    for name in changed:
                        path = root.parent / name
                        if name == active_name:
                            text = edited[name]
                            continue
                        imported = True
                        if path in session.versions:
                            session.change(path, edited[name])
                        else:
                            session.open(path, edited[name])
                            opened.append(path)
                    session.change(active, text)
                    # The op edits the original text: it may restore imports this sequence removed.
                    imported = imported or import_lines(previous) != import_lines(text)
                    checker.check(session, active, f"{label} op {op}:{salt} {changed}", root_only=not imported)
                elif roll < 0.22:
                    lines = text.split("\n")
                    imports = [i for i, line in enumerate(lines) if line.startswith("import ")]
                    if imports and rng.random() < 0.5:
                        del lines[rng.choice(imports)]
                    else:
                        lines.insert(2, "import unit0;" if "unit0" not in text else "import unit1;")
                    text = "\n".join(lines)
                    session.change(active, text)
                    checker.check(session, active, f"{label} imports", root_only=False)
                else:
                    kind, text = random_body_edit(rng, text, sequence * 10 + step)
                    session.change(active, text)
                    checker.check(session, active, f"{label} {kind}", root_only=True)
            for path in opened:
                session.close(path)
    finally:
        session.stop()


# ----- result-shape fixture -----
def run_shapes(crux, work, sequences, rng, checker):
    root = work / "shapes"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)
    (root / "lib.cx").write_text(LIB, encoding="utf-8")
    main = root / "main.cx"
    main.write_text(MAIN, encoding="utf-8")
    session = Session(crux, root)
    try:
        session.open(main, MAIN)
        checker.check(session, main, "shapes open", root_only=False)
        # lib's generic instances are lib's own: an edit using none stays a root recheck.
        session.change(main, MAIN + "\n")
        # Exercise the ordering where the worker finishes before the checker runs.
        session.dump(main)
        checker.check(session, main, "shapes lib instances kept", root_only=True)
        # An instance the root made through lib's alias goes when the root stops using it.
        for line in ("fn v0(t: lib::Twin<u16>): u64 { return 0; }",
                     "fn w0(t: lib::Twin<Mine>): u64 { return 0; }"):
            session.change(main, MAIN + "\n" + line + "\n")
            checker.check(session, main, f"shapes alias use {line}", root_only=True, allowed=("shape",))
            session.change(main, MAIN + "\n\n")
            checker.check(session, main, f"shapes alias use dropped {line}", root_only=True,
                          allowed=("shape",))
        # A root statement of a root interface for a lib struct registers its method on lib's
        # struct; deleting the statement + method must take the method away (full check: E0100).
        show = "interface Show { fn show(self: &Self): u64; }\n"
        impl = "lib::Held impl Show;\nfn lib::Held.show(self: &lib::Held): u64 { return 1; }\n"
        call = "fn f(h: lib::Held): u64 { return h.show(); }\n"
        for label, text in (("impl", show + impl + call), ("impl deleted", show + call),
                            ("impl back", show + impl + call), ("interface deleted", call)):
            session.change(main, MAIN + "\n" + text)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
        # IS1 A2 (debt :555): a root list conformance meets a bound; removing `impl Area` must
        # bring E0414 back on the root recheck (the root's conformances are pruned).
        area = ("interface Area { fn area(self: &Self): u64; }\n"
                "fn need<T: Area>(x: &T): u64 { return x.area(); }\n"
                "fn Sq.area(self: &Sq): u64 { return self.s; }\n"
                "fn g(q: Sq): u64 { return need(&q); }\n")
        listed, bare = "struct Sq impl Area { s: u64; }\n", "struct Sq { s: u64; }\n"
        for label, text, code in (("list", listed, False), ("list removed", bare, True),
                                  ("list back", listed, False)):
            session.change(main, MAIN + "\n" + text + area)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
            if ("E0414" in json.dumps(session.dump(main))) != code:
                checker.failures += 1
                print(f"FAIL shapes root {label}: E0414 expected={code}")
        # IS1 A3: root statements (foreign struct + primitive, root = I's module) meet a bound;
        # removing them brings E0414 back on the root recheck (statement homes are pruned).
        rank = ("interface Rank { fn rank(self: &Self): u64; }\n"
                "fn need_rank<T: Rank>(x: &T): u64 { return x.rank(); }\n"
                "fn lib::Held.rank(self: &lib::Held): u64 { return 1; }\n"
                "fn u64.rank(self: &u64): u64 { return 3; }\n"
                "fn r(h: lib::Held): u64 { let n: u64 = 2; return need_rank(&h) + need_rank(&n); }\n")
        stated = "lib::Held impl Rank;\nu64 impl Rank;\n"
        for label, text, code in (("statements", stated + rank, False), ("statements removed", rank, True),
                                  ("statements back", stated + rank, False)):
            session.change(main, MAIN + "\n" + text)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
            if ("E0414" in json.dumps(session.dump(main))) != code:
                checker.failures += 1
                print(f"FAIL shapes root {label}: E0414 expected={code}")
        # IS1 A6 slice 2: a root qualified member `fn Tq.Tally.tally` meets the conformance
        # and a bound call; removing it brings E0412 back on the root recheck (qualified keys
        # and conformance_methods pruned with the root).
        tally = ("interface Tally { fn tally(self: &Self): u64; }\n"
                 "struct Tq impl Tally { t: u64; }\n"
                 "fn need_tally<T: Tally>(x: &T): u64 { return x.tally(); }\n"
                 "fn k(q: Tq): u64 { return need_tally(&q) + q.tally(); }\n")
        member = "fn Tq.Tally.tally(self: &Tq): u64 { return self.t; }\n"
        for label, text, code in (("qualified", tally + member, False), ("qualified removed", tally, True),
                                  ("qualified back", tally + member, False)):
            session.change(main, MAIN + "\n" + text)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
            if ("E0412" in json.dumps(session.dump(main))) != code:
                checker.failures += 1
                print(f"FAIL shapes root {label}: E0412 expected={code}")
        # c-debt-batch6 (IS1 A6 slice 3 row): a root statement-target qualified member
        # `fn u64.Tick.tick` add / remove / re-add; removing it brings E0412 back on the root
        # recheck (statement methods pruned with the root's conformance_methods).
        tick = ("interface Tick { fn tick(self: &Self): u64; }\n"
                "u64 impl Tick;\n"
                "fn need_tick<T: Tick>(x: &T): u64 { return x.tick(); }\n"
                "fn tk(): u64 { let n: u64 = 4; return need_tick(&n); }\n")
        member = "fn u64.Tick.tick(self: &u64): u64 { return *self; }\n"
        for label, text, code in (("statement qualified", tick + member, False),
                                  ("statement qualified removed", tick, True),
                                  ("statement qualified back", tick + member, False)):
            session.change(main, MAIN + "\n" + text)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
            if ("E0412" in json.dumps(session.dump(main))) != code:
                checker.failures += 1
                print(f"FAIL shapes root {label}: E0412 expected={code}")
        # HX1.7 (IS1 A2 prune RED): a root struct meets lib's interface through lib's generic
        # bound, so lib's `measured<Mq>` instance records conformance / method entries naming
        # the root target. Dropping the root's method or its `impl` must bring the error back
        # on the root recheck, and a stale entry naming the old root must not survive it.
        measure = ("fn use_measure(q: Mq): u64 { return lib::measured(&q); }\n")
        method = "fn Mq.measure(self: &Mq): u64 { return self.m; }\n"
        conforming, plain = "struct Mq impl lib::Measure { m: u64; }\n", "struct Mq { m: u64; }\n"
        for label, text, code in (("lib bound", conforming + method + measure, None),
                                  ("lib bound method removed", conforming + measure, "E0412"),
                                  ("lib bound back", conforming + method + measure, None),
                                  ("lib bound impl removed", plain + method + measure, "E0414"),
                                  ("lib bound impl back", conforming + method + measure, None)):
            session.change(main, MAIN + "\n" + text)
            checker.check(session, main, f"shapes root {label}", root_only=True, allowed=("shape",))
            found = json.dumps(session.dump(main))
            if (code is None and ("E0412" in found or "E0414" in found)) or (code and code not in found):
                checker.failures += 1
                print(f"FAIL shapes root {label}: expected {code or 'no E0412 / E0414'}")
        for sequence in range(sequences):
            inserted = []
            session.change(main, MAIN)
            checker.check(session, main, f"shapes seq {sequence} reset", root_only=True, allowed=("shape",))
            for step in range(rng.randrange(2, 7)):
                if inserted and rng.random() < 0.3:
                    inserted.pop(rng.randrange(len(inserted)))
                else:
                    inserted.insert(rng.randrange(len(inserted) + 1),
                                    rng.choice(SHAPE_LINES).format(n=sequence * 10 + step))
                text = MAIN + "\n" + "\n".join(inserted) + "\n"
                session.change(main, text)
                checker.check(session, main, f"shapes seq {sequence} step {step}: {inserted}",
                              root_only=True, allowed=("shape",))
    finally:
        session.stop()


# Lines of the cancelled-recheck fixture: signatures, bodies, a type error, composites.
CANCEL_LINES = {
    "v1": ["fn a0(r: Result<i64, Mine>): u64 { return 0; }"],
    "v2": ["type T0 = Result<i64, Mine>;", "type V1 = lib::R;", "struct S2 { f: Result<u8, Mine>; }",
           "fn a3(r: Result<u16, lib::E>): u64 { return 0; }",
           "fn b4(): u64 { let x: lib::R = lib::make(4); return take(x); }",
           "fn bad5(): u64 { let w: bool = 5; return 0; }",
           "fn c6(c: lib::Cells): u64 { let q: lib::R = err(.bad); return take(q); }"],
    "v3": ["struct S2 { f: Result<u8, Mine>; }", "fn a7(r: Result<u64, bool>): u64 { return 0; }",
           "fn b4(): u64 { let x: lib::R = lib::make(4); return take(x); }",
           "fn k8(): u64 { return take(lib::make(8)); }"],
    "v4": ["type V1 = lib::R;", "fn k8(): u64 { return take(lib::make(8)); }"],
    "v5": ["type T0 = Result<i64, Mine>;", "fn a3(r: Result<u16, lib::E>): u64 { return 0; }",
           "fn bad9(): u64 { let w: bool = 9; return 0; }"],
}
# Cancellation polls into the held recheck (each root declaration and borrow-checked function
# polls once per phase): the first declaration, early signatures, the middle of the phases, the
# borrow check.
CANCEL_POLLS = (1, 6, 25, 45, 54)
CANCEL_HOLD_MS = 15000


def cancel_text(version):
    return MAIN + "\n" + "\n".join(CANCEL_LINES[version]) + "\n"


def wait_hold(session, started):
    deadline = time.monotonic() + 60
    while session.stats()["analysis_holds"] <= started:
        if time.monotonic() > deadline:
            return False
        time.sleep(0.01)
    return True


def run_cancelled(crux, work, poll, checker):
    """D241: a recheck cancelled by a newer edit after the new root was installed (the hold sits
    at the `poll`th cancellation poll of its checking) leaves its base reusable: forget_root_checking
    runs again first. The newer edit must still be a root recheck and equal a full analysis, and so
    must the ones after it."""
    root = work / f"cancelled-{poll}"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)
    (root / "lib.cx").write_text(LIB, encoding="utf-8")
    main = root / "main.cx"
    session = Session(crux, root, env={"CRUX_INTERNAL_ANALYSIS_STALL": f"main.cx:{CANCEL_HOLD_MS}:{poll}"})
    failures_before = checker.failures
    label = f"cancelled recheck at poll {poll}"
    try:
        session.open(main, cancel_text("v1"))
        checker.check(session, main, f"{label}: open", root_only=False)
        started = session.stats()
        session.change(main, cancel_text("v2"))
        if not wait_hold(session, started["analysis_holds"]):
            checker.failures += 1
            print(f"FAIL {label}: the recheck never reached the hold (fewer polls than {poll}?)")
            return
        session.change(main, cancel_text("v3"))  # cancels the held recheck of v2
        checker.check(session, main, f"{label}: v3 after the cancel", root_only=True)
        stats = session.stats()
        if stats["cancelled_analyses"] - started["cancelled_analyses"] != 1:
            checker.failures += 1
            print(f"FAIL {label}: expected exactly one cancelled analysis, stats {stats}")
        for version in ("v4", "v5"):
            session.change(main, cancel_text(version))
            checker.check(session, main, f"{label}: {version}", root_only=True)
    finally:
        session.stop()
    if checker.failures == failures_before:
        print(f"cancelled recheck at poll {poll}: ok")


# ----- refusal rules (D241) -----
def expect_fallback(session, checker, path, label, reasons, code=None):
    """The edit's analysis equals a full one, is not a root recheck, records one of `reasons` as
    its fallback, and (when given) reports `code` like the full analysis does."""
    current = session.dump(path)
    ok = checker.check(session, path, label, root_only=False)
    problems = []
    if current is None:
        problems.append("no analysis")
    else:
        if current["incremental"]:
            problems.append("expected a full analysis, got a root recheck")
        if current["fallback"] not in reasons:
            problems.append(f"fallback {current['fallback']!r}, expected one of {reasons}")
        if code and not any(line.startswith(code + " ") for line in current["state"]["raw_diagnostics"]):
            problems.append(f"no {code} among {current['state']['raw_diagnostics']}")
    if problems:
        checker.failures += 1
        print(f"FAIL {label}")
        for line in problems:
            print("  " + line)
    return ok and not problems


def expect_recheck(session, checker, path, label):
    return checker.check(session, path, label, root_only=True)


def same_size_rewrite(path, old, new):
    """Rewrites `path` with `old` replaced by `new` (same byte count) and restores its write time:
    a change the base's (size, time) stamp cannot see, as when the file changed during the
    loader's read, or within one timestamp tick."""
    assert len(old) == len(new)
    stat = path.stat()
    text = path.read_text(encoding="utf-8")
    assert old in text
    path.write_text(text.replace(old, new, 1), encoding="utf-8")
    os.utime(path, ns=(stat.st_atime_ns, stat.st_mtime_ns))


def run_refusals(crux, work, checker):
    """Each D241 refusal rule, one edit at a time against the oracle: the edit must run full, with
    the rule's reason, and equal a full analysis (which shows what the recheck would have missed)."""
    failures_before = checker.failures
    root = work / "refusals"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)
    lib = root / "lib.cx"
    lib.write_text(LIB, encoding="utf-8")
    main = root / "main.cx"
    main.write_text(MAIN, encoding="utf-8")
    session = Session(crux, root)
    edit = [0]

    def touch(text=MAIN):
        edit[0] += 1  # every edit a new text: a literal in a trailing helper
        session.change(main, text + f"\nfn tick(): u64 {{ return {edit[0]}; }}\n")

    try:
        session.open(main, MAIN)
        checker.check(session, main, "refusals open", root_only=False)
        touch()
        expect_recheck(session, checker, main, "refusals warm")
        # A declaration the import alias `lib` takes: the loader reports E0101, a recheck would not.
        for declaration in ("fn lib(): u64 { return 0; }", "struct lib { a: u64; }"):
            touch(MAIN + declaration + "\n")
            expect_fallback(session, checker, main, f"refusals alias clash {declaration!r}",
                            ("import name",), "E0101")
            touch()
            expect_recheck(session, checker, main, f"refusals after alias clash {declaration!r}")
        # Another target profile: every document restales; the next edit must not reuse the base.
        session._both("workspace/didChangeConfiguration", {"settings": {"crux": {"target": "linux-x64"}}})
        session.dump(main)
        touch()
        expect_recheck(session, checker, main, "refusals after target change")
        session._both("workspace/didChangeConfiguration", {"settings": {"crux": {"target": "macos-arm64"}}})
        touch()
        expect_fallback(session, checker, main, "refusals target changed before the edit", ("target",))
        # An import rewritten in place, same size, write time kept (the stamp cannot see it): a
        # watched-file event retires the bases of the documents it restales, a save every base.
        touch()
        expect_recheck(session, checker, main, "refusals before same-size import change")
        same_size_rewrite(lib, "pub const N: usize = 4;", "pub const N: usize = 5;")
        session._both("workspace/didChangeWatchedFiles", {"changes": [{"uri": uri(lib), "type": 2}]})
        touch()
        expect_fallback(session, checker, main, "refusals same-size import change (watched)", ("",))
        touch()
        expect_recheck(session, checker, main, "refusals after watched change")
        same_size_rewrite(lib, "pub const N: usize = 5;", "pub const N: usize = 6;")
        session._both("textDocument/didSave", {"textDocument": {"uri": uri(lib)}})
        touch()
        expect_fallback(session, checker, main, "refusals same-size import change (saved)", ("",))
    finally:
        session.stop()
    # The project context: a manifest edit changes the plan (package version), so the base's
    # project identity no longer matches.
    root = work / "refusals-project"
    if root.exists():
        shutil.rmtree(root)
    (root / "src").mkdir(parents=True)
    manifest = root / "crux.toml"
    manifest.write_text('[package]\nname = "demo"\nversion = "0.1.0"\n', encoding="utf-8")
    (root / "src" / "lib.cx").write_text(LIB, encoding="utf-8")
    main = root / "src" / "main.cx"
    main.write_text(MAIN, encoding="utf-8")
    session = Session(crux, root)
    try:
        session.open(main, MAIN)
        checker.check(session, main, "refusals project open", root_only=False)
        touch()
        expect_recheck(session, checker, main, "refusals project warm")
        # This same-length edit relies on a changed disk stamp, without a watcher.
        # Two writes can land in one filesystem clock tick.
        old = manifest.stat()
        manifest.write_text('[package]\nname = "demo"\nversion = "0.2.0"\n', encoding="utf-8")
        os.utime(manifest, ns=(old.st_atime_ns, old.st_mtime_ns + 2_000_000_000))
        touch()
        expect_fallback(session, checker, main, "refusals manifest changed", ("project", "not reusable"))
        touch()
        expect_recheck(session, checker, main, "refusals project after manifest")
    finally:
        session.stop()
    if checker.failures == failures_before:
        print("refusals: ok")


BOUNDED_STRUCTS = 60
BOUNDED_EDITS = 300


def bounded_text(literal):
    """Many nominal types, each spelled inside Result / array / reference signatures: every root
    recheck builds a fresh composite for each of them (the nominal types get new names)."""
    lines = ["module main;", "", "import lib;", ""]
    for n in range(BOUNDED_STRUCTS):
        lines.append(f"struct S{n} {{ a: u64; }}")
        lines.append(f"fn f{n}(r: Result<S{n}, lib::E>, a: S{n}[4], p: &S{n}, "
                     f"q: Result<S{n}[4], lib::E>): u64 {{ return 0; }}")
    lines.append(f"fn tick(): u64 {{ return {literal}; }}")
    return "\n".join(lines) + "\n"


def run_bounded(crux, work):
    """Rechecks one after another, with no full analysis between (the live table, spend carried over):
    the interning table must not grow with the edit count. A server that kept every recheck's
    composites grew ~600 KB per edit on this fixture (a full check is what used to free them)."""
    root = work / "bounded"
    if root.exists():
        shutil.rmtree(root)
    root.mkdir(parents=True)
    (root / "lib.cx").write_text(LIB, encoding="utf-8")
    main = root / "main.cx"
    session = Session(crux, root, oracle=False)
    failures = []
    try:
        session.open(main, bounded_text(0))
        session.dump(main)
        first = None
        started = session.stats()
        for edit in range(1, BOUNDED_EDITS + 1):
            session.change(main, bounded_text(edit))
            current = session.dump(main)  # waits for this edit's analysis
            if current is None or not current["incremental"]:
                failures.append(f"edit {edit} was not a root recheck: {current and current['fallback']!r}")
                break
            if first is None:
                first = session.stats()["interned_type_name_bytes"]
        stats = session.stats()
        last = stats["interned_type_name_bytes"]
        rechecks = stats["incremental_analyses"] - started["incremental_analyses"]
        print(f"bounded: {rechecks} back-to-back rechecks, interned type name bytes {first} -> {last}")
        if rechecks != BOUNDED_EDITS:
            failures.append(f"only {rechecks} of {BOUNDED_EDITS} edits were root rechecks")
        if not first or last > 2 * first:
            failures.append(f"interning table grew across rechecks: {first} -> {last} bytes")
    finally:
        session.stop()
    for line in failures:
        print("FAIL " + line)
    return not failures


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("crux")
    parser.add_argument("work")
    parser.add_argument("--sequences", type=int, default=300)
    parser.add_argument("--seed", type=int, default=241)
    parser.add_argument("--cancelled-only", action="store_true", help="only the cancelled-recheck runs")
    parser.add_argument("--refusals-only", action="store_true", help="only the refusal-rule runs")
    args = parser.parse_args(argv)
    crux = Path(args.crux).resolve()
    work = Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    rng = random.Random(args.seed)
    checker = Checker()
    bounded = True
    run_refusals(crux, work, checker)
    if args.refusals_only:
        print(f"{checker.edits} edits, {checker.failures} failures")
        return 1 if checker.failures else 0
    if not args.cancelled_only:
        shapes = args.sequences // 5
        projects = (3, 4, 5)
        per_project = (args.sequences - shapes) // len(projects)
        for index, seed in enumerate(projects):
            count = per_project + (1 if index < (args.sequences - shapes) % len(projects) else 0)
            run_generated(crux, work, seed, count, rng, checker)
        run_shapes(crux, work, shapes, rng, checker)
        bounded = run_bounded(crux, work)
    for poll in CANCEL_POLLS:
        run_cancelled(crux, work, poll, checker)
    print(f"{checker.edits} edits, {checker.rechecks} root rechecks, fallbacks {checker.fallbacks}, "
          f"{checker.failures} failures")
    if checker.failures or not bounded:
        return 1
    if args.cancelled_only:
        return 0
    if not checker.rechecks or "shape" not in checker.fallbacks:
        print("FAIL the run never took both a root recheck and a shape fallback (D242)")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
