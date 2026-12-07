"""Differential fuzz of incremental builds (fast-builds P1c step 16).

Seeded sequences of 1..--max-ops edits on a scripts/gen_project.py project. After every op the
project is built incrementally with `crux build` (its cache kept across the sequence) and then
clean (the same tree, `.crux` moved aside, so a fresh cache root and output), and the two must
agree exactly:
  - crux exit status;
  - the program's exit status and stdout (and the exit = the generator's evaluator, which no op
    below changes except the generator edits themselves);
  - the CGU objects: metadata.json `cgus` (name, key, object digest) in order;
  - the executable bytes (sha256).

Ops (a sequence starts from a fresh copy of the base project and one cold build):
  gen      generator edit body / public / layout / leaf with a salt 1..9 (`--edit OP --salt N`)
  revert   back to the state before the previous content op (base if none)
  touch    one source file's mtime moved forward, bytes unchanged (must reuse every CGU)
  keep     body / leaf edit whose salt has the same digit count, every rewritten file given back
           its old mtime: same size, same mtime, other bytes (a stat-trusting cache misses it)
  import   `import unitL;` added to a non-leaf module, L a leaf of the base DAG (no cycle,
           unused: no semantic change, but the importer's inputs change)
  drop     one import added by `import` removed again
  generic  (--generic only) the `gmix<T>` overlay's body salt 1..9: the generic fn lives in the
           first module main imports, its instances (u64, bool) in main's CGU (R4c c4, D462)
  flag     (--flags only) the callee-flag overlay: the provider module (first module main imports) gets
           `fflag` (plain / `unsafe` / `@codegen::target_feature("avx2")`) and `fstop` (`: never` /
           plain), both called from main, whose bytes never change. `unsafe` / target_feature make
           main's check fail (E0830 / E0851): the build must then fail the same way incremental and
           clean (same exit, same diagnostic codes); the `never` toggle compiles either way (P2 b4
           fix round 1: a summary's prediction must cover everything the importer's check reads)
  reexport (--reexport only) the re-export overlay: the provider's first import gets `Rexp` + a
           `rexp_get(r: Rexp)` reader, the provider `pub import`s both, main builds a `Rexp` and
           calls the reader through the provider; the op swaps Rexp's two fields (a layout edit
           main sees only through the provider's re-exports, P2 b5 fix)
  static   (--static only) the static overlay: the provider's first import gets `Sroot`, the
           provider a `pub static SROOT` of it, main reads `SROOT.a`; the op swaps Sroot's two
           fields (a layout edit main sees only through the provider's static, D-P2.20 audit)
  conform  (--conform only) the conformance-const overlay: the provider gets `pub interface Cnf
           { const N: u64; }`, `pub struct Cnfs impl Cnf` and a PRIVATE `const Cnfs.N`; main reads
           it through a bound (`cnf_get<T: Cnf>()` returns `T.N`); the op toggles the value 5 / 7
           (exit unchanged; main's folded constant, so its object and the exe, change: b5 verifier)
  annotations (--annotations only) the UA.7 user-annotations overlay: provider defines `@meta::annotation`
           structs `ATag`, `AStruct`, `ASkip` and annotated `pub struct AnnRec`; main inspects them
           via `const for (f in meta::fields<AnnRec>())` and `meta::of<AnnRec>()`; the op cycles
           annotation values and presence (`weight`, `bonus`, `ASkip`)
Sequence s draws from splitmix64(seed * 1_000_003 + s), so `--seed S --first s --sequences 1`
replays one sequence exactly. A failing sequence is appended to --regressions (JSON list of
{seed, sequence, size, lines, modules, max_ops, ops, failure}); `--replay FILE` runs those first, then
the --sequences new ones (0: replay only). A replayed entry uses its own recorded max_ops (the op
count is drawn from it), whatever --max-ops says, and fails when its first ops differ from the
recorded `ops` (the replay is not the sequence that failed). tests/fuzz/incremental/regressions.json is the committed
list (ctest incremental-fuzz-smoke replays it).

Exit 0 = every sequence agreed, 1 = a mismatch (details on stderr and in --log), 2 = setup error.
--time-limit S / --stop-file PATH end the run early at a sequence boundary (counted, exit 0) so
a long run on the shared host can be bounded.

Usage:
  python -I scripts/incremental_fuzz.py --crux PATH/crux[.exe] --work DIR [--seed 1]
      [--sequences 500] [--first 0] [--max-ops 6] [--size 10k] [--lines N --modules N]
      [--log FILE] [--regressions FILE] [--replay FILE] [--time-limit S] [--stop-file PATH]
      [--generic] [--flags] [--reexport] [--static] [--conform]
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_project  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
CONTENT_EDITS = ("body", "public", "layout", "leaf")
OPS = ("gen", "revert", "touch", "keep", "import", "drop")


class SetupError(Exception):
    pass


class Rng(gen_project.Rng):
    def pick(self, items):
        return items[self.below(len(items))]


class Variants:
    """Generated crux/ trees per (edit, salt), with the evaluator's exit."""

    def __init__(self, seed, size, lines, modules):
        self.args = (seed, size, lines, modules, None)
        self.cache = {}

    def get(self, edit, salt):
        key = (edit, salt if edit in ("body", "public", "leaf") else 1)
        if key not in self.cache:
            files, info = gen_project.generate(*self.args, key[0], key[1])
            crux = {path[len("crux/"):]: data for path, data in files.items() if path.startswith("crux/")}
            self.cache[key] = (crux, info["expected_exit"])
        return self.cache[key]


