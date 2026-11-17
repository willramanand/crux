"""Build-time benchmark: Crux vs reference twins (fast-builds P1 step 2).

Builds the scripts/gen_project.py project and its twins (C, C++, Rust, Go, C3) per scenario x size
x opt level, interleaved in a seeded random order per sample, optionally paired against a
baseline `crux` (A/B). Wall ms per build (Python perf_counter around the whole build command).

Scenarios (docs/architecture/fast-builds.md "Budgets"):
  noop       nothing changed since the last build
  link-only  every object cached, the executable deleted
  one-body   gen_project `--edit body --salt N` (private fn body, mid-DAG module)
  public     gen_project `--edit public --salt N` (signature of a module imported by ~5%)
  cold       all build state of the tool deleted (Go: GOCACHE reset to a std-only cache, see below)
Edit samples use salt = sample + 1, so content-keyed caches (Crux, Go) can never hit an earlier
sample; after each edit sample the base is restored and rebuilt (untimed). A tool whose edit
build shows no rebuild evidence (`rebuilt` == 0) gets status "cache-hit" (a failed sample).
Every timed build runs the produced executable and compares its exit with the generator's
evaluator (`expected_exit` of the current edit + salt); a mismatch fails the sample.
Each (size, opt) block starts with one untimed warm-up build per tool (first-run effects, e.g.
c3c's 4 s first start; it also establishes the built state noop / link-only / edits need).

Tool settings (debug info off everywhere; O0 / O2 per twin):
  crux       `crux build --offline [--release]` (cruxc -O0 / -O2; cache root <project>/.crux)
  c, cpp     generated build.ninja (outside the tree): one object per module, `-MD` depfiles,
             link through the clang driver with lld (as cruxc links); -O0 / -O2, no -g;
             C: -std=c11, C++: -std=c++20 (clang++ next to --clang)
  rust       cargo workspace profiles from the generator: dev = opt-level 0, debug 0,
             incremental; release = opt-level 2, debug 0; `cargo build --offline [--release]`,
             CARGO_TARGET_DIR outside the tree
  go         `go build -v -ldflags=-w` (no DWARF), O0 adds `-gcflags=all=-N -l`; GOTOOLCHAIN=local,
             GOPROXY=off, GOWORK=off, CGO_ENABLED=0. GOCACHE per (size, opt); cold copies a
             std-only cache built untimed with the same flags (Go has no precompiled std; Crux,
             C, Rust do not rebuild their standard libraries either)
  c3         `c3c build app -O0|-O2 -g0` (c3c -O2 = "unsafe, high optimization"; -O1 would be
             "safe, high"); c3c has no incremental cache, so every scenario is a full build
Missing toolchain -> status "unavailable" (with the reason); the twin still exists on disk.

Output JSON (schema "crux-build-benchmark/1"), default
benchmarks/performance/<UTC date>/<os>-builds-<label>.json:
  schema_version, label, invocation, started_utc, finished_utc, harness_sha256
  host: {os, platform, machine, cpu_model, logical_cpus, memory_bytes, python, wsl}
  load: [{when, size, opt, cpu_percent | loadavg, busy_processes}]
  settings: {seed, sizes, opts, scenarios, samples, samples_1m, order_seed, timeout_s}
  generator: {format_version, <size>: {lines, bytes, modules, packages, functions, expected_exit}}
  tools: {<name>: {status, reason, version, command_template, paths, sha256 (crux)}}
  results: [{size, opt, scenario, tool, status, samples_ms, median_ms, min_ms, max_ms,
             rebuilt (per sample; crux: cache entries whose module.o was rewritten, ninja: compile steps, cargo: crates
             compiled, go: packages built, c3: null = always full), salts, exits, errors}]
  ab: [{size, opt, scenario, a, b, pairs, ratio_median (median of per-sample a/b), a_median_ms,
        b_median_ms}]
  status: ok | failed | timeout | cache-hit | unavailable | skipped (tool failed earlier in the
  block, so its build state is unknown)

Usage (Windows: run from a VS x64 environment or pass --include / --lib for clang):
  python -I scripts/benchmark_builds.py --crux PATH/crux.exe [--baseline-crux PATH/crux.exe]
      --work DIR [--sizes 10k,100k] [--opts O0,O2] [--samples 5] [--samples-1m 1] [--check]
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import gen_project  # noqa: E402

SCHEMA = "crux-build-benchmark/1"
EXE = ".exe" if os.name == "nt" else ""
SCENARIOS = ("noop", "link-only", "one-body", "public", "cold")
EDIT_OPS = {"one-body": "body", "public": "public"}
TOOLS = ("crux", "c", "cpp", "rust", "go", "c3")
HEAVY = {"clang", "clang++", "clang-cl", "cl", "link", "lld-link", "ld.lld", "lld", "ld", "cruxc", "crux", "rustc",
         "cargo", "go", "compile", "c3c", "ninja", "msbuild", "cmake", "cc1", "cc1plus", "make", "gcc", "g++"}


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def first_line(command):
    try:
        run = subprocess.run(command, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as error:
        return f"unknown ({error})"
    text = (run.stdout or run.stderr).strip()
    return text.splitlines()[0] if text else "unknown"


def remove(path):
    path = Path(path)
    if path.is_dir():
        shutil.rmtree(path)
    elif path.exists():
        path.unlink()


def ninja_path(path):
    """Escapes a path for a build.ninja file (`$` before space, colon and dollar)."""
    return re.sub(r"([ :$])", r"$\1", Path(path).as_posix())


def write_files(directory, files, prefix):
    """Writes the twin subtree `prefix/` + project.json; only differing bytes (mtimes matter)."""
    written = 0
    for path, data in files.items():
        if path != "project.json" and not path.startswith(prefix + "/"):
            continue
        target = directory / path
        if target.exists() and target.read_bytes() == data:
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        written += 1
    return written


# ---------------------------------------------------------------------------------------------
# Tools. Each knows its twin directory, build command, executable and cold-state layout.


class Tool:
    twin = None

    def __init__(self, name):
        self.name = name
        self.status, self.reason, self.version = "ok", None, None

    def unavailable(self, reason):
        self.status, self.reason = "unavailable", reason
        return self

    def setup(self, project, build, opt):
        """Per (size, opt): remember dirs; may write build files. `project` holds the twin."""
        self.project, self.build_dir, self.opt = project, build, opt

    def command(self):
        raise NotImplementedError

    def env(self):
        return None

    def cwd(self):
        return self.project

    def exe(self):
        raise NotImplementedError

    def clean(self):
        raise NotImplementedError

    def before(self):
        return None

    def rebuilt(self, marker, run):
        return None

    def describe(self):
        return {"status": self.status, "reason": self.reason, "version": self.version}


class Crux(Tool):
    twin = "crux"

    def __init__(self, name, crux):
        super().__init__(name)
        self.crux = Path(crux).resolve()
        self.cruxc = self.crux.with_name("cruxc" + EXE)
        if not self.crux.is_file() or not self.cruxc.is_file():
            self.unavailable(f"missing {self.crux} or its sibling cruxc")
            return
        self.version = first_line([str(self.crux), "--version"])

    def app(self):
        return self.project / "crux" / "app"

    def command(self):
        command = [str(self.crux), "build", "--manifest-path", str(self.app() / "crux.toml"), "--offline"]
        return command + (["--release"] if self.opt == "O2" else [])

    def exe(self):
        return self.app() / ".crux" / "build" / ("release" if self.opt == "O2" else "dev") / ("app" + EXE)

    def clean(self):
        remove(self.app() / ".crux")

    def entries(self):
        """Cache entry -> module.o mtime (entries are keyed per build output, so a recompile rewrites
        an existing entry's object rather than adding a directory)."""
        cache = self.app() / ".crux" / "compiler" / "cache"
        found = {}
        for entry in cache.iterdir() if cache.is_dir() else ():
            obj = entry / "module.o"
            found[entry.name] = obj.stat().st_mtime_ns if obj.exists() else None
        return found

    def before(self):
        return self.entries()

    def rebuilt(self, marker, run):
        return sum(1 for name, stamp in self.entries().items() if marker.get(name) != stamp)

    def describe(self):
        info = super().describe()
        if self.status != "unavailable":
            info |= {"paths": {"crux": str(self.crux), "cruxc": str(self.cruxc)},
                     "sha256": {"crux": sha256(self.crux), "cruxc": sha256(self.cruxc)}}
        info["command_template"] = "crux build --manifest-path crux/app/crux.toml --offline [--release]"
        return info


class Ninja(Tool):
    """C / C++: per-module objects + depfiles through ninja, linked by the clang driver + lld."""

    def __init__(self, name, compiler, ninja, std, include, lib):
        super().__init__(name)
        self.twin = name
        self.compiler, self.ninja, self.std = compiler, ninja, std
        self.include, self.lib = include, lib
        if not compiler or not Path(compiler).is_file():
            self.unavailable(f"compiler not found ({compiler})")
        elif not ninja:
            self.unavailable("ninja not found (--ninja)")
        else:
            self.version = f"{first_line([compiler, '--version'])}; ninja {first_line([ninja, '--version'])}"

    def flags(self):
        return f"-{self.opt} -std={self.std} -w"

    def ldflags(self):
        return "-fuse-ld=lld"

    def setup(self, project, build, opt):
        super().setup(project, build, opt)
        twin = project / self.twin
        sources = [twin / line for line in (twin / "sources.rsp").read_text().split()]
        build.mkdir(parents=True, exist_ok=True)
        objects = []
        lines = ["ninja_required_version = 1.5", f"cc = {self.compiler}", f"cflags = {self.flags()}",
                 f"ldflags = {self.ldflags()}", "",
                 "rule cc", '  command = "$cc" -MD -MF $out.d $cflags -c $in -o $out', "  depfile = $out.d",
                 "  deps = gcc", "  description = CC $out", "",
                 "rule link", '  command = "$cc" $ldflags @$out.rsp -o $out', "  rspfile = $out.rsp",
                 "  rspfile_content = $in", "  description = LINK $out", ""]
        for source in sources:
            relative = source.relative_to(twin).with_suffix(".o").as_posix()
            objects.append(f"obj/{relative}")
            lines.append(f"build obj/{ninja_path(relative)}: cc {ninja_path(source)}")
        lines += ["", f"build app{EXE}: link {' '.join(ninja_path(o) for o in objects)}", f"default app{EXE}", ""]
        (build / "build.ninja").write_text("\n".join(lines))

    def env(self):
        env = dict(os.environ)
        if self.include is not None:
            env["INCLUDE"] = self.include
        if self.lib is not None:
            env["LIB"] = self.lib
        return env

    def cwd(self):
        return self.build_dir

    def command(self):
        return [self.ninja]

    def exe(self):
        return self.build_dir / ("app" + EXE)

    def clean(self):
        for path in self.build_dir.iterdir():
            if path.name != "build.ninja":
                remove(path)

    def rebuilt(self, marker, run):
        return sum(1 for line in run.stdout.splitlines() if re.match(r"\[\d+/\d+\] CC ", line))

    def describe(self):
        info = super().describe()
        info["command_template"] = (f"ninja: {Path(self.compiler or '?').name} -MD -O0|-O2 -std={self.std} -w -c; "
                                    f"link {Path(self.compiler or '?').name} {self.ldflags()}")
        info["paths"] = {"compiler": self.compiler, "ninja": self.ninja}
        return info


class Cargo(Tool):
    twin = "rust"

    def __init__(self, name, cargo):
        super().__init__(name)
        self.cargo = cargo
        if not cargo:
            self.unavailable("cargo not found (--cargo)")
            return
        rustc = Path(cargo).with_name("rustc" + EXE)
        self.version = f"{first_line([cargo, '--version'])}; {first_line([str(rustc), '--version'])}"

    def command(self):
        command = [self.cargo, "build", "--offline", "--manifest-path", str(self.project / "rust" / "Cargo.toml")]
        return command + (["--release"] if self.opt == "O2" else [])

    def env(self):
        return dict(os.environ, CARGO_TARGET_DIR=str(self.build_dir), CARGO_TERM_COLOR="never")

    def exe(self):
        return self.build_dir / ("release" if self.opt == "O2" else "debug") / ("app" + EXE)

    def clean(self):
        remove(self.build_dir)

    def rebuilt(self, marker, run):
        return sum(1 for line in run.stderr.splitlines() if line.strip().startswith("Compiling "))

    def describe(self):
        info = super().describe()
        info["command_template"] = ("cargo build --offline [--release] (dev: opt-level 0, debug 0, incremental; "
                                    "release: opt-level 2, debug 0)")
        info["paths"] = {"cargo": self.cargo}
        return info


class Go(Tool):
    twin = "go"

    def __init__(self, name, go, work):
        super().__init__(name)
        self.go, self.work = go, work
        if not go:
            self.unavailable("go not found (--go)")
            return
        self.version = first_line([go, "version"])

    def flags(self):
        return (["-gcflags=all=-N -l"] if self.opt == "O0" else []) + ["-ldflags=-w"]

    def base_env(self, cache):
        return dict(os.environ, GOCACHE=str(cache), GOTOOLCHAIN="local", GOPROXY="off", GOWORK="off",
                    GOFLAGS="", CGO_ENABLED="0")

    def std_cache(self):
        """A GOCACHE holding only the standard library built with this opt's flags (untimed)."""
        template = self.work / f"go-std-{self.opt}"
        if not (template / "done").exists():
            remove(template)
            source = self.work / "go-std-src"
            source.mkdir(parents=True, exist_ok=True)
            (source / "go.mod").write_text("module stdwarm\n\ngo 1.22\n")
            (source / "main.go").write_text('package main\n\nimport "os"\n\nfunc main() {\n\tos.Exit(0)\n}\n')
            run = subprocess.run([self.go, "build", *self.flags(), "-o", str(self.work / ("stdwarm" + EXE)), "."],
                                 cwd=source, env=self.base_env(template / "cache"), capture_output=True, text=True)
            if run.returncode:
                raise RuntimeError("go std warm-up failed: " + run.stdout + run.stderr)
            (template / "done").write_text("")
        return template / "cache"

    def cache(self):
        return self.build_dir / "cache"

    def setup(self, project, build, opt):
        super().setup(project, build, opt)
        if not self.cache().exists():
            self.clean()

    def command(self):
        return [self.go, "build", "-v", *self.flags(), "-o", str(self.exe()), "./app"]

    def env(self):
        return self.base_env(self.cache())

    def cwd(self):
        return self.project / "go"

    def exe(self):
        return self.build_dir / ("app" + EXE)

    def clean(self):
        remove(self.build_dir)
        shutil.copytree(self.std_cache(), self.cache())

    def rebuilt(self, marker, run):
        return sum(1 for line in run.stderr.splitlines() if line.startswith(gen_project.GO_MODULE + "/"))

    def describe(self):
        info = super().describe()
        info["command_template"] = "go build -v [-gcflags=all=-N -l] -ldflags=-w -o EXE ./app"
        info["paths"] = {"go": self.go}
        return info


class C3(Tool):
    twin = "c3"

    def __init__(self, name, c3c):
        super().__init__(name)
        self.c3c = c3c
        if not c3c:
            self.unavailable("c3c not found (--c3c)")
            return
        self.version = first_line([c3c, "--version"])

    def command(self):
        self.build_dir.mkdir(parents=True, exist_ok=True)  # c3c creates one directory level only
        return [self.c3c, "build", "app", "--path", str(self.project / "c3"), f"-{self.opt}", "-g0",
                "--build-dir", str(self.build_dir / "build"), "--output-dir", str(self.build_dir / "out")]

    def exe(self):
        return self.build_dir / "out" / ("app" + EXE)

    def clean(self):
        remove(self.build_dir)

    def describe(self):
        info = super().describe()
        info["command_template"] = "c3c build app -O0|-O2 -g0 (no incremental cache: every build is full)"
        info["paths"] = {"c3c": self.c3c}
        return info


# ---------------------------------------------------------------------------------------------
# Host.


def powershell(script):
    try:
        run = subprocess.run(["powershell", "-NoProfile", "-Command", script], capture_output=True, text=True,
                             timeout=120)
        return run.stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return ""


def host_info():
    info = {"os": platform.system().lower(), "platform": platform.platform(), "machine": platform.machine(),
            "logical_cpus": os.cpu_count(), "python": platform.python_version(), "wsl": False,
            "cpu_model": platform.processor(), "memory_bytes": None}
    if os.name == "nt":
        info["cpu_model"] = powershell("(Get-CimInstance Win32_Processor | Select-Object -First 1).Name") or None
        memory = powershell("(Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory")
        info["memory_bytes"] = int(memory) if memory.isdigit() else None
    else:
        try:
            cpuinfo = Path("/proc/cpuinfo").read_text()
            match = re.search(r"^model name\s*:\s*(.+)$", cpuinfo, re.M)
            info["cpu_model"] = match.group(1) if match else None
            match = re.search(r"^MemTotal:\s*(\d+) kB", Path("/proc/meminfo").read_text(), re.M)
            info["memory_bytes"] = int(match.group(1)) * 1024 if match else None
            info["wsl"] = "microsoft" in Path("/proc/version").read_text().lower()
        except OSError:
            pass
    return info


def host_load():
    """CPU load + other heavy build processes running now (our own builds are never concurrent)."""
    load = {"busy_processes": {}}
    if os.name == "nt":
        cpu = powershell("(Get-CimInstance Win32_Processor | Measure-Object -Property LoadPercentage "
                         "-Average).Average")
        try:
            load["cpu_percent"] = float(cpu)
        except ValueError:
            load["cpu_percent"] = None
        names = powershell("Get-Process | ForEach-Object { $_.ProcessName }").splitlines()
    else:
        load["loadavg"] = list(os.getloadavg())
        try:
            run = subprocess.run(["ps", "-eo", "comm="], capture_output=True, text=True, timeout=60)
            names = run.stdout.splitlines()
        except (OSError, subprocess.TimeoutExpired):
            names = []
    for name in names:
        name = name.strip().lower()
        if name in HEAVY:
            load["busy_processes"][name] = load["busy_processes"].get(name, 0) + 1
    return load


def busy(load, threshold):
    if threshold is None:
        return False
    if "cpu_percent" in load and load["cpu_percent"] is not None:
        return load["cpu_percent"] > threshold
    if "loadavg" in load:
        return 100.0 * load["loadavg"][0] / (os.cpu_count() or 1) > threshold
    return False


# ---------------------------------------------------------------------------------------------
# Runner.


class Failure(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status


class Bench:
    def __init__(self, args, tools):
        self.args, self.tools = args, tools
        self.log_dir = args.work / "logs"
        self.log_dir.mkdir(parents=True, exist_ok=True)
        self.logs = 0

    def run(self, tool, label):
        """One build of `tool`; returns (ms, completed process, rebuilt)."""
        marker = tool.before()
        start = time.perf_counter()
        try:
            run = subprocess.run(tool.command(), cwd=tool.cwd(), env=tool.env(), capture_output=True, text=True,
                                 timeout=self.args.timeout)
        except subprocess.TimeoutExpired as error:
            raise Failure("timeout", f"{label}: build exceeded {self.args.timeout} s") from error
        elapsed = (time.perf_counter() - start) * 1000.0
        if run.returncode:
            self.logs += 1
            log = self.log_dir / f"{self.logs:04d}-{tool.name}.log"
            log.write_text(f"{tool.command()}\n--- stdout\n{run.stdout}\n--- stderr\n{run.stderr}\n")
            tail = "\n".join((run.stdout + run.stderr).strip().splitlines()[-20:])
            raise Failure("failed", f"{label}: exit {run.returncode} (log {log}):\n{tail}")
        return elapsed, run, tool.rebuilt(marker, run)

    def verify(self, tool, expected, label):
        exe = tool.exe()
        if not exe.is_file():
            raise Failure("failed", f"{label}: no executable at {exe}")
        try:
            code = subprocess.run([str(exe)], capture_output=True, timeout=self.args.timeout).returncode
        except subprocess.TimeoutExpired as error:
            raise Failure("timeout", f"{label}: executable exceeded {self.args.timeout} s") from error
        if code != expected:
            raise Failure("failed", f"{label}: exit {code}, evaluator expects {expected}")
        return code


def median(values):
    return statistics.median(values) if values else None


def run_block(bench, size, opt, base, base_info, dirs, rng, results, samples):
    """All scenarios for one (size, opt); tools interleaved in a fresh random order per sample."""
    args = bench.args
    live = [t for t in bench.tools if t.status != "unavailable"]
    failed = {}  # tool name -> reason; its build state is unknown for the rest of the block
    for tool in live:
        tool.setup(dirs[tool.name], args.work / size / "build" / f"{tool.name}-{opt}", opt)
        try:
            bench.run(tool, f"{tool.name} {size} {opt} warm-up")
            bench.verify(tool, base_info["expected_exit"], f"{tool.name} {size} {opt} warm-up")
        except Failure as error:
            failed[tool.name] = str(error)
    edits = {}
    for scenario in [s for s in SCENARIOS if s in args.scenarios]:
        records = {t.name: {"size": size, "opt": opt, "scenario": scenario, "tool": t.name, "status": "ok",
                            "samples_ms": [], "rebuilt": [], "salts": [], "exits": [], "errors": []}
                   for t in live}
        for sample in range(samples):
            salt = sample + 1
            expected = base_info["expected_exit"]
            changed = {}
            if scenario in EDIT_OPS:
                key = (scenario, salt)
                if key not in edits:
                    files, info = gen_project.generate(args.seed, size, edit=EDIT_OPS[scenario], salt=salt)
                    edits[key] = ({p: d for p, d in files.items() if base.get(p) != d}, info["expected_exit"])
                changed, expected = edits[key]
                for tool in live:
                    write_files(dirs[tool.name], changed, tool.twin)
            order = list(live)
            rng.shuffle(order)
            for tool in order:
                record = records[tool.name]
                if tool.name in failed:
                    continue
                label = f"{tool.name} {size} {opt} {scenario} #{sample}"
                try:
                    if scenario == "cold":
                        tool.clean()
                    elif scenario == "link-only":
                        remove(tool.exe())
                    ms, run, rebuilt = bench.run(tool, label)
                    record["exits"].append(bench.verify(tool, expected, label))
                    record["samples_ms"].append(round(ms, 3))
                    record["rebuilt"].append(rebuilt)
                    record["salts"].append(salt if scenario in EDIT_OPS else None)
                    if scenario in EDIT_OPS and rebuilt == 0:
                        raise Failure("cache-hit", f"{label}: edit build rebuilt nothing (stale cache hit)")
                except Failure as error:
                    record["status"] = error.status
                    record["errors"].append(str(error))
                    failed[tool.name] = str(error)
                    print(f"  ! {error}", flush=True)
            if changed:  # restore the base, rebuild untimed (keeps the next sample's starting state)
                restore = {p: base[p] for p in changed if p in base}
                for tool in live:
                    write_files(dirs[tool.name], restore, tool.twin)
                for tool in live:
                    if tool.name in failed:
                        continue
                    try:
                        bench.run(tool, f"{tool.name} {size} {opt} restore")
                        bench.verify(tool, base_info["expected_exit"], f"{tool.name} {size} {opt} restore")
                    except Failure as error:
                        failed[tool.name] = str(error)
                        records[tool.name]["status"] = error.status
                        records[tool.name]["errors"].append(str(error))
        for tool in live:
            record = records[tool.name]
            if record["status"] == "ok" and tool.name in failed and not record["samples_ms"]:
                record["status"] = "skipped"
                record["errors"].append(f"earlier failure in this block: {failed[tool.name]}")
            values = record["samples_ms"]
            record |= {"median_ms": median(values), "min_ms": min(values) if values else None,
                       "max_ms": max(values) if values else None}
            results.append(record)
            shown = f"{record['median_ms']:.0f} ms" if record["median_ms"] is not None else record["status"]
            print(f"  {size} {opt} {scenario:9} {tool.name:14} {shown}  rebuilt={record['rebuilt']}", flush=True)
    for tool in bench.tools:
        if tool.status == "unavailable":
            for scenario in [s for s in SCENARIOS if s in args.scenarios]:
                results.append({"size": size, "opt": opt, "scenario": scenario, "tool": tool.name,
                                "status": "unavailable", "samples_ms": [], "median_ms": None,
                                "errors": [tool.reason]})


def pair_ratios(results, a, b):
    rows = []
    index = {(r["size"], r["opt"], r["scenario"], r["tool"]): r for r in results}
    for (size, opt, scenario, tool), record in index.items():
        if tool != a:
            continue
        other = index.get((size, opt, scenario, b))
        if not other or record["status"] != "ok" or other["status"] != "ok":
            continue
        pairs = list(zip(record["samples_ms"], other["samples_ms"]))
        rows.append({"size": size, "opt": opt, "scenario": scenario, "a": a, "b": b, "pairs": len(pairs),
                     "ratio_median": round(median([x / y for x, y in pairs]), 4) if pairs else None,
                     "a_median_ms": record["median_ms"], "b_median_ms": other["median_ms"]})
    return rows


def find_ninja(explicit):
    if explicit:
        return explicit
    found = shutil.which("ninja")
    if found or os.name != "nt":
        return found
    for base in (os.environ.get("ProgramFiles", r"C:\Program Files"), os.environ.get("ProgramFiles(x86)", "")):
        hits = sorted(Path(base, "Microsoft Visual Studio").glob(
            "*/*/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe")) if base else []
        if hits:
            return str(hits[-1])
    return None


def find_clang(explicit):
    if explicit:
        return explicit
    for candidate in (shutil.which("clang"), r"C:\Program Files\LLVM\bin\clang.exe", "/usr/bin/clang-23"):
        if candidate and Path(candidate).is_file():
            return candidate
    return None


def cxx_for(clang):
    """clang++ next to clang (clang.exe -> clang++.exe, clang-23 -> clang++-23)."""
    if not clang:
        return None
    path = Path(clang)
    return str(path.with_name(path.name.replace("clang", "clang++", 1)))


def paths_arg(text):
    """'|'-separated paths -> an INCLUDE / LIB value; empty or absent keeps the environment's."""
    return None if not text else os.pathsep.join(p for p in re.split(r"[|;]" if os.name == "nt" else r"[|:]",
                                                                           text) if p)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", type=Path, required=True, help="crux executable (cruxc beside it)")
    parser.add_argument("--baseline-crux", type=Path, help="A/B: baseline crux (cruxc beside it)")
    parser.add_argument("--work", type=Path, required=True, help="scratch directory (projects, build dirs)")
    parser.add_argument("--out", type=Path, help="result JSON (default benchmarks/performance/<date>/...)")
    parser.add_argument("--label", default="baseline")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--sizes", default="10k,100k")
    parser.add_argument("--opts", default="O0,O2")
    parser.add_argument("--scenarios", default=",".join(SCENARIOS))
    parser.add_argument("--tools", default=",".join(TOOLS))
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--samples-1m", type=int, default=1, help="samples at 1M (default 1)")
    parser.add_argument("--order-seed", type=int, default=1729)
    parser.add_argument("--timeout", type=float, help="seconds per build / run (default: none)")
    parser.add_argument("--clang", help="clang for the C twin (clang++ beside it for C++)")
    parser.add_argument("--ninja")
    parser.add_argument("--cargo", default=shutil.which("cargo"))
    parser.add_argument("--go", default=shutil.which("go"))
    parser.add_argument("--c3c", default=shutil.which("c3c"))
    parser.add_argument("--include", help="INCLUDE for clang (Windows SDK), '|'-separated")
    parser.add_argument("--lib", help="LIB for clang (Windows SDK), '|'-separated")
    parser.add_argument("--wait-idle", type=float, metavar="PCT",
                        help="before each block wait until CPU load <= PCT %% (Windows) / loadavg per core")
    parser.add_argument("--check", action="store_true",
                        help="exit 1 unless every result of an available tool has status ok")
    parser.add_argument("--keep-work", action="store_true", help="keep generated projects and build dirs")
    args = parser.parse_args(argv)
    args.sizes = args.sizes.split(",")
    args.opts = args.opts.split(",")
    args.scenarios = args.scenarios.split(",")
    selected = args.tools.split(",")
    for value, allowed, name in ((args.sizes, gen_project.SIZES, "size"), (args.opts, ("O0", "O2"), "opt"),
                                 (args.scenarios, SCENARIOS, "scenario"), (selected, TOOLS, "tool")):
        bad = [v for v in value if v not in allowed]
        if bad:
            parser.error(f"unknown {name}: {', '.join(bad)}")
    if args.samples < 1 or args.samples_1m < 1:
        parser.error("samples must be >= 1")
    sys.setrecursionlimit(10_000)
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    started = datetime.datetime.now(datetime.timezone.utc)

    clang = find_clang(args.clang)
    ninja = find_ninja(args.ninja)
    include, lib = paths_arg(args.include), paths_arg(args.lib)
    makers = {
        "crux": lambda: [Crux("crux", args.crux)] + ([Crux("crux-baseline", args.baseline_crux)]
                                                       if args.baseline_crux else []),
        "c": lambda: [Ninja("c", clang, ninja, "c11", include, lib)],
        "cpp": lambda: [Ninja("cpp", cxx_for(clang), ninja, "c++20", include, lib)],
        "rust": lambda: [Cargo("rust", args.cargo)],
        "go": lambda: [Go("go", args.go, args.work)],
        "c3": lambda: [C3("c3", args.c3c)],
    }
    tools = [tool for name in TOOLS if name in selected for tool in makers[name]()]
    for tool in tools:
        print(f"{tool.name}: {tool.status} {tool.version or tool.reason}", flush=True)

    host = host_info()
    loads, results, generator = [], [], {"format_version": gen_project.FORMAT_VERSION}
    bench = Bench(args, tools)
    rng = random.Random(args.order_seed)
    for size in args.sizes:
        print(f"generating {size}", flush=True)
        base, info = gen_project.generate(args.seed, size)
        generator[size] = {"lines": info["crux"]["lines"], "bytes": info["crux"]["bytes"],
                           "modules": info["shape"]["modules"], "packages": info["shape"]["packages"],
                           "functions": info["shape"]["functions"], "expected_exit": info["expected_exit"]}
        dirs = {}
        for tool in tools:
            dirs[tool.name] = args.work / size / tool.name
            if tool.status != "unavailable":
                write_files(dirs[tool.name], base, tool.twin)
        samples = args.samples_1m if size == "1M" else args.samples
        for opt in args.opts:
            load = host_load()
            if args.wait_idle is not None:
                while busy(load, args.wait_idle):
                    print(f"host busy {load}; waiting", flush=True)
                    time.sleep(15)
                    load = host_load()
            loads.append({"when": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                          "size": size, "opt": opt} | load)
            print(f"block {size} {opt} ({samples} samples) load {load}", flush=True)
            run_block(bench, size, opt, base, info, dirs, rng, results, samples)
        del base
        if not args.keep_work:
            remove(args.work / size)
    loads.append({"when": "end"} | host_load())

    ab = pair_ratios(results, "crux", "crux-baseline") if args.baseline_crux else []
    document = {
        "schema_version": SCHEMA, "label": args.label, "invocation": sys.argv,
        "started_utc": started.isoformat(timespec="seconds"),
        "finished_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "harness_sha256": sha256(Path(__file__)), "host": host, "load": loads,
        "settings": {"seed": args.seed, "sizes": args.sizes, "opts": args.opts, "scenarios": args.scenarios,
                     "samples": args.samples, "samples_1m": args.samples_1m, "order_seed": args.order_seed,
                     "timeout_s": args.timeout},
        "generator": generator, "tools": {t.name: t.describe() for t in tools}, "results": results, "ab": ab,
    }
    out = args.out or (ROOT / "benchmarks" / "performance" / started.strftime("%Y-%m-%d") /
                       f"{host['os']}-builds-{args.label}.json")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(document, indent=1) + "\n")
    print(f"wrote {out}")
    for row in ab:
        print(f"A/B {row['size']} {row['opt']} {row['scenario']}: ratio {row['ratio_median']}")
    if not args.keep_work:
        for path in args.work.glob("go-std*"):
            remove(path)
    if args.check:
        bad = [r for r in results if r["status"] not in ("ok", "unavailable")]
        for record in bad:
            print(f"FAIL {record['size']} {record['opt']} {record['scenario']} {record['tool']}: "
                  f"{record['status']} {record['errors']}")
        return 1 if bad else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
