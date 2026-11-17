"""scripts/gen_project.py acceptance (fast-builds P1 step 1): determinism, shape, format
stability, and the 10k Crux project + C twin building and exiting identically, base and per edit op.

Usage: test_gen_project.py CRUX CLANG WORK HOST_INCLUDE HOST_LIB [unittest args]
HOST_INCLUDE / HOST_LIB: configured SDK paths joined by "|" (may be empty) for the C twin's clang.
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
for name, value in (("INCLUDE", sys.argv[4]), ("LIB", sys.argv[5])):
    if value:
        CLANG_ENV[name] = value.replace("|", os.pathsep)
sys.argv[1:] = sys.argv[6:]
EXE = ".exe" if os.name == "nt" else ""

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

    def test_format_stable(self):
        files = sorted(str(p) for p in self.base.rglob("*.cx"))
        run = subprocess.run([str(TOOL), "fmt", "--check", *files], capture_output=True, text=True, timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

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
                self.build_and_run(project, op)
                generate(project, "--size", "10k", "--seed", "1")  # restore
                self.assertEqual(generated(project), base_files)


if __name__ == "__main__":
    unittest.main()