def module_imports(text):
    return [line[len(b"import "):-1].decode() for line in text.split(b"\n") if line.startswith(b"import ")]


def generic_fn(salt):
    """R4c c4 slice 2: the generic overlay's provider fn; every salt returns `a` (the evaluator's
    exit holds) through different code, so a stale instance shows in the CGU keys / exe bytes."""
    return (f"\npub fn gmix<T: Copy>(a: T, b: T): T {{\n    var i: i32 = 0;\n"
            f"    while (i < {salt}) {{\n        i += 1;\n    }}\n"
            f"    if (i == {salt}) {{\n        return a;\n    }}\n    return b;\n}}\n").encode()


def reexport_struct(order):
    """P2 b5 fix: the re-export overlay's struct in the provider's first import + a reader of its
    first field. `order` permutes the fields (a layout edit an importer sees only through the
    provider's `pub import` lines); every order returns 5 for main's `Rexp { a: 5, b: 9 }`."""
    fields = {"a": "    pub a: u64;\n", "b": "    pub b: u32;\n"}
    return ("\npub struct Rexp {\n" + "".join(fields[f] for f in order) + "}\n\n"
            "pub fn rexp_get(r: Rexp): u64 {\n    return r.a;\n}\n").encode()


def static_struct(order):
    """D-P2.20 audit: the static overlay's struct in the provider's first import; `order` permutes
    its fields (main reads the provider's `SROOT.a`: 5 in every order)."""
    fields = {"a": "    pub a: u64;\n", "b": "    pub b: u32;\n"}
    return ("\npub struct Sroot {\n" + "".join(fields[f] for f in order) + "}\n").encode()


def conform_items(value):
    """b5 verifier: the conform overlay's provider items; the conformance const is private, read
    by main only through a generic bound (never 0, so main's exit stays the evaluator's)."""
    return ("\npub interface Cnf {\n    const N: u64;\n}\n\npub struct Cnfs impl Cnf {\n    pub a: u64;\n}\n\n"
            f"const Cnfs.N: u64 = {value};\n").encode()


REEXPORT_STATES = ("ab", "ba")
CONFORM_STATES = (5, 7)
ANNOTATION_STATES = ((5, 1, False), (7, 1, False), (7, 3, True), (5, 3, True))
FFLAG_STATES = ("plain", "unsafe", "feature")  # fflag; the last two make main's check fail
FSTOP_STATES = ("never", "plain")


def annotation_items(module, state):
    """UA.7 overlay: user annotations defined and applied in the provider, inspected from main
    through `const for (f in meta::fields<T>())` and `meta::of<T>()` (sum is always non-zero)."""
    weight, bonus, skip_b = state
    skip_attr = f"    @{module}::ASkip\n" if skip_b else ""
    return (
        "\n@meta::annotation(\"field\")\n"
        "pub struct ATag {\n"
        "    pub weight: u64;\n"
        "}\n\n"
        "@meta::annotation(\"struct\")\n"
        "pub struct AStruct {\n"
        "    pub bonus: u64;\n"
        "}\n\n"
        "@meta::annotation(\"field\")\n"
        "pub struct ASkip {}\n\n"
        f"@{module}::AStruct {{ bonus: {bonus} }}\n"
        "pub struct AnnRec {\n"
        f"    @{module}::ATag {{ weight: {weight} }}\n"
        "    pub a: u64;\n"
        f"{skip_attr}"
        f"    @{module}::ATag {{ weight: 11 }}\n"
        "    pub b: u64;\n"
        "}\n"
    ).encode()


def flag_fns(fflag, fstop):
    """P2 b4 fix 1: the flag overlay's provider fns; every state returns 8 for 7 (fflag) / returns
    (fstop, never reached at run time), so only the signature flags an importer's check reads change."""
    prefix = {"plain": "", "unsafe": "unsafe ", "feature": '@codegen::target_feature("avx2") '}[fflag]
    stop = ("pub fn fstop(a: i32): never {\n    var b: i32 = a;\n    while (true) {\n        b += 1;\n    }\n}\n"
            if fstop == "never" else
            "pub fn fstop(a: i32) {\n    let b = a;\n    if (b > 100) {\n        while (true) {\n        }\n    }\n}\n")
    return (f"\n{prefix}pub fn fflag(a: i32): i32 {{\n    let b = a + 1;\n    return b;\n}}\n\n" + stop).encode()


