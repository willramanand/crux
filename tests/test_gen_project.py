"""scripts/gen_project.py acceptance (fast-builds P1 step 1): determinism, shape, format
stability, and the 10k Crux project + C twin building and exiting identically, base and per edit op.

Usage: test_gen_project.py CRUX CLANG WORK [include=PATHS] [lib=PATHS] [unittest args]
PATHS: configured SDK paths joined by "|" (may be empty), set as INCLUDE / LIB for the C twin's clang.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "scripts" / "gen_project.py"
TOOL = Path(sys.argv[1]).resolve()
CLANG = Path(sys.argv[2]).resolve()
WORK = Path(sys.argv[3]).resolve()
CLANG_ENV = dict(os.environ)
REST = sys.argv[4:]
for prefix, name in (("include=", "INCLUDE"), ("lib=", "LIB")):
    for arg in [a for a in REST if a.startswith(prefix)]:
        REST.remove(arg)
        if arg[len(prefix):]:
            CLANG_ENV[name] = arg[len(prefix):].replace("|", os.pathsep)
sys.argv[1:] = REST
EXE = ".exe" if os.name == "nt" else ""

# Seed-1 10k tree digest, pinned so output determinism holds across hosts and Python versions,
# not only within one run. Output bytes change -> bump FORMAT_VERSION in the generator + re-pin.
SEED1_10K_DIGEST = "6cb53d805bcf54b95e813cdedfa5e75a92e9890b22a230e0ffc61aee583e2cb9"

sys.path.insert(0, str(GENERATOR.parent))
import gen_project  # noqa: E402  (in-process seed sweep)


def generate(out, *args, edit="none"):
    run = subprocess.run([sys.executable, "-I", str(GENERATOR), "--out", str(out), "--edit", edit, *args],
                         capture_output=True, text=True, timeout=600)
    if run.returncode:
        raise AssertionError(run.stdout + run.stderr)
    return json.loads(run.stdout)


def tree(root):
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in sorted(root.rglob("*")) if p.is_file()}


def generated(root):
    """The generator's own output: build products (`.crux/`, the tool-written lock) excluded."""
    return {p: d for p, d in tree(root).items() if "/.crux/" not in p and not p.endswith("/crux.lock")}


def digest(files):
    h = hashlib.sha256()
    for path in sorted(files):
        h.update(path.encode() + b"\0" + hashlib.sha256(files[path]).digest())
    return h.hexdigest()


def fresh(name):
    path = WORK / name
    if path.exists():
        shutil.rmtree(path)
    return path


class GeneratorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        WORK.mkdir(parents=True, exist_ok=True)
        cls.base = fresh("base")
        generate(cls.base, "--size", "10k", "--seed", "1")
        cls.info = json.loads((cls.base / "project.json").read_text())

    def test_same_seed_same_bytes(self):
        # Separate interpreter processes, so per-process hash seeds cannot hide ordering bugs.
        again = fresh("again")
        reported = generate(again, "--size", "10k", "--seed", "1")
        self.assertEqual(digest(tree(again)), digest(tree(self.base)))
        self.assertEqual(reported["digest"], digest(tree(self.base)))
        self.assertEqual(reported["digest"], SEED1_10K_DIGEST,
                         "output bytes changed: bump FORMAT_VERSION and re-pin SEED1_10K_DIGEST")
        other = fresh("other")
        generate(other, "--size", "10k", "--seed", "2")
        self.assertNotEqual(digest(tree(other)), digest(tree(self.base)))

    def test_shape_matches_budget(self):
        shape, crux = self.info["shape"], self.info["crux"]
        self.assertEqual((shape["modules"], shape["packages"]), (20, 1))
        self.assertTrue(8 <= shape["depth"] <= 12, shape)
        self.assertTrue(30 <= crux["bytes_per_line"] <= 40, crux)
        self.assertTrue(9_500 <= crux["lines"] <= 11_000, crux)
        self.assertGreater(shape["max_fan_in"], 2, "fan-in is not a single chain")
        # Every generated fn executes, so equal twin exits cover all emitted code.
        self.assertEqual(self.info["functions_reached"], shape["functions"])
        # The loader only compiles imported modules: every generated module has an importer.
        sources = {p.stem: p.read_text() for p in (self.base / "crux/app/src").glob("*.cx")}
        for name in sources:
            if name.startswith("unit"):
                importers = [o for o, text in sources.items() if re.search(rf"^import {name};$", text, re.M)]
                self.assertTrue(importers, name)
        # Cross-module calls: several modules call into the same imported module.
        callers = [o for o, text in sources.items() if "unit0::process0_" in text]
        self.assertGreaterEqual(len(callers), 2)

    def assert_formatted(self, root):
        files = sorted(str(p) for p in root.rglob("*.cx") if "/.crux/" not in p.as_posix())
        for start in range(0, len(files), 100):  # keeps the Windows command line short
            run = subprocess.run([str(TOOL), "fmt", "--check", *files[start:start + 100]],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_format_stable(self):
        self.assert_formatted(self.base)

    def build_and_run(self, project, label):
        crux_exe = WORK / f"{label}-crux{EXE}"
        c_exe = WORK / f"{label}-c{EXE}"
        built = subprocess.run([str(TOOL), "build", "--manifest-path", str(project / "crux/app/crux.toml"),
                                "--offline", "-o", str(crux_exe)], capture_output=True, text=True, timeout=600)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        compiled = subprocess.run([str(CLANG), "-O0", "-std=c11", "-w", "@sources.rsp", "-o", str(c_exe)],
                                  cwd=project / "c", env=CLANG_ENV, capture_output=True, text=True, timeout=600)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        crux_exit = subprocess.run([str(crux_exe)], timeout=60).returncode
        c_exit = subprocess.run([str(c_exe)], timeout=60).returncode
        expected = json.loads((project / "project.json").read_text())["expected_exit"]
        self.assertEqual((crux_exit, c_exit), (expected, expected), label)
        return expected

    def test_builds_and_edits_keep_twins_equal(self):
        project = fresh("edits")
        generate(project, "--size", "10k", "--seed", "1")
        base_files = generated(project)
        self.build_and_run(project, "none")
        for op in ("body", "public", "layout", "leaf"):
            with self.subTest(op=op):
                reported = generate(project, "--size", "10k", "--seed", "1", edit=op)
                edited = generated(project)
                self.assertEqual(sorted(edited), sorted(base_files), "edits never add or remove files")
                changed = {p for p in edited if p != "project.json" and edited[p] != base_files[p]}
                target = reported["edit_target"]

                def files(module, *suffixes):
                    return {f"crux/app/src/{module}.cx"} | {f"c/pkg0/{module}{s}" for s in suffixes}
                if op in ("body", "leaf"):
                    expected = files(target["module"], ".c")
                elif op == "layout":
                    expected = files(target["module"], ".h")
                else:
                    # The signature (.cx, .h, .c) plus every importer's call sites (.cx, .c).
                    expected = files(target["module"], ".c", ".h")
                    for importer in target["importer_modules"]:
                        expected |= files(importer, ".c")
                    self.assertEqual(len(target["importer_modules"]), target["importers"])
                    self.assertGreaterEqual(target["importers"], 1)
                self.assertEqual(changed, expected)
                # The edit is live: it moves the evaluator's unreduced result (layout permutes
                # fields only, so the program's meaning must stay the same).
                if op == "layout":
                    self.assertEqual(reported["expected_total"], self.info["expected_total"])
                else:
                    self.assertNotEqual(reported["expected_total"], self.info["expected_total"])
                self.assertEqual(reported["functions_reached"], self.info["functions_reached"])
                self.assert_formatted(project)
                self.build_and_run(project, op)
                generate(project, "--size", "10k", "--seed", "1")  # restore
                self.assertEqual(generated(project), base_files)

    def test_tiny_modules(self):
        # Line budget below one fn per module: every module still gets a pub + a private fn, so
        # every edit op has a target (was a raw StopIteration for `body`).
        shape = ("--lines", "100", "--modules", "40")
        project = fresh("tiny")
        for op in ("body", "public", "layout", "leaf"):
            with self.subTest(op=op):
                reported = generate(project, *shape, edit=op)
                self.assertEqual(reported["functions_reached"], reported["shape"]["functions"])
        self.build_and_run(project, "tiny-leaf")

    def test_seed_sweep(self):
        # In process (no builds): full coverage, live edits and no u64 overflow across seeds.
        depths = set()
        for seed in range(1, 11):
            base = None
            for op in gen_project.EDITS:
                _, info = gen_project.generate(seed, "10k", edit=op)
                self.assertEqual(info["functions_reached"], info["shape"]["functions"], (seed, op))
                if op == "none":
                    base = info["expected_total"]
                    depths.add(info["shape"]["depth"])
                    self.assertTrue(30 <= info["crux"]["bytes_per_line"] <= 40, (seed, info["crux"]))
                elif op == "layout":
                    self.assertEqual(info["expected_total"], base, seed)
                else:
                    self.assertNotEqual(info["expected_total"], base, (seed, op))
        self.assertGreater(len(depths), 1, "depth varies with the seed")

    def test_multi_package(self):
        # 16 packages over 32 modules: the DAG roots main imports sit in more than one package,
        # and `public` changes call sites across package boundaries (path dependencies).
        shape = ("--size", "10k", "--seed", "1", "--lines", "3000", "--modules", "32", "--packages", "16")
        project = fresh("multi")
        generate(project, *shape)
        info = json.loads((project / "project.json").read_text())
        self.assertEqual(info["functions_reached"], info["shape"]["functions"])
        main = (project / "crux/app/src/main.cx").read_text()
        self.assertRegex(main, r"(?m)^import pkg\d+::unit\d+;$", "a root outside the app package")
        self.assert_formatted(project)
        self.build_and_run(project, "multi-none")
        reported = generate(project, *shape, edit="public")
        packages = {path.split("/")[1] for path in reported["changed"] if path.startswith("c/")}
        self.assertGreater(len(packages), 1, reported["changed"])
        self.assert_formatted(project)
        self.build_and_run(project, "multi-public")


if __name__ == "__main__":
    unittest.main()
