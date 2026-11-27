"""scripts/gen_project.py acceptance (fast-builds P1 steps 1 + 2): determinism, shape, format
stability, and the 10k Crux project + every reference twin (C, C++, Rust, Go, C3) building and
exiting identically, base and per edit op. Twins are built with scripts/benchmark_builds.py's tool
definitions (same commands as the benchmark); a missing toolchain is reported and skipped.

Usage: test_gen_project.py CRUX CLANG WORK [include=PATHS] [lib=PATHS] [ninja=EXE] [cargo=EXE]
       [go=EXE] [c3c=EXE] [unittest args]
PATHS: configured SDK paths joined by "|" (may be empty), set as INCLUDE / LIB for clang.
An empty tool value means "not found" (that twin is skipped); an absent one is looked up on PATH.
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
REST = sys.argv[4:]
OPTIONS = {}
for name in ("include", "lib", "ninja", "cargo", "go", "c3c"):
    for arg in [a for a in REST if a.startswith(name + "=")]:
        REST.remove(arg)
        OPTIONS[name] = arg[len(name) + 1:]
sys.argv[1:] = REST
EXE = ".exe" if os.name == "nt" else ""

# Seed-1 10k tree digest, pinned so output determinism holds across hosts and Python versions,
# not only within one run. Output bytes change -> bump FORMAT_VERSION in the generator + re-pin.
SEED1_10K_DIGEST = "8eba4df72b236d6da3f00a8e3bfc1a67d7e84f3fb4b7d937837398a3983c0862"
# The c/ subtree is unchanged since FORMAT_VERSION 1 (step-1 measurements stay valid); twins added at
# version 2 must not move it. crux/ re-pinned at L1: `.slice(a, b)` -> `xs[a..b]` (D-C205 migration).
SEED1_10K_SUBTREES = {"crux/": "7993ea532b840e0b873d52e4f0a68226de20f3e61a64fcce0a6b8ea02dae0af7",
                      "c/": "e431f0ee648fdd79105a144e66919dcc69a9c297c4fce646973e8ab9104ef824"}

# P2 a1: seed-1 vortex tree (gen_vortex.generate(1)); vortex bytes change -> bump VORTEX_FORMAT + re-pin.
VORTEX_SEED1_DIGEST = "9717c07fa24c8f6de8a897465d6da92b69f13ded13ccf0d7a76b6584584a075b"

sys.path.insert(0, str(GENERATOR.parent))
import gen_project  # noqa: E402  (in-process seed sweep)
import gen_vortex  # noqa: E402  (P2 a1 vortex shape)
import benchmark_builds as bench  # noqa: E402  (twin build definitions)


def tool_path(name):
    value = OPTIONS.get(name, shutil.which(name))
    return value or None


def make_tools():
    clang = str(CLANG)
    include, lib = bench.paths_arg(OPTIONS.get("include")), bench.paths_arg(OPTIONS.get("lib"))
    ninja = bench.find_ninja(tool_path("ninja"))
    return [bench.Crux("crux", TOOL), bench.Ninja("c", clang, ninja, "c11", include, lib),
            bench.Ninja("cpp", bench.cxx_for(clang), ninja, "c++20", include, lib),
            bench.Cargo("rust", tool_path("cargo")), bench.Go("go", tool_path("go"), WORK),
            bench.C3("c3", tool_path("c3c"))]


TOOLS = make_tools()
AVAILABLE = [t for t in TOOLS if t.status != "unavailable"]
for _tool in TOOLS:
    if _tool.status == "unavailable":
        print(f"twin {_tool.name}: SKIPPED ({_tool.reason})", file=sys.stderr, flush=True)


def generate(out, *args, edit="none", before_settle=None):
    run = subprocess.run([sys.executable, "-I", str(GENERATOR), "--out", str(out), "--edit", edit, *args],
                         capture_output=True, text=True, timeout=600)
    if run.returncode:
        raise AssertionError(run.stdout + run.stderr)
    reported = json.loads(run.stdout)
    if before_settle:
        before_settle(reported)  # test hook: simulates a wall-clock step back
    settle_mtimes(Path(out), reported["changed"])
    return reported


def settle_mtimes(out, changed):
    """mtime-based twins (ninja, cargo) rebuild only inputs newer than their outputs. A wall clock
    that steps back between a build and the next edit (WSL2: realtime -0.5 s seen; gate-speed-t1.md
    Notes `### 2`) leaves edited files older -> "no work to do" -> stale exe. Moves such files to
    just past the newest output under WORK/build/<project>-*. Crux hashes content: unaffected."""
    if not isinstance(changed, list):  # fresh directory: the generator reports a count
        return 0
    outputs = [p for d in (WORK / "build").glob(f"{out.name}-*") for p in d.rglob("*") if p.is_file()]
    if not outputs:
        return 0
    floor = max(p.stat().st_mtime_ns for p in outputs)
    bumped = 0
    for path in changed:
        stat = (out / path).stat()
        if stat.st_mtime_ns <= floor:
            os.utime(out / path, ns=(stat.st_atime_ns, floor + 1_000_000))
            bumped += 1
    if bumped:
        print(f"{out.name}: {bumped} edited files not newer than build outputs (clock stepped back); mtime moved",
              file=sys.stderr, flush=True)
    return bumped


def tree(root):
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in sorted(root.rglob("*")) if p.is_file()}


def generated(root):
    """The generator's own output: build products (`.crux/`, tool-written locks) excluded."""
    return {p: d for p, d in tree(root).items()
            if "/.crux/" not in p and not p.endswith("/crux.lock") and p != "rust/Cargo.lock"}