class Project:
    """Desired source state = a generator variant + imports added on top (+ the generic overlay:
    `gmix<T>` appended to the first module main imports, called from main at u64 and bool; + the
    flag overlay: `fflag` / `fstop` appended there, called from main; + the re-export overlay:
    `Rexp` / `rexp_get` appended to that module's first import, re-exported by `pub import`
    lines in the provider, called from main through the provider; + the static overlay: `Sroot`
    appended to that same first import, a `pub static SROOT` of it in the provider, read by main;
    + the conform overlay: `Cnf` / `Cnfs` / private `const Cnfs.N` in the provider, read by main's
    `cnf_get<T: Cnf>`)."""

    def __init__(self, root, variants, generic=False, flags=False, reexport=False, static=False,
                 conform=False, annotations=False, root_edits=False):
        self.root = root
        self.variants = variants
        self.variant = ("none", 1)
        self.added = []  # [(module file, imported module)]
        self.generic = 1 if generic else 0  # gmix body salt; 0 = no overlay
        self.flags = ("plain", "never") if flags else None  # (fflag, fstop) states; None = no overlay
        self.reexport = REEXPORT_STATES[0] if reexport else None  # Rexp field order; None = no overlay
        self.static = REEXPORT_STATES[0] if static else None  # Sroot field order; None = no overlay
        self.conform = CONFORM_STATES[0] if conform else None  # Cnfs.N value; None = no overlay
        self.annotations = ANNOTATION_STATES[0] if annotations else None
        self.root_salt = 0  # root-only body edit salt (exercises WarmProgramCache root recheck)
        self.history = []
        base, _ = variants.get("none", 1)
        self.leaves = sorted(path for path, data in base.items()
                             if path.endswith(".cx") and "/unit" in path and not module_imports(data))
        self.importers = sorted(path for path, data in base.items()
                                if path.endswith(".cx") and module_imports(data))
        self.main = next((path for path in sorted(base) if path.endswith("/src/main.cx")), None)
        if generic or flags or reexport or static or conform or annotations:
            if self.main is None:
                raise SetupError("no main.cx for the generic / flag / re-export / static overlay")
            provider = module_imports(base[self.main])[0].split("::")[-1]
            found = [path for path in base if Path(path).stem == provider and path.endswith(".cx")]
            if len(found) != 1:
                raise SetupError(f"generic overlay: {len(found)} files for module {provider}")
            self.provider = (found[0], provider)
        if reexport or static:
            imports = module_imports(base[self.provider[0]])
            if not imports:
                raise SetupError(f"re-export / static overlay: provider {self.provider[1]} imports nothing")
            stem = imports[0].split("::")[-1]
            found = [path for path in base if Path(path).stem == stem and path.endswith(".cx")]
            if len(found) != 1:
                raise SetupError(f"re-export / static overlay: {len(found)} files for module {stem}")
            self.origin = (found[0], imports[0])  # (defining file, path as the provider spells it)
        self.ops = (OPS + (("generic",) if generic else ()) + (("flag",) if flags else ())
                    + (("reexport",) if reexport else ()) + (("static",) if static else ())
                    + (("conform",) if conform else ())
                    + (("annotations",) if annotations else ())
                    + (("root_body",) if root_edits and self.main is not None else ()))

    def failing(self):
        """The flag overlay's current state makes main's check fail (E0830 / E0851)."""
        return self.flags is not None and self.flags[0] != "plain"

    def desired(self):
        files, expected = self.variants.get(*self.variant)
        files = dict(files)
        for path, module in self.added:
            head, sep, rest = files[path].partition(b"\n\nimport ")
            files[path] = head + b"\n\nimport " + module.encode() + b";\nimport " + rest if sep else files[path]
        if self.generic:
            path, module = self.provider
            files[path] = files[path] + generic_fn(self.generic)
            calls = (f"    total = {module}::gmix(total, total + 1);\n"
                     f"    if (!{module}::gmix(true, false)) {{\n        return 201;\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("generic overlay: main has no return line")
            files[self.main] = files[self.main].replace(ret, calls + ret)
        if self.flags:
            path, module = self.provider
            files[path] = files[path] + flag_fns(*self.flags)
            calls = (f"    if ({module}::fflag(7) != 8) {{\n        {module}::fstop(1);\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("flag overlay: main has no return line")
            files[self.main] = files[self.main].replace(ret, calls + ret)
        if self.reexport:
            origin, spelled = self.origin
            path, module = self.provider
            files[origin] = files[origin] + reexport_struct(self.reexport)
            line = f"import {spelled};\n".encode()
            if line not in files[path]:
                raise SetupError(f"re-export overlay: provider has no `import {spelled};` line")
            files[path] = files[path].replace(
                line, line + f"pub import {spelled}::Rexp;\npub import {spelled}::rexp_get;\n".encode(), 1)
            calls = (f"    if ({module}::rexp_get({module}::Rexp {{ a: 5, b: 9 }}) != 5) {{\n"
                     f"        return 202;\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("re-export overlay: main has no return line")
            files[self.main] = files[self.main].replace(ret, calls + ret)
        if self.static:
            origin, spelled = self.origin
            path, module = self.provider
            files[origin] = files[origin] + static_struct(self.static)
            stem = spelled.split("::")[-1]
            files[path] = files[path] + (f"\npub static SROOT: {stem}::Sroot = {stem}::Sroot {{ a: 5, b: 9 }};\n"
                                         ).encode()
            calls = (f"    if ({module}::SROOT.a != 5) {{\n        return 203;\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("static overlay: main has no return line")
            files[self.main] = files[self.main].replace(ret, calls + ret)
        if self.conform:
            path, module = self.provider
            files[path] = files[path] + conform_items(self.conform)
            calls = (f"    if (cnf_get<{module}::Cnfs>() == 0) {{\n        return 204;\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("conform overlay: main has no return line")
            files[self.main] = (files[self.main].replace(ret, calls + ret) +
                                (f"\nfn cnf_get<T: {module}::Cnf>(): u64 {{\n    let q: u64 = 0;\n"
                                 "    return q + T.N;\n}\n").encode())
        if self.annotations:
            path, module = self.provider
            files[path] = files[path] + annotation_items(module, self.annotations)
            imp = f"import {module};\n".encode()
            if imp in files[self.main]:
                files[self.main] = files[self.main].replace(imp, imp + b"import std::meta;\n", 1)
            else:
                files[self.main] = b"import std::meta;\n" + files[self.main]
            calls = (f"    if (ann_check<{module}::AnnRec>() == 0) {{\n        return 205;\n    }}\n").encode()
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("annotations overlay: main has no return line")
            files[self.main] = (files[self.main].replace(ret, calls + ret) +
                                (f"\nfn ann_check<T: meta::Record>(): u64 {{\n"
                                 f"    var sum: u64 = 0;\n"
                                 f"    if let ann = meta::of<T>().annotation<{module}::AStruct>() {{\n"
                                 f"        sum += ann.bonus;\n"
                                 f"    }}\n"
                                 f"    const for (f in meta::fields<T>()) {{\n"
                                 f"        if let skip = f.annotation<{module}::ASkip>() {{\n"
                                 f"            discard skip;\n"
                                 f"        }} else if let tag = f.annotation<{module}::ATag>() {{\n"
                                 f"            sum += tag.weight;\n"
                                 f"        }}\n"
                                 f"    }}\n"
                                 f"    return sum;\n}}\n").encode())
        if self.root_salt and self.main is not None:
            ret = b"    return (total % 200) as i32;\n"
            if ret not in files[self.main]:
                raise SetupError("root_body overlay: main has no return line")
            bump = f"    let _root_salt: u64 = {self.root_salt};\n    total = total + _root_salt - _root_salt;\n".encode()
            files[self.main] = files[self.main].replace(ret, bump + ret)
        return files, expected

    def write(self, keep_mtime=False):
        files, _ = self.desired()
        changed = []
        for path, data in files.items():
            target = self.root / path
            if target.exists() and target.read_bytes() == data:
                continue
            old = target.stat() if target.exists() else None
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            if keep_mtime and old is not None:
                os.utime(target, ns=(old.st_atime_ns, old.st_mtime_ns))
            changed.append(path)
        return changed

    def snapshot(self):
        return (self.variant, list(self.added), self.generic, self.flags, self.reexport, self.static,
                self.conform, self.annotations, self.root_salt)

    def apply(self, op, rng):
        """Applies `op`; returns a short description (or None when it does not apply here)."""
        if op == "gen":
            edit = rng.pick(CONTENT_EDITS)
            salt = 1 + rng.below(9)
            if (edit, salt) == self.variant:
                return None
            self.history.append(self.snapshot())
            self.variant = (edit, salt)
            return f"gen {edit} {salt} ({len(self.write())} files)"
        if op == "revert":
            (self.variant, self.added, self.generic, self.flags, self.reexport, self.static,
             self.conform, self.annotations, self.root_salt) = (
                self.history.pop() if self.history else
                (("none", 1), [], 1 if self.generic else 0, ("plain", "never") if self.flags else None,
                 REEXPORT_STATES[0] if self.reexport else None, REEXPORT_STATES[0] if self.static else None,
                 CONFORM_STATES[0] if self.conform else None,
                 ANNOTATION_STATES[0] if self.annotations else None, 0))
            return f"revert ({len(self.write())} files)"
        if op == "touch":
            path = rng.pick(sorted(self.desired()[0]))
            if not path.endswith(".cx"):
                return None
            target = self.root / path
            stat = target.stat()
            os.utime(target, ns=(stat.st_atime_ns, stat.st_mtime_ns + 2_000_000_000))
            return f"touch {path}"
        if op == "keep":
            edit = rng.pick(("body", "leaf"))
            current = self.variant[1] if self.variant[0] == edit else 1
            salt = 1 + rng.below(9)
            if salt == current:
                return None
            self.history.append(self.snapshot())
            self.variant = (edit, salt)
            return f"keep {edit} {salt} ({len(self.write(keep_mtime=True))} files, mtimes kept)"
        if op == "import":
            path = rng.pick(self.importers)
            files, _ = self.desired()
            present = set(module_imports(files[path]))
            choices = [Path(leaf).stem for leaf in self.leaves if Path(leaf).stem not in present]
            if not choices:
                return None
            module = rng.pick(choices)
            self.history.append(self.snapshot())
            self.added = self.added + [(path, module)]
            self.write()
            return f"import {module} in {path}"
        if op == "drop":
            if not self.added:
                return None
            self.history.append(self.snapshot())
            gone = rng.pick(self.added)
            self.added = [entry for entry in self.added if entry != gone]
            self.write()
            return f"drop {gone[1]} in {gone[0]}"
        if op == "generic":
            salt = 1 + rng.below(9)
            if salt == self.generic:
                return None
            self.history.append(self.snapshot())
            self.generic = salt
            return f"generic {salt} ({len(self.write())} files)"
        if op == "flag":
            state = (rng.pick(FFLAG_STATES), rng.pick(FSTOP_STATES))
            if state == self.flags:
                return None
            self.history.append(self.snapshot())
            self.flags = state
            return f"flag {state[0]} {state[1]} ({len(self.write())} files)"
        if op == "reexport":
            self.history.append(self.snapshot())
            self.reexport = REEXPORT_STATES[1 - REEXPORT_STATES.index(self.reexport)]
            return f"reexport {self.reexport} ({len(self.write())} files)"
        if op == "static":
            self.history.append(self.snapshot())
            self.static = REEXPORT_STATES[1 - REEXPORT_STATES.index(self.static)]
            return f"static {self.static} ({len(self.write())} files)"
        if op == "conform":
            self.history.append(self.snapshot())
            self.conform = CONFORM_STATES[1 - CONFORM_STATES.index(self.conform)]
            return f"conform {self.conform} ({len(self.write())} files)"
        if op == "annotations":
            state = rng.pick(ANNOTATION_STATES)
            if state == self.annotations:
                return None
            self.history.append(self.snapshot())
            self.annotations = state
            return f"annotations {state} ({len(self.write())} files)"
        if op == "root_body":
            salt = 1 + rng.below(9)
            if salt == self.root_salt:
                return None
            self.history.append(self.snapshot())
            self.root_salt = salt
            return f"root_body {salt} ({len(self.write())} files)"
        raise ValueError(op)


PROFILE = "dev"  # --release (P2 a3: O2 per-module CGUs) -> "release"
OPT_LEVEL = None  # --opt-level N (P2 a7: O1 fast-dev CGUs + copies, D-P2.35) -> forwarded to crux
DAEMON_MODE = False  # --daemon (P4A: incremental builds via resident daemon vs --no-daemon clean)
DAEMON_ID = None
DAEMON_WARM_HITS = 0
DAEMON_ROOT_WARM_HITS = 0
DAEMON_NON_ROOT_WARM_HITS = 0


def _daemon_env(use_daemon):
    env = dict(os.environ)
    if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
        env["CLYNX_STD_CACHE"] = "off"
    if DAEMON_ID:
        env["CLYNX_DAEMON_ID"] = DAEMON_ID
    env.pop("CRUX_DAEMON", None)
    if use_daemon is True:
        env["CLYNX_DAEMON"] = "1"
        env["CLYNX_DAEMON_IDLE_SECS"] = "300"
        env["CRUX_INTERNAL_BORROW_SMALL"] = ""
    elif use_daemon is False:
        env["CLYNX_DAEMON"] = "off"
    return env


def build(crux, app, timings, use_daemon=None):
    timings.unlink(missing_ok=True)
    env = _daemon_env(use_daemon)
    daemon_flag = ["--daemon"] if use_daemon is True else (["--no-daemon"] if use_daemon is False else [])
    run = subprocess.run([str(crux), "build", "--manifest-path", str(app / "crux.toml"), "--offline",
                          "--timings", str(timings), "--debug=none",  # D506: exe bytes compared
                          *daemon_flag,
                          *(["--release"] if PROFILE == "release" else []),
                          *([f"--opt-level={OPT_LEVEL}"] if OPT_LEVEL is not None else [])],
                         capture_output=True, text=True, timeout=900, env=env)
    result = {"crux_exit": run.returncode}
    if run.returncode:
        result["error"] = (run.stdout + run.stderr)[-2000:]
        result["codes"] = sorted(set(re.findall(r"\bE\d{4}\b", run.stdout + run.stderr)))
        return result
    counters = json.loads(timings.read_text()).get("counters", {})
    result["built"] = counters.get("cgus_built")
    result["reused"] = counters.get("cgus_reused")
    result["modules_checked"] = counters.get("modules_checked")
    exe = app / ".crux" / "build" / PROFILE / ("app" + EXE)
    program = subprocess.run([str(exe)], capture_output=True, timeout=120)
    result["exit"] = program.returncode
    result["stdout"] = hashlib.sha256(program.stdout).hexdigest()[:16]
    result["exe"] = hashlib.sha256(exe.read_bytes()).hexdigest()
    slots = [json.loads(path.read_text()) for path in (app / ".crux" / "compiler" / "cache").glob("*/metadata.json")]
    slots = [slot for slot in slots if Path(slot["output"]) == exe]
    if len(slots) != 1:
        raise SetupError(f"{len(slots)} cache slots name {exe}")
    result["cgus"] = [(cgu["name"], cgu["key"], cgu["digest"]) for cgu in slots[0]["cgus"]]
    return result


def compare(incremental, clean, expected, failing=False):
    """`failing`: the project is expected not to build (the flag overlay's unsafe / target_feature
    callee): both builds must fail with the same diagnostic codes, never an accepted incremental build."""
    problems = []
    if failing:
        if not incremental.get("crux_exit"):
            problems.append("incremental build accepted a project the clean build rejects")
        if incremental.get("codes") != clean.get("codes"):
            problems.append(f"diagnostics: incremental {incremental.get('codes')} != clean {clean.get('codes')}")
        if incremental.get("crux_exit") != clean.get("crux_exit"):
            problems.append(f"crux_exit: incremental {incremental.get('crux_exit')!r} != clean {clean.get('crux_exit')!r}")
        if not clean.get("codes"):
            problems.append("clean build failed without a diagnostic code: " + clean.get("error", ""))
        return problems
    for key in ("crux_exit", "exit", "stdout", "exe"):
        if incremental.get(key) != clean.get(key):
            problems.append(f"{key}: incremental {incremental.get(key)!r} != clean {clean.get(key)!r}")
    if incremental.get("cgus") != clean.get("cgus"):
        a, b = incremental.get("cgus") or [], clean.get("cgus") or []
        diff = [i for i in range(max(len(a), len(b))) if i >= len(a) or i >= len(b) or a[i] != b[i]]
        problems.append(f"cgus differ at {diff[:5]} ({len(a)} vs {len(b)})")
    if incremental.get("crux_exit") == 0 and incremental.get("exit") != expected:
        problems.append(f"program exit {incremental.get('exit')} != evaluator {expected}")
    if incremental.get("crux_exit"):
        problems.append("incremental build failed: " + incremental.get("error", ""))
    return problems


def retried(action, *paths):
    """Windows: an on-access scanner (or the program just run) can hold a file of the tree for a
    moment, failing a rename / delete with ACCESS_DENIED; retried for up to 10 s."""
    for attempt in range(100):
        try:
            return action(*paths)
        except PermissionError:
            if attempt == 99:
                raise
            time.sleep(0.1)


def run_sequence(args, crux, work, variants, base_dir, number, log):
    rng = Rng(args.seed * 1_000_003 + number)
    app_root = work / "run"
    if app_root.exists():
        retried(shutil.rmtree, app_root)
    shutil.copytree(base_dir, app_root)
    project = Project(app_root, variants, args.generic, args.flags, args.reexport, args.static, args.conform,
                      args.annotations, root_edits=DAEMON_MODE)
    if args.generic or args.flags or args.reexport or args.static or args.conform or args.annotations:
        project.write()  # the overlays on the base copy before the cold build
    app = app_root / "app"
    timings = work / "timings.json"
    first = build(crux, app, timings, True) if DAEMON_MODE else build(crux, app, timings)
    _, expected = project.desired()
    problems = compare(first, first, expected)
    steps = [f"cold built {first.get('built')}"]
    ops_done = []
    global DAEMON_WARM_HITS, DAEMON_ROOT_WARM_HITS, DAEMON_NON_ROOT_WARM_HITS
    # Under --daemon, always exercise one deterministic root-only body edit AND one deterministic
    # non-root body edit right after cold build (without consuming `rng`, preserving replay
    # reproducibility) to verify WarmProgramCache reuse for BOTH root and non-root modules.
    if DAEMON_MODE and not problems and project.main is not None:
        project.history.append(project.snapshot())
        project.root_salt = 1
        project.write()
        warm_inc = build(crux, app, timings, True)
        if warm_inc.get("modules_checked") == 1:
            DAEMON_WARM_HITS += 1
            DAEMON_ROOT_WARM_HITS += 1
        aside = app / ".crux-incremental"
        retried(os.replace, app / ".crux", aside)
        try:
            warm_clean = build(crux, app, timings, False)
        finally:
            if (app / ".crux").exists():
                retried(shutil.rmtree, app / ".crux")
            retried(os.replace, aside, app / ".crux")
        _, expected = project.desired()
        problems = compare(warm_inc, warm_clean, expected, project.failing())
        steps.append(f"daemon_root_warm: mods {warm_inc.get('modules_checked')} built {warm_inc.get('built')} reused {warm_inc.get('reused')}")
    if DAEMON_MODE and not problems and project.main is not None:
        saved_variant = project.variant
        project.variant = ("body", 2)
        project.write()
        nr_inc = build(crux, app, timings, True)
        if nr_inc.get("modules_checked") == 1:
            DAEMON_WARM_HITS += 1
            DAEMON_NON_ROOT_WARM_HITS += 1
        aside = app / ".crux-incremental"
        retried(os.replace, app / ".crux", aside)
        try:
            nr_clean = build(crux, app, timings, False)
        finally:
            if (app / ".crux").exists():
                retried(shutil.rmtree, app / ".crux")
            retried(os.replace, aside, app / ".crux")
        _, expected = project.desired()
        problems = compare(nr_inc, nr_clean, expected, project.failing())
        steps.append(f"daemon_non_root_warm: mods {nr_inc.get('modules_checked')} built {nr_inc.get('built')} reused {nr_inc.get('reused')}")
        if not problems:
            project.variant = saved_variant
            project.write()
    count = 1 + rng.below(args.max_ops)
    while len(ops_done) < count and not problems:
        op = rng.pick(project.ops)
        what = project.apply(op, rng)
        if what is None:
            continue
        ops_done.append(what)
        incremental = build(crux, app, timings, True) if DAEMON_MODE else build(crux, app, timings)
        if DAEMON_MODE and incremental.get("modules_checked") == 1:
            DAEMON_WARM_HITS += 1
            if op == "root_body":
                DAEMON_ROOT_WARM_HITS += 1
            elif what.startswith(("gen body", "gen leaf", "keep body", "keep leaf", "revert")):
                DAEMON_NON_ROOT_WARM_HITS += 1
        aside = app / ".crux-incremental"
        retried(os.replace, app / ".crux", aside)
        try:
            clean = build(crux, app, timings, False) if DAEMON_MODE else build(crux, app, timings)
        finally:
            if (app / ".crux").exists():
                retried(shutil.rmtree, app / ".crux")
            retried(os.replace, aside, app / ".crux")
        _, expected = project.desired()
        problems = compare(incremental, clean, expected, project.failing())
        steps.append(f"{what}: built {incremental.get('built')} reused {incremental.get('reused')}")
        if op == "touch" and not problems and incremental.get("built"):
            problems.append(f"touch rebuilt {incremental.get('built')} CGUs (bytes unchanged)")
    status = "FAIL" if problems else "ok"
    log.write(f"seq {number} {status}: " + "; ".join(steps) + "\n")
    for problem in problems:
        log.write(f"  {problem}\n")
    log.flush()
    return problems, ops_done


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--sequences", type=int, default=500)
    parser.add_argument("--first", type=int, default=0)
    parser.add_argument("--max-ops", type=int, default=6)
    parser.add_argument("--size", choices=sorted(gen_project.SIZES), default="10k")
    parser.add_argument("--lines", type=int)
    parser.add_argument("--modules", type=int)
    parser.add_argument("--log")
    parser.add_argument("--regressions")
    parser.add_argument("--replay")
    parser.add_argument("--time-limit", type=float)
    parser.add_argument("--stop-file")
    parser.add_argument("--generic", action="store_true",
                        help="R4c c4: add the gmix<T> overlay and the `generic` op (body salt 1..9)")
    parser.add_argument("--flags", action="store_true",
                        help="P2 b4: add the fflag / fstop callee-flag overlay and the `flag` op "
                             "(unsafe / target_feature / never toggles)")
    parser.add_argument("--reexport", action="store_true",
                        help="P2 b5 fix: add the Rexp `pub import` overlay and the `reexport` op "
                             "(field order toggles seen only through re-exports)")
    parser.add_argument("--static", action="store_true",
                        help="D-P2.20 audit: add the Sroot `pub static` overlay and the `static` op "
                             "(field order toggles seen only through the provider's static)")
    parser.add_argument("--conform", action="store_true",
                        help="b5 verifier: add the private `const Cnfs.N` overlay and the `conform` op "
                             "(value toggles seen only through a generic bound)")
    parser.add_argument("--annotations", action="store_true",
                        help="UA.7: add user annotation overlay `@ATag` / `@AStruct` / `@ASkip` and the "
                             "`annotations` op (value/presence toggles inspected via `const for`)")
    parser.add_argument("--release", action="store_true",
                        help="P2 a3: build every state with --release (O2 CGUs), compare as at O0")
    parser.add_argument("--opt-level", type=int, choices=(0, 1, 2),
                        help="P2 a7: build every state with --opt-level=N (1 = fast-dev O1 CGUs + copies)")
    parser.add_argument("--daemon", action="store_true",
                        help="P4A: run incremental builds through an isolated resident compiler daemon "
                             "and verify exact parity against clean --no-daemon builds")
    args = parser.parse_args(argv)
    global PROFILE, OPT_LEVEL, DAEMON_MODE, DAEMON_ID, DAEMON_WARM_HITS
    global DAEMON_ROOT_WARM_HITS, DAEMON_NON_ROOT_WARM_HITS
    PROFILE = "release" if args.release else "dev"
    OPT_LEVEL = args.opt_level
    DAEMON_MODE = bool(args.daemon)
    DAEMON_ID = f"incfuzz-{os.getpid()}-{time.monotonic_ns()}" if DAEMON_MODE else None
    DAEMON_WARM_HITS = 0
    DAEMON_ROOT_WARM_HITS = 0
    DAEMON_NON_ROOT_WARM_HITS = 0
    crux = Path(args.crux).resolve()
    if not crux.is_file():
        print(f"incremental_fuzz: no crux at {crux}", file=sys.stderr)
        return 2
    work = Path(args.work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    log = open(args.log, "a", encoding="utf-8") if args.log else sys.stdout
    jobs = []  # (seed, sequence, size, lines, modules, max_ops, recorded ops; None for a new sequence)
    if args.replay:
        for entry in json.loads(Path(args.replay).read_text()):
            jobs.append((entry["seed"], entry["sequence"], entry["size"], entry.get("lines"), entry.get("modules"),
                         entry.get("max_ops", args.max_ops), entry.get("ops", []), entry.get("generic", False),
                         entry.get("flags", False), entry.get("reexport", False), entry.get("static", False),
                         entry.get("conform", False), entry.get("annotations", False)))
    jobs += [(args.seed, number, args.size, args.lines, args.modules, args.max_ops, None, args.generic, args.flags,
              args.reexport, args.static, args.conform, args.annotations)
             for number in range(args.first, args.first + args.sequences)]
    started = time.monotonic()
    log.write(f"incremental_fuzz: crux {crux} seed {args.seed} jobs {len(jobs)} max-ops {args.max_ops} "
              f"size {args.size} lines {args.lines} modules {args.modules}\n")
    sys.setrecursionlimit(10_000)
    failures = done = ops_total = 0
    shapes = {}
    if DAEMON_MODE:
        started_d = subprocess.run([str(crux), "daemon", "start", "--idle-timeout=300"],
                                   capture_output=True, text=True, timeout=30, env=_daemon_env(True))
        if started_d.returncode != 0:
            print(f"incremental_fuzz: daemon start failed: {started_d.stdout}{started_d.stderr}", file=sys.stderr)
            return 2
    try:
        for (seed, number, size, lines, modules, max_ops, recorded, generic, flags, reexport, static, conform,
             annotations) in jobs:
            if args.time_limit and time.monotonic() - started > args.time_limit:
                log.write("stopped: time limit\n")
                break
            if args.stop_file and Path(args.stop_file).exists():
                log.write("stopped: stop file\n")
                break
            shape = (seed, size, lines, modules)
            if shape not in shapes:
                variants = Variants(seed, size, lines, modules)
                base_dir = work / f"base-{len(shapes)}"
                if base_dir.exists():
                    shutil.rmtree(base_dir)
                for path, data in variants.get("none", 1)[0].items():
                    (base_dir / path).parent.mkdir(parents=True, exist_ok=True)
                    (base_dir / path).write_bytes(data)
                shapes[shape] = (variants, base_dir)
            variants, base_dir = shapes[shape]
            sequence_args = argparse.Namespace(**{**vars(args), "seed": seed, "max_ops": max_ops,
                                                  "generic": generic, "flags": flags,
                                                  "reexport": reexport, "static": static,
                                                  "conform": conform, "annotations": annotations})
            problems, ops_done = run_sequence(sequence_args, crux, work, variants, base_dir, number, log)
            if recorded is not None and ops_done[:len(recorded)] != recorded:
                problems.append(f"replay diverged from the recorded ops {recorded}")
            done += 1
            ops_total += len(ops_done)
            if problems:
                failures += 1
                print(f"incremental_fuzz: seed {seed} sequence {number} FAILED after {ops_done}:", file=sys.stderr)
                for problem in problems:
                    print(f"  {problem}", file=sys.stderr)
                if args.regressions and recorded is None:
                    path = Path(args.regressions)
                    saved = json.loads(path.read_text()) if path.exists() else []
                    saved.append({"seed": seed, "sequence": number, "size": size, "lines": lines,
                                  "modules": modules, "max_ops": max_ops, "ops": ops_done, "failure": problems[0][:300],
                                  **({"generic": True} if generic else {}),
                                  **({"flags": True} if flags else {}),
                                  **({"reexport": True} if reexport else {}),
                                  **({"static": True} if static else {}),
                                  **({"conform": True} if conform else {}),
                                  **({"annotations": True} if annotations else {})})
                    path.write_text(json.dumps(saved, indent=1) + "\n")
        if DAEMON_MODE and done > 0 and failures == 0:
            st = subprocess.run([str(crux), "daemon", "status", "--format", "json"],
                                capture_output=True, text=True, timeout=15, env=_daemon_env(True))
            if st.returncode != 0:
                failures += 1
                print(f"incremental_fuzz: daemon status check failed: {st.stdout}{st.stderr}", file=sys.stderr)
            else:
                info = json.loads(st.stdout)
                if info.get("status") != "running" or info.get("requests_served", 0) < done:
                    failures += 1
                    print(f"incremental_fuzz: daemon did not serve expected requests: {info}", file=sys.stderr)
                elif DAEMON_NON_ROOT_WARM_HITS < 1 or (not args.annotations and DAEMON_ROOT_WARM_HITS < 1):
                    failures += 1
                    print(f"incremental_fuzz: daemon missing warm hits (root={DAEMON_ROOT_WARM_HITS}, "
                          f"non_root={DAEMON_NON_ROOT_WARM_HITS}, total={DAEMON_WARM_HITS}); status={info}",
                          file=sys.stderr)
    except SetupError as error:
        print(f"incremental_fuzz: setup: {error}", file=sys.stderr)
        return 2
    finally:
        if DAEMON_MODE:
            subprocess.run([str(crux), "daemon", "stop"],
                           capture_output=True, text=True, timeout=15, env=_daemon_env(True))
            DAEMON_MODE = False
            DAEMON_ID = None
    daemon_note = (f", warm_hits={DAEMON_WARM_HITS} (root={DAEMON_ROOT_WARM_HITS}, "
                   f"non_root={DAEMON_NON_ROOT_WARM_HITS})" if args.daemon else "")
    summary = (f"incremental_fuzz: {done} sequences, {ops_total} ops, {failures} failed"
               f"{daemon_note}, {time.monotonic() - started:.0f} s")
    log.write(summary + "\n")
    if log is not sys.stdout:
        print(summary)
        log.close()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