def digest(files):
    h = hashlib.sha256()
    for path in sorted(files):
        h.update(path.encode() + b"\0" + hashlib.sha256(files[path]).digest())
    return h.hexdigest()


def fresh(name):
    path = WORK / name
    if path.exists():
        shutil.rmtree(path)
    for build in (WORK / "build").glob(f"{name}-*"):
        shutil.rmtree(build)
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
        files = tree(self.base)
        for prefix, pinned in SEED1_10K_SUBTREES.items():
            self.assertEqual(digest({p: d for p, d in files.items() if p.startswith(prefix)}), pinned,
                             f"{prefix} bytes changed: the step-1 Crux / C measurements no longer apply")
        self.assertEqual(reported["digest"], SEED1_10K_DIGEST,
                         "output bytes changed: bump FORMAT_VERSION and re-pin SEED1_10K_DIGEST")
        other = fresh("other")
        generate(other, "--size", "10k", "--seed", "2")
        self.assertNotEqual(digest(tree(other)), digest(tree(self.base)))

    def test_salt(self):
        # Salted edits differ per salt (content-keyed caches never hit), salt 1 = the plain edit.
        for op in gen_project.SALTED:
            with self.subTest(op=op):
                plain, info = gen_project.generate(1, "10k", edit=op)
                one, _ = gen_project.generate(1, "10k", edit=op, salt=1)
                two, info2 = gen_project.generate(1, "10k", edit=op, salt=2)
                self.assertEqual(plain, one)
                self.assertEqual(sorted(two), sorted(one))
                self.assertNotEqual(info2["expected_total"], info["expected_total"])
                self.assertEqual(info2["functions_reached"], info["functions_reached"])
        with self.assertRaises(ValueError):
            gen_project.generate(1, "10k", edit="layout", salt=2)
        with self.assertRaises(ValueError):
            gen_project.generate(1, "10k", edit="body", salt=0)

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
        # Every twin exists and has one source file per module.
        modules = [n for n in sources if n.startswith("unit")]
        for pattern in ("c/pkg0/{}.c", "cpp/pkg0/{}.cpp", "cpp/pkg0/{}.hpp", "rust/app/src/{}.rs",
                        "go/pkg0/{0}/{0}.go", "c3/pkg0/{}.c3"):
            for name in modules:
                self.assertTrue((self.base / pattern.format(name)).is_file(), pattern.format(name))

    def assert_formatted(self, root):
        files = sorted(str(p) for p in root.rglob("*.cx") if "/.crux/" not in p.as_posix())
        for start in range(0, len(files), 100):  # keeps the Windows command line short
            run = subprocess.run([str(TOOL), "fmt", "--check", *files[start:start + 100]],
                                 capture_output=True, text=True, timeout=120)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_format_stable(self):
        self.assert_formatted(self.base)

    def build_and_run(self, project, label):
        """Builds every available twin (incrementally per project) and checks exit == evaluator."""
        expected = json.loads((project / "project.json").read_text())["expected_exit"]
        exits = {}
        for tool in AVAILABLE:
            tool.setup(project, WORK / "build" / f"{project.name}-{tool.name}", "O0")
            run = subprocess.run(tool.command(), cwd=tool.cwd(), env=tool.env(), capture_output=True, text=True,
                                 timeout=600)
            self.assertEqual(run.returncode, 0, f"{label} {tool.name}:\n{run.stdout}{run.stderr}")
            exits[tool.name] = subprocess.run([str(tool.exe())], timeout=60).returncode
        self.assertEqual(exits, {t.name: expected for t in AVAILABLE}, label)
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

                def files(module, *kinds):
                    paths = {"cx": f"crux/app/src/{module}.cx", "c": f"c/pkg0/{module}.c",
                             "h": f"c/pkg0/{module}.h", "cpp": f"cpp/pkg0/{module}.cpp",
                             "hpp": f"cpp/pkg0/{module}.hpp", "rs": f"rust/app/src/{module}.rs",
                             "go": f"go/pkg0/{module}/{module}.go", "c3": f"c3/pkg0/{module}.c3"}
                    return {paths[k] for k in kinds}
                bodies = ("cx", "c", "cpp", "rs", "go", "c3")
                if op in ("body", "leaf"):
                    expected = files(target["module"], *bodies)
                elif op == "layout":
                    # Struct definitions; C++ designated initializers at importers follow field order.
                    expected = files(target["module"], "cx", "h", "hpp", "cpp", "rs", "go", "c3")
                    for importer in target["importer_modules"]:
                        expected |= files(importer, "cpp")
                else:
                    # The signature in every twin plus every importer's call sites.
                    expected = files(target["module"], *bodies, "h", "hpp")
                    for importer in target["importer_modules"]:
                        expected |= files(importer, *bodies)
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

    def test_generics_trees(self):
        # R4c c8 G9: `--generics` (generic cells) and `--generics mono` (its hand-monomorphized twin)
        # touch only crux/ .cx sources, keep fmt-stable text and the evaluator's exit, and build + run.
        shape = ("--lines", "400", "--modules", "6")
        plain, _ = gen_project.generate(1, "10k", lines=400, modules=6)
        for mode in gen_project.GENERICS:
            with self.subTest(mode=mode):
                files, info = gen_project.generate(1, "10k", lines=400, modules=6, generics=mode)
                self.assertEqual(info["generics"], mode)
                changed = sorted(p for p in files if p != "project.json" and files[p] != plain.get(p))
                self.assertTrue(changed and all(p.startswith("crux/") and p.endswith(".cx") for p in changed),
                                changed)
                marker = b"pub struct Cell0<T>" if mode == "generic" else b"pub struct Cell0U64"
                self.assertIn(marker, b"".join(files[p] for p in changed))
                project = fresh(f"generics-{mode}")
                reported = generate(project, *shape, "--generics", mode)
                self.assertEqual(reported["expected_exit"], json.loads(plain["project.json"])["expected_exit"])
                self.assert_formatted(project)
                crux = bench.Crux("crux", TOOL)
                crux.setup(project, WORK / "build" / f"generics-{mode}-crux", "O0")
                run = subprocess.run(crux.command(), cwd=crux.cwd(), env=crux.env(), capture_output=True, text=True,
                                     timeout=600)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertEqual(subprocess.run([str(crux.exe())], timeout=60).returncode, reported["expected_exit"])
        with self.assertRaises(ValueError):
            gen_project.generate(1, "10k", generics="poly")

    def test_edit_after_clock_step_rebuilds(self):
        # Regression (T1.2, WSL2 ext4): the wall clock stepped back between a twin build and the
        # next edit, the edited files got mtimes older than the objects, ninja did no work and the
        # c / cpp exes stayed stale. Simulated here by backdating the edited files below every output.
        ninja = [t for t in AVAILABLE if isinstance(t, bench.Ninja)]
        if not ninja:
            self.skipTest("no ninja twin available")
        shape = ("--lines", "100", "--modules", "8")
        project = fresh("step")
        base = generate(project, *shape)
        for tool in ninja:
            tool.setup(project, WORK / "build" / f"step-{tool.name}", "O0")
            subprocess.run(tool.command(), cwd=tool.cwd(), env=tool.env(), capture_output=True, check=True,
                           timeout=600)
        oldest = min(p.stat().st_mtime_ns for d in (WORK / "build").glob("step-*") for p in d.rglob("*")
                     if p.is_file())
        backdated = []

        def step_back(reported):
            for path in reported["changed"]:
                os.utime(project / path, ns=(oldest - 10**9, oldest - 10**9))
                backdated.append(path)

        edited = generate(project, *shape, edit="leaf", before_settle=step_back)
        self.assertNotEqual(edited["expected_exit"], base["expected_exit"], "the edit must move the exit")
        self.assertTrue(any(p.startswith(("c/", "cpp/")) for p in backdated), backdated)
        self.build_and_run(project, "step-leaf")

    def test_cgu_objects_deterministic(self):
        # P1c 12a (D33): an O0 build makes one object per module, each from its own module, and
        # five cold builds of the 10k project write byte-identical objects and executables
        # (lld-link /Brepro on Windows: no timestamp in the image). P1c 13: whatever the codegen
        # thread count (`crux build -j N` passed through to cruxc; none = one per hardware thread).
        project = fresh("cgu-determinism")
        shutil.copytree(self.base / "crux", project)
        app = project / "app"
        expected = json.loads((self.base / "project.json").read_text())["expected_exit"]
        exe = app / ".crux" / "build" / "dev" / ("app" + EXE)
        timings = project / "timings.json"
        modules = len(list((app / "src").glob("*.cx")))
        self.assertEqual(modules, self.info["shape"]["modules"] + 1)  # the units + main
        digests = []
        for build, jobs in enumerate((["-j", "1"], ["-j", "8"], [], ["-j", "4"], ["-j", "1"])):
            shutil.rmtree(app / ".crux", ignore_errors=True)
            run = subprocess.run([str(TOOL), "build", "--manifest-path", str(app / "crux.toml"), "--offline", *jobs,
                                  "--timings", str(timings)], capture_output=True, text=True, timeout=600)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            counters = json.loads(timings.read_text())["counters"]
            self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (modules, 0))
            # P1c 14b: the shared store, one object per CGU named by its key (D40).
            objects = sorted((app / ".crux" / "compiler" / "objects").glob("*.o"))
            self.assertEqual(len(objects), modules)
            digests.append({**{p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in objects},
                            "exe": hashlib.sha256(exe.read_bytes()).hexdigest()})
            self.assertEqual(subprocess.run([str(exe)], timeout=60).returncode, expected)
        self.assertEqual(modules, 21)
        for build, digest_set in enumerate(digests[1:], 2):
            self.assertEqual(digest_set, digests[0], f"cold build {build} differs from build 1")

    def test_cgu_incremental(self):
        # P1c 14b (D40/D41): one CGU per module at O0; an edit rebuilds exactly the CGUs whose key
        # moves, the rest are reused from the store, and the result equals a clean build's bytes.
        # P2 b5 (D-P2.20): a key folds each direct import's interface surface (its interface text
        # plus the surfaces of the units that text names), so an interface edit rebuilds the edited
        # module's direct importers and reaches further only through importers whose own interface
        # names it.
        project = fresh("cgu-incremental")
        generate(project, "--size", "10k", "--seed", "1")
        app = project / "crux" / "app"
        exe = app / ".crux" / "build" / "dev" / ("app" + EXE)
        compiler = app / ".crux" / "compiler"
        timings = project / "timings.json"
        modules = sorted(p.stem for p in (app / "src").glob("*.cx"))
        self.assertEqual(len(modules), 21)

        def build():
            run = subprocess.run([str(TOOL), "build", "--manifest-path", str(app / "crux.toml"), "--offline",
                                  "--timings", str(timings)], capture_output=True, text=True, timeout=600)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            data = json.loads(timings.read_text())
            slots = list((compiler / "cache").glob("*/metadata.json"))
            self.assertEqual(len(slots), 1, slots)
            cgus = json.loads(slots[0].read_text())["cgus"]
            # Project builds qualify module names by package (`p_<id>.unit3`).
            name = lambda cgu: cgu["name"].rsplit(".", 1)[-1]
            self.assertEqual(sorted(map(name, cgus)), modules)
            built = {name(c) for c in cgus if not c["reused"]}
            if set(data["milliseconds"]) == {"input_manifest"}:
                # P1c 15 (D42): a no-op hit skips the frontend and leaves metadata.json (the
                # previous build's per-CGU record) untouched: nothing was built.
                built = set()
            counters = data["counters"]
            self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (len(built), 21 - len(built)))
            expected = json.loads((project / "project.json").read_text())["expected_exit"]
            self.assertEqual(subprocess.run([str(exe)], timeout=60).returncode, expected)
            return built, data

        def image():
            return hashlib.sha256(exe.read_bytes()).hexdigest()

        def clean_image():
            # The same tree built from an empty cache (the incremental result must match it).
            aside = app / ".crux" / "compiler-aside"
            compiler.rename(aside)
            try:
                built, _ = build()
                self.assertEqual(len(built), 21)
                return image()
            finally:
                shutil.rmtree(compiler)
                aside.rename(compiler)

        def importers_of(module):
            # Transitive importers, from the `import <module>;` lines of every source.
            imports = {m: set(re.findall(r"^import (\w+);", (app / "src" / f"{m}.cx").read_text(), re.M))
                       for m in modules}
            found, frontier = set(), {module}
            while frontier:
                frontier = {m for m in modules if imports[m] & frontier} - found
                found |= frontier
            return found

        def surface_rebuilds(module):
            # D-P2.20 model: the edited module and its direct importers rebuild. A surface change
            # would also travel through an importer whose interface names the module (a `unitK::`
            # type in a `pub` line, a `pub import`), but this generator never writes one: every
            # pub signature uses u64 and its own Record / Cell, so the edited module's surface
            # stops at its direct importers. Sources only, so a compiler bug cannot move the
            # expectation.
            texts = {m: (app / "src" / f"{m}.cx").read_text() for m in modules}
            imports = {m: set(re.findall(r"^import (\w+);", texts[m], re.M)) for m in modules}
            self.assertFalse(any(re.search(r"^\s*pub\b.*\bunit\d+::|^pub import", texts[m], re.M)
                                 for m in modules), "generator now names other units: model the growth")
            return {module} | {m for m in modules if module in imports[m]}

        built, _ = build()
        self.assertEqual(len(built), 21)
        base = image()
        built, data = build()
        self.assertEqual(built, set())
        self.assertTrue(data["cache_hit"])
        for op in ("body", "public", "layout"):
            with self.subTest(op=op):
                target = generate(project, "--size", "10k", "--seed", "1", edit=op)["edit_target"]["module"]
                try:
                    built, _ = build()
                    self.assertEqual(image(), clean_image(), f"{op}: incremental image differs from a clean build")
                    if op == "body":
                        self.assertEqual(built, {target})
                    else:
                        expected = surface_rebuilds(target)
                        self.assertGreater(len(expected), 1)
                        self.assertEqual(built, expected)
                        # The early cutoff bites here: some transitive importer is reused.
                        self.assertLess(expected, {target} | importers_of(target))
                finally:
                    # Revert even after a failed check, so later ops start from the base tree.
                    generate(project, "--size", "10k", "--seed", "1")
                # Revert: every object is still in the store (D60 keeps the earlier entries).
                built, data = build()
                self.assertEqual(built, set())
                self.assertEqual(image(), base)
        # Executable deleted: every object reused, one link.
        exe.unlink()
        built, data = build()
        self.assertEqual(built, set())
        self.assertFalse(data["cache_hit"])
        self.assertEqual(data["counters"]["processes_spawned"], 1)
        self.assertEqual(image(), base)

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

    def test_vortex_shape(self):
        # P2 a1: the full Vortex tree (1500 modules / 12 packages) is pinned and in its line bands;
        # the classic tree's bytes stay as pinned above (test_same_seed_same_bytes).
        files, info = gen_vortex.generate(1)
        self.assertEqual(gen_project.tree_digest(files), VORTEX_SEED1_DIGEST,
                         "vortex bytes changed: bump gen_vortex.VORTEX_FORMAT and re-pin VORTEX_SEED1_DIGEST")
        self.assertEqual((info["format_version"], info["vortex_format"], info["size"]),
                         (gen_project.FORMAT_VERSION, gen_vortex.VORTEX_FORMAT, "vortex"))
        shape, crux = info["shape"], info["crux"]
        self.assertEqual((shape["modules"], shape["packages"]), (1500, 12))
        self.assertTrue(380_000 <= crux["main_lines"] <= 430_000, crux)
        self.assertTrue(330_000 <= crux["test_lines"] <= 370_000, crux)
        self.assertEqual(info["functions_reached"], shape["functions"])
        self.assertEqual(sorted({p.split("/")[0] for p in files if "/" in p}), ["cpp", "crux"])
        # Bounded generics at 3-6 type args, cross-module instances, every module tested.
        text = b"".join(d for p, d in files.items() if p.endswith(".cx")).decode()
        arities = {len(m.group(1).split(", ")) for m in re.finditer(r"pub fn mix\d+<([^>]*)>", text)}
        self.assertEqual(arities, {3, 4, 5, 6})
        self.assertGreater(len(re.findall(r"total = total \+ unit\d+::mix\d+\(", text)), 1000)
        self.assertEqual(len(re.findall(r'(?m)^test "', text)), info["tests"])
        self.assertGreater(info["app_tests"], 3000)  # past the old one-argv `crux test` limit

    def test_vortex_builds_tests_and_edits(self):
        # Small vortex tree: Crux + C++ twins build, the app exits = evaluator and both test
        # binaries pass, base and after each edit op; `test` touches one .cx + one _test.cpp.
        shape = ("--shape", "vortex", "--seed", "1", "--modules", "24", "--packages", "3")
        project = fresh("vortex")
        generate(project, *shape)
        base_files = generated(project)
        self.assert_formatted(project)
        base = self.build_vortex(project, "none")
        for op in ("body", "public", "test"):
            with self.subTest(op=op):
                reported = generate(project, *shape, "--salt", "3", edit=op)
                changed = {p for p, d in generated(project).items() if p != "project.json" and d != base_files[p]}
                target = reported["edit_target"]
                if op == "test":
                    module = target["module"]
                    self.assertEqual(changed, {f"crux/app/src/{module}.cx", f"cpp/pkg2/{module}_test.cpp"})
                    self.assertEqual(reported["expected_total"], base["expected_total"])
                else:
                    self.assertNotEqual(reported["expected_total"], base["expected_total"])
                self.assert_formatted(project)
                self.build_vortex(project, op)
                generate(project, *shape)  # restore
                self.assertEqual(generated(project), base_files)
        for argv in (("--shape", "vortex", "--generics"), ("--size", "10k", "--edit", "test")):
            run = subprocess.run([sys.executable, "-I", str(GENERATOR), "--out", str(WORK / "refused"), *argv],
                                 capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 2, run.stdout + run.stderr)

    def build_vortex(self, project, label):
        info = json.loads((project / "project.json").read_text())
        tools = [t for t in AVAILABLE if t.twin in bench.VORTEX_TOOLS]
        exits = {}
        for tests in (False, True):
            for tool in tools:
                tool.tests = tests
                tool.setup(project, WORK / "build" / f"{project.name}-{tool.name}-{tests}", "O0")
                run = subprocess.run(tool.command(), cwd=tool.cwd(), env=tool.env(), capture_output=True,
                                     text=True, timeout=600)
                self.assertEqual(run.returncode, 0, f"{label} {tool.name} tests={tests}:\n{run.stdout}{run.stderr}")
                exits[tool.name, tests] = subprocess.run([str(tool.exe())], capture_output=True,
                                                         timeout=60).returncode
                tool.tests = False
        self.assertEqual(exits, {(t.name, tests): 0 if tests else info["expected_exit"]
                                 for t in tools for tests in (False, True)}, label)
        return info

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
        for twin in ("c", "cpp", "rust", "go", "c3"):
            packages = {path.split("/")[1] for path in reported["changed"] if path.startswith(twin + "/")}
            self.assertGreater(len(packages), 1, (twin, reported["changed"]))
        self.assert_formatted(project)
        self.build_and_run(project, "multi-public")


if __name__ == "__main__":
    unittest.main()
