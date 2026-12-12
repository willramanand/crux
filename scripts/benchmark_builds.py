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
  test-body  vortex only: gen_project `--edit test --salt N` (one root-package test block)
Vortex (fast-builds-p2.md a1): `--shape vortex` builds scripts/gen_vortex.py's project (size label
"vortex", twins crux + cpp only); `--command test` times `crux test` (C++: the `app_tests` target from
cpp/tests.rsp) and expects exit 0 from the test binary. Default scenarios: the classic five, plus
test-body for vortex. One debug-full row = `--crux-arg=--debug=full --scenarios one-body --update`.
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
             C: -std=c11, C++: -std=c++20 (clang++ next to --clang); `ninja -j N`, N = --jobs
             (default: this process's CPUs, crux's default worker count; not ninja's nproc + 2)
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
  schema_version, label, invocation, started_utc, finished_utc,
  harness_sha256 (sha256 of this script file at run start; reruns record their own)
  host: {os, platform, machine, cpu_model, logical_cpus, memory_bytes, python, wsl}
  load: [{when, size, opt, cpu_percent, loadavg (Linux, info only), busy_processes, contended,
          waited_s, windows_cpu_percent, windows_busy_processes (WSL only: read through powershell.exe;
          null = unreadable; both count toward `contended`; windows_unreadable: true = --wait-idle could not
          read them mid-run, sample flagged contended)}] per block
  settings: {seed, sizes, opts, opts_1m, jobs, scenarios, samples, samples_1m, order_seed, timeout_s,
             wait_idle, max_wait_s, quiet_cpu, lease, measure_version, baseline_cache, baseline_version,
             budgets, near_budget, clock, max_cpu_ratio, cpu_floor_ms, cpu_method}
  contended: [[size, opt, scenario, tool]] results whose load samples saw another build tool or
             CPU > quiet_cpu, or whose lease lapsed during the sample or its restore (re-run those
             with --update)
  lease_events: [{event: acquired | renewed | yielded | requeued | lapsed, owner, purpose, start, until}];
             requeued (at a sample boundary the lease file no longer held our lease) has reason;
             lapsed has reason (expired | lost to <owner>), yielded has left_s / needed_s
             (--lease; owner default crux-<platform>-<host>-<pid>, unique per run)
  reruns:    [{invocation, started_utc, finished_utc, harness_sha256, load, settings, lease_events,
               tools, replaced, kept_old}]
             (only after --update merged a re-run into this file; refused on a different seed or
             generator format; an ok row is kept over an unavailable / skipped one unless
             --allow-downgrade; old A/B rows of a scenario whose crux was re-timed without a
             baseline get "stale")
  generator: {format_version, <size>: {lines, bytes, modules, packages, functions, expected_exit}}
  tools: {<name>: {status, reason, version, command_template, paths, sha256 (crux)}}
  results: [{size, opt, scenario, tool, status, samples_ms (wall), median_ms, min_ms, max_ms,
             cpu_ms (per sample: user + kernel CPU of the build's whole process tree; Windows: the
             cycle time of every job process, exact, null when one was missed; POSIX RUSAGE_CHILDREN;
             settings.cpu_method names it; less sensitive to host contention than wall), cpu_median_ms,
             sample_contended (per sample: load before or after it was contended, or lease lapsed),
             lease_lapsed (per sample),
             counters (optional, one --timings counters object per live Crux build sample with --crux-counters),
             summary (same sample order, null when an older compiler has no summary metrics),
             rebuilt (per sample; crux: cache entries whose objects were rewritten, ninja: compile steps,
             cargo: crates compiled, go: packages built, c3: null = always full), salts, exits, errors,
             load (sampled between builds: before each sample + after the last), contended}]
  ab: [{size, opt, scenario, a, b, pairs, ratio_median (median of per-sample a/b wall),
        cpu_ratio_median (same on cpu_ms; paired + interleaved, so gates prefer these), cpu_pairs (samples
        where BOTH sides have a CPU value; the CPU verdicts fail when it is below `pairs`), a_median_ms,
        b_median_ms, a_cpu_median_ms, b_cpu_median_ms (medians over those CPU pairs only), stale (set by --update when a later run re-timed crux without a baseline)}]
  cached_ab: [{size, opt, scenario, a, b, ratio_median (a_median / b_median: a live row over a cached
        reference row measured in another run), cpu_ratio_median, a_median_ms, b_median_ms, cached_from,
        stale (set by --update)}]  (additive, T1.3; `ab` stays paired-only)
  results[].cached_from: {source, commit, identity, source_tool} on a row copied from a committed result JSON
        (--baseline-cache); it has no `load`, never counts as `contended`, never enters `ab`, and never
        replaces a measured row under --update
  status: ok | failed | timeout | cache-hit | unavailable | skipped (tool failed earlier in the
  block, so its build state is unknown)

Usage (Windows: run from a VS x64 environment or pass --include / --lib for clang):
  python -I scripts/benchmark_builds.py --crux PATH/crux.exe [--baseline-crux PATH/crux.exe]
      --work DIR [--sizes 10k,100k] [--opts O0,O2 (O1: crux + C / C++ twins only)] [--opts-1m O0] [--jobs N] [--samples 5] [--samples-1m 1]
      [--check]
  --opts-1m: opt levels at 1M (default O0; 1M O2 builds take ~5 min Windows / ~9 min Linux each).
  Under WSL, --wait-idle needs the Windows load (powershell.exe interop): unreadable at startup -> exit 2
  unless --allow-no-windows-load (without --wait-idle it is recorded as null with a warning). Unreadable
  mid-run never exits: re-read, then the sample is flagged contended.
  --baseline-cache [INDEX] --baseline-version V (scripts/bench_baselines.py, D92): the baseline release's rows
  and the C / C++ twins' come from committed result JSONs; a key mismatch is a miss (twin: measured; baseline:
  needs --baseline-crux, else exit 2 naming the field). --budgets [FILE] --near-budget 0.05 (D93): rows within
  5% of their budget (or over it) are re-run paired against the baseline binary, 7 samples, and merged; a missing
  binary is built once from the index commit. MEASURE_VERSION (bench_baselines) is bumped when the timing method
  changes, which makes older cached rows misses.
  --crux-env NAME=VALUE (repeatable) sets a variable for --crux builds only, never the baseline
  (scripts/perf_gate.py tests slow the candidate with CRUX_INTERNAL_SLOW_LLVM_IR_MS).
  --crux-arg / --baseline-crux-arg ARG (repeatable) append `crux build` arguments to one side only
  (perf_gate.py --timed passes `-j 1` to each side that has parallel_codegen: D38's serial CPU gate).
  --debug BASE,CANDIDATE (H1.4): shorthand for --baseline-crux-arg=--debug=BASE --crux-arg=--debug=CANDIDATE,
  baseline binary = --crux unless --baseline-crux is given (e.g. `--debug none,full --clock cpu`).
  --clock cpu (D194, D195): the verdict is on CPU time, paired with a LIVE baseline (--baseline-crux, or
  --baseline-version alone = the binary built from the index commit); no --baseline-cache (rows from another
  window never pair), no --budgets (a wall claim). --max-cpu-ratio R [--cpu-floor-ms 5] with --check: exit 1
  when a crux row's paired cpu_ratio_median is above R and its CPU median is >= the floor above the baseline's;
  a missing pair or CPU sample fails closed. Needs no lease: CPU time barely moves under host load.
"""
import argparse
import contextlib
import datetime
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import shutil
import signal
import statistics
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import bench_baselines  # noqa: E402
import gen_project  # noqa: E402
import gen_vortex  # noqa: E402
import host_lease  # noqa: E402

SCHEMA = "crux-build-benchmark/1"
EXE = ".exe" if os.name == "nt" else ""
SCENARIOS = ("noop", "link-only", "one-body", "public", "cold", "test-body")
EDIT_OPS = {"one-body": "body", "public": "public", "test-body": "test"}
VORTEX_TOOLS = ("crux", "cpp")  # the twins gen_vortex emits
TOOLS = ("crux", "c", "cpp", "rust", "go", "c3")
HEAVY = {"clang", "clang++", "clang-cl", "cl", "link", "lld-link", "ld.lld", "lld", "ld", "cruxc", "crux", "rustc",
         "cargo", "go", "compile", "c3c", "ninja", "msbuild", "cmake", "ctest", "cc1", "cc1plus", "make", "gcc",
         "g++", "cc", "c++"}  # matched by heavy_name (case, .exe and -N version suffix stripped)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def tool_help(crux):
    try:
        run = subprocess.run([str(crux), "--help"], capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    return (run.stdout or "") + (run.stderr or "")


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
        delete = shutil.rmtree
    elif path.exists():
        delete = Path.unlink
    else:
        return
    # Windows can briefly lock an executable after verification. Retry only
    # access denied and sharing/lock violations, outside the timed build.
    for delay in (0.01, 0.02, 0.04, 0.08, 0.16, 0.32):
        try:
            delete(path)
            return
        except PermissionError as error:
            if os.name != "nt" or getattr(error, "winerror", None) not in (5, 32, 33):
                raise
            time.sleep(delay)
    delete(path)  # Surface a persistent failure with its original path and error.


class Completed:
    def __init__(self, returncode, stdout, stderr, wall_ms, cpu_ms):
        self.returncode, self.stdout, self.stderr = returncode, stdout, stderr
        self.wall_ms, self.cpu_ms = wall_ms, cpu_ms
        self.counters = None
        self.summary = None


if os.name == "nt":
    import ctypes
    from ctypes import wintypes

    class _JobAccounting(ctypes.Structure):  # JOBOBJECT_BASIC_ACCOUNTING_INFORMATION
        _fields_ = [("TotalUserTime", ctypes.c_int64), ("TotalKernelTime", ctypes.c_int64),
                    ("ThisPeriodTotalUserTime", ctypes.c_int64), ("ThisPeriodTotalKernelTime", ctypes.c_int64),
                    ("TotalPageFaultCount", wintypes.DWORD), ("TotalProcesses", wintypes.DWORD),
                    ("ActiveProcesses", wintypes.DWORD), ("TotalTerminatedProcesses", wintypes.DWORD)]

    class _BasicLimits(ctypes.Structure):  # JOBOBJECT_BASIC_LIMIT_INFORMATION
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
                    ("SchedulingClass", wintypes.DWORD)]

    class _ExtendedLimits(ctypes.Structure):  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        _fields_ = [("BasicLimitInformation", _BasicLimits), ("IoInfo", ctypes.c_uint64 * 6),
                    ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                    ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t)]

    _kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _ntdll = ctypes.WinDLL("ntdll")
    _kernel32.CreateJobObjectW.restype = wintypes.HANDLE
    _kernel32.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    _kernel32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    _kernel32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    _kernel32.QueryInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p,
                                                    wintypes.DWORD, ctypes.c_void_p]
    _kernel32.TerminateJobObject.argtypes = [wintypes.HANDLE, wintypes.UINT]
    _kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    _ntdll.NtResumeProcess.argtypes = [wintypes.HANDLE]

    class _PortInfo(ctypes.Structure):  # JOBOBJECT_ASSOCIATE_COMPLETION_PORT
        _fields_ = [("CompletionKey", ctypes.c_void_p), ("CompletionPort", wintypes.HANDLE)]

    _kernel32.CreateIoCompletionPort.restype = wintypes.HANDLE
    _kernel32.CreateIoCompletionPort.argtypes = [wintypes.HANDLE, wintypes.HANDLE, ctypes.c_size_t, wintypes.DWORD]
    _kernel32.GetQueuedCompletionStatus.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD),
                                                    ctypes.POINTER(ctypes.c_size_t),
                                                    ctypes.POINTER(ctypes.c_size_t), wintypes.DWORD]
    _kernel32.PostQueuedCompletionStatus.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.c_size_t,
                                                     ctypes.c_size_t]
    _kernel32.OpenProcess.restype = wintypes.HANDLE
    _kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _kernel32.QueryProcessCycleTime.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_uint64)]
    _kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    _MSG_ACTIVE_PROCESS_ZERO, _MSG_NEW_PROCESS, _MSG_STOP = 4, 6, 0xFFFF

    def tsc_hz():
        """Cycle-counter rate for QueryProcessCycleTime (the TSC runs at the nominal clock, which
        Windows records as ~MHz); None if unreadable. Only the ms scale depends on it, never a ratio."""
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
                mhz = winreg.QueryValueEx(key, "~MHz")[0]
            return float(mhz) * 1e6 if mhz else None
        except OSError:
            return None

    _TSC_HZ = tsc_hz()

    class _CycleWatch:
        """Precise CPU of a job's process tree. Job accounting (TotalUserTime + TotalKernelTime) is
        charged per 15.625 ms clock tick, so a 10k noop reads 0 or 15.6 ms and a one-body build moves
        +-10% per sample: too coarse for a 1.10 ratio gate. The job's completion port names every new
        process; a handle opened at once outlives the process, and QueryProcessCycleTime sums the
        cycle time of all its threads, exited ones included (exact, scheduler-charged)."""

        def __init__(self, job):
            self.handles, self.done = {}, threading.Event()
            self.port = _kernel32.CreateIoCompletionPort(wintypes.HANDLE(-1), None, 0, 1)
            if not self.port:
                raise OSError(ctypes.get_last_error(), "CreateIoCompletionPort")
            info = _PortInfo(None, self.port)
            if not _kernel32.SetInformationJobObject(job, 7, ctypes.byref(info), ctypes.sizeof(info)):
                _kernel32.CloseHandle(self.port)
                raise OSError(ctypes.get_last_error(), "SetInformationJobObject")  # 7 = completion port
            self.thread = threading.Thread(target=self.pump, daemon=True)
            self.thread.start()

        def pump(self):
            message, key, pid = wintypes.DWORD(), ctypes.c_size_t(), ctypes.c_size_t()
            while _kernel32.GetQueuedCompletionStatus(self.port, ctypes.byref(message), ctypes.byref(key),
                                                      ctypes.byref(pid), 0xFFFFFFFF):
                if message.value == _MSG_STOP:
                    return
                if message.value == _MSG_NEW_PROCESS and pid.value not in self.handles:
                    # 0x1000 PROCESS_QUERY_LIMITED_INFORMATION | 0x100000 SYNCHRONIZE; None = gone (counted)
                    self.handles[pid.value] = _kernel32.OpenProcess(0x101000, False, pid.value) or None
                elif message.value == _MSG_ACTIVE_PROCESS_ZERO:
                    self.done.set()

        def cpu_ms(self, total_processes):
            """Exact CPU ms of the tree, or None when a process was missed or is still running."""
            if not self.done.wait(10) or _TSC_HZ is None:
                return None
            cycles, total = ctypes.c_uint64(), 0
            if len(self.handles) != total_processes:
                return None
            for handle in self.handles.values():
                if not handle or _kernel32.WaitForSingleObject(handle, 0) != 0 or \
                        not _kernel32.QueryProcessCycleTime(handle, ctypes.byref(cycles)):
                    return None
                total += cycles.value
            return total * 1000.0 / _TSC_HZ

        def close(self):
            _kernel32.PostQueuedCompletionStatus(self.port, _MSG_STOP, 0, 0)
            self.thread.join(5)
            for handle in self.handles.values():
                if handle:
                    _kernel32.CloseHandle(handle)
            _kernel32.CloseHandle(self.port)

    def execute(command, cwd, env, timeout):
        """Runs `command` in a job object: wall ms + user+kernel CPU ms of the whole process tree
        (started suspended, so no child escapes the job); a timeout kills the tree. cpu_ms = exact
        cycle time (_CycleWatch), not the job's tick-charged accounting (15.625 ms steps, D194)."""
        job = _kernel32.CreateJobObjectW(None, None)
        if not job:
            raise OSError(ctypes.get_last_error(), "CreateJobObjectW")
        watch = None
        try:
            limits = _ExtendedLimits()
            limits.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            if not _kernel32.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
                raise OSError(ctypes.get_last_error(), "SetInformationJobObject")  # 9 = extended limits
            watch = _CycleWatch(job)
            start = time.perf_counter()
            process = subprocess.Popen(command, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                       text=True, creationflags=0x4)  # CREATE_SUSPENDED
            handle = wintypes.HANDLE(int(process._handle))
            if not _kernel32.AssignProcessToJobObject(job, handle):
                process.kill()
                raise OSError(ctypes.get_last_error(), "AssignProcessToJobObject")
            _ntdll.NtResumeProcess(handle)
            try:
                stdout, stderr = process.communicate(timeout=timeout)
            except BaseException:  # timeout or Ctrl-C: never leave the build tree running
                _kernel32.TerminateJobObject(job, 1)
                process.communicate()
                raise
            wall = (time.perf_counter() - start) * 1000.0
            info = _JobAccounting()
            cpu = None
            if _kernel32.QueryInformationJobObject(job, 1, ctypes.byref(info), ctypes.sizeof(info), None):
                cpu = watch.cpu_ms(info.TotalProcesses)
            return Completed(process.returncode, stdout, stderr, wall, cpu)
        finally:
            if watch is not None:
                watch.close()
            _kernel32.CloseHandle(job)

    CPU_METHOD = "windows-process-cycle-time"
else:
    import resource

    def execute(command, cwd, env, timeout):
        """Wall ms + user+sys CPU ms of reaped children (the whole tree: each level waits its own)."""
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
        start = time.perf_counter()
        process = subprocess.Popen(command, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   text=True, start_new_session=True)
        try:
            stdout, stderr = process.communicate(timeout=timeout)
        except BaseException:  # timeout, or SIGTERM / Ctrl-C: never leave the build tree running
            with contextlib.suppress(ProcessLookupError):  # the group may already be gone
                os.killpg(process.pid, 9)
            process.communicate()
            raise
        wall = (time.perf_counter() - start) * 1000.0
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        cpu = ((after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)) * 1000.0
        return Completed(process.returncode, stdout, stderr, wall, cpu)

    CPU_METHOD = "posix-rusage-children"  # Linux: scheduler-charged runtime (exact sum), not tick-sampled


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
        self.tests = False  # --command test: build + run the tests binary instead of the app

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

    def __init__(self, name, crux, extra_env=None, extra_args=None, record_counters=False):
        super().__init__(name)
        self.record_counters = record_counters
        self.extra_env = dict(extra_env or {})  # --crux-env: this tool only (A/B test hook)
        self.extra_args = list(extra_args or [])  # --crux-arg: this tool only (e.g. -j 1)
        self.debug_flag = False
        self.crux = Path(crux).resolve()
        self.cruxc = self.crux.with_name("cruxc" + EXE)
        if not self.crux.is_file() or not self.cruxc.is_file():
            self.unavailable(f"missing {self.crux} or its sibling cruxc")
            return
        self.version = first_line([str(self.crux), "--version"])
        # Releases before H1.3a have no --debug (and build debug off).
        self.debug_flag = "--debug[=" in tool_help(self.crux)
        if not self.debug_flag:
            # `--debug BASE,CANDIDATE` against a pre-H1.3a baseline: such a build is debug off, so
            # `--debug=none` is its default (dropped); any other level cannot be measured.
            levels = [arg for arg in self.extra_args if arg.startswith("--debug")]
            self.extra_args = [arg for arg in self.extra_args if arg != "--debug=none"]
            if any(level != "--debug=none" for level in levels):
                self.unavailable(f"{self.crux} predates --debug ({', '.join(levels)})")

    def env(self):
        env = dict(os.environ)
        env.update(self.extra_env)
        if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
            env["CLYNX_STD_CACHE"] = "off"
        if "CLYNX_DAEMON" not in env and "CRUX_DAEMON" not in env:
            env["CLYNX_DAEMON"] = "off"
        return env

    def app(self):
        return self.project / "crux" / "app"

    def timings(self):
        return (self.project / "crux-timings.json").absolute()

    def command(self):
        command = [str(self.crux), "test" if self.tests else "build", "--manifest-path", str(self.app() / "crux.toml"),
                   "--offline"]
        if self.record_counters:
            command.extend(["--timings", str(self.timings())])
        # D506: dev builds default to debug full since H1.4 (D298); rows stay debug off (comparable
        # with cached / older baselines) unless a --crux-arg names a level.
        if self.debug_flag and not any(arg.startswith("--debug") for arg in self.extra_args):
            command.append("--debug=none")
        # P2 a6 (D-P2.35): O1 = the fast-dev level on the release profile (`--release --opt-level=1`).
        level = {"O2": ["--release"], "O1": ["--release", "--opt-level=1"]}.get(self.opt, [])
        return command + level + self.extra_args

    def exe(self):
        out = self.app() / ".crux" / "build" / ("dev" if self.opt == "O0" else "release")
        return out / "tests" / ("app-tests" + EXE) if self.tests else out / ("app" + EXE)

    def clean(self):
        remove(self.app() / ".crux")

    def entries(self):
        """Cache entry -> its CGU keys from metadata.json (entries are keyed per build output; P1c 14b:
        objects live in the shared store, so an edit shows as a changed key, not a rewritten file)."""
        cache = self.app() / ".crux" / "compiler" / "cache"
        found = {}
        for entry in cache.iterdir() if cache.is_dir() else ():
            metadata = entry / "metadata.json"
            cgus = json.loads(metadata.read_text()).get("cgus") if metadata.is_file() else None
            if cgus is not None:
                stamps = tuple(cgu["key"] for cgu in cgus)
            else:  # metadata 0.1 (a pre-14b baseline): objects in the entry, rewritten on a recompile
                # (12a-14a: cgu-*.o; 0.3.12 and older: one module.o)
                objects = [*entry.glob("cgu-*.o"), *entry.glob("module.o")]
                stamps = tuple(sorted((obj.name, obj.stat().st_mtime_ns) for obj in objects))
            found[entry.name] = stamps or None
        return found

    def before(self):
        if self.record_counters:
            self.timings().unlink(missing_ok=True)
        return self.entries()

    def rebuilt(self, marker, run):
        if self.record_counters:
            try:
                timings = json.loads(self.timings().read_text())
                counters = timings["counters"]
                if not isinstance(counters, dict) or not counters or not all(
                        type(n) is int and n >= 0 for n in counters.values()):
                    raise ValueError("expected nonnegative integer counters")
                run.counters = counters
                run.summary = timings.get("summary")
            except (OSError, ValueError, KeyError, TypeError) as error:
                raise Failure("failed", f"{self.name}: invalid --timings report: {error}") from error
        return sum(1 for name, stamp in self.entries().items() if marker.get(name) != stamp)

    def describe(self):
        info = super().describe()
        if self.extra_env:
            info["extra_env"] = self.extra_env
        if self.extra_args:
            info["extra_args"] = self.extra_args
        if self.record_counters:
            info["record_counters"] = True
        if self.status != "unavailable":
            info |= {"paths": {"crux": str(self.crux), "cruxc": str(self.cruxc)},
                     "sha256": {"crux": sha256(self.crux), "cruxc": sha256(self.cruxc)}}
        info["command_template"] = (f"crux {'test' if self.tests else 'build'} --manifest-path crux/app/crux.toml "
                                    "--offline [--release]")
        return info


class Ninja(Tool):
    """C / C++: per-module objects + depfiles through ninja, linked by the clang driver + lld."""

    def __init__(self, name, compiler, ninja, std, include, lib, jobs=None):
        super().__init__(name)
        self.twin = name
        self.compiler, self.ninja, self.std = compiler, ninja, std
        self.include, self.lib = include, lib
        self.jobs = jobs or process_cpus()  # ninja's own default (nproc + 2) is not crux's worker count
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
        rsp = "tests.rsp" if self.tests else "sources.rsp"
        sources = [twin / line for line in (twin / rsp).read_text().split()]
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
        target = self.target()
        lines += ["", f"build {target}: link {' '.join(ninja_path(o) for o in objects)}", f"default {target}", ""]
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
        return [self.ninja, "-j", str(self.jobs)]

    def target(self):
        return ("app_tests" if self.tests else "app") + EXE

    def exe(self):
        return self.build_dir / self.target()

    def clean(self):
        for path in self.build_dir.iterdir():
            if path.name != "build.ninja":
                remove(path)

    def rebuilt(self, marker, run):
        return sum(1 for line in run.stdout.splitlines() if re.match(r"\[\d+/\d+\] CC ", line))

    def describe(self):
        info = super().describe()
        info["command_template"] = (f"ninja -j {self.jobs}: {Path(self.compiler or '?').name} -MD -O0|-O2 "
                                    f"-std={self.std} -w -c; link {Path(self.compiler or '?').name} {self.ldflags()}")
        info["paths"] = {"compiler": self.compiler, "ninja": self.ninja}
        info["jobs"] = self.jobs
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


def is_wsl():
    """True inside WSL (the kernel version names Microsoft)."""
    try:
        return os.name != "nt" and "microsoft" in Path("/proc/version").read_text().lower()
    except OSError:
        return False


def process_cpus():
    """CPUs this process may use (crux's default worker count): os.process_cpu_count (3.13+), else the
    scheduler affinity, else os.cpu_count."""
    counter = getattr(os, "process_cpu_count", None)
    if counter is not None and (count := counter()):
        return count
    affinity = getattr(os, "sched_getaffinity", None)
    if affinity is not None and (cpus := affinity(0)):
        return len(cpus)
    return os.cpu_count() or 1


def opts_for(size, args):
    """Opt levels timed at `size`: --opts-1m at 1M (D88: O0 only by default), else --opts."""
    return args.opts_1m if size == "1M" else args.opts


def powershell(script):
    """Output of a PowerShell script: Windows PowerShell on Windows, powershell.exe (WSL interop) under
    WSL; "" if there is none or it fails."""
    exe = "powershell" if os.name == "nt" else (shutil.which("powershell.exe") if is_wsl() else None)
    if exe is None:
        return ""
    try:
        run = subprocess.run([exe, "-NoProfile", "-Command", script], capture_output=True, text=True, timeout=120)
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
        except OSError:
            pass
        info["wsl"] = is_wsl()
    return info


def stat_busy(before, after):
    """Busy CPU % between two /proc/stat texts (aggregate `cpu` line). Only the first 8 counters
    (user nice system idle iowait irq softirq steal) count: guest time is already inside user / nice."""
    def counters(text):
        fields = [int(v) for v in text.split("\n", 1)[0].split()[1:9]]
        idle = fields[3] + (fields[4] if len(fields) > 4 else 0)  # idle + iowait
        return sum(fields), idle
    (total0, idle0), (total1, idle1) = counters(before), counters(after)
    total = total1 - total0
    return round(100.0 * (total - (idle1 - idle0)) / total, 1) if total > 0 else None


def proc_stat_busy(interval=1.0):
    """Linux: busy CPU % over the next `interval` seconds from /proc/stat (None if unreadable)."""
    try:
        before = Path("/proc/stat").read_text()
        time.sleep(interval)
        return stat_busy(before, Path("/proc/stat").read_text())
    except (OSError, ValueError, IndexError):
        return None


def heavy_name(name):
    """Normalized build-tool name if `name` is one (`Clang++-23.exe` -> `clang++`), else None."""
    name = name.strip().lower()
    if name.endswith(".exe"):
        name = name[:-4]
    name = re.sub(r"-\d+(\.\d+)*$", "", name)  # versioned drivers: clang-23, clang++-23, gcc-14
    return name if name in HEAVY else None


def busy_processes(table, me):
    """Counts of build tools in `table` [(pid, ppid, name)], leaving out `me` (a pid, an iterable of pids or
    None) and their ancestors (ctest / a shell running this harness is not contention)."""
    parent = {pid: ppid for pid, ppid, _ in table}
    ours = set()
    for pid in ([] if me is None else [me] if isinstance(me, int) else me):
        while pid is not None and pid not in ours:
            ours.add(pid)
            pid = parent.get(pid)
    counts = {}
    for pid, _, name in table:
        tool = heavy_name(name)
        if tool and pid not in ours:
            counts[tool] = counts.get(tool, 0) + 1
    return counts


def parse_process_table(text):
    """[(pid, ppid, name)] from lines `pid ppid name`."""
    table = []
    for line in text.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[0].isdigit() and parts[1].isdigit():
            table.append((int(parts[0]), int(parts[1]), parts[2].strip()))
    return table


def process_table():
    """[(pid, ppid, name)] of every process now ([] if unavailable)."""
    if os.name == "nt":
        text = powershell("Get-CimInstance Win32_Process | ForEach-Object "
                          "{ \"$($_.ProcessId) $($_.ParentProcessId) $($_.Name)\" }")
    else:
        try:
            text = subprocess.run(["ps", "-eo", "pid=,ppid=,comm="], capture_output=True, text=True,
                                  timeout=60).stdout
        except (OSError, subprocess.TimeoutExpired):
            return []
    return parse_process_table(text)


WINDOWS_LOAD_SCRIPT = ("\"CPU $((Get-CimInstance Win32_Processor | Measure-Object -Property LoadPercentage "
                       "-Average).Average)\"; Get-CimInstance Win32_Process | ForEach-Object "
                       "{ \"$($_.ProcessId) $($_.ParentProcessId) $($_.Name)\" }")


def windows_load():
    """The Windows side seen from WSL (one powershell.exe call): {windows_cpu_percent, windows_busy_processes},
    None for a part that could not be read. Windows pids are never ours, but the Windows chain that started this
    run (pwsh / python / ctest -> wsl.exe) is not contention: every `wsl.exe` and its ancestors are left out
    (D99, D137; our own wsl.exe cannot be told from another one's)."""
    text = powershell(WINDOWS_LOAD_SCRIPT)
    cpu = None
    first, _, rest = text.partition("\n")
    if first.strip().startswith("CPU"):
        try:
            cpu = float(first.strip()[3:])
        except ValueError:
            pass
    else:
        rest = text
    table = parse_process_table(rest)
    wsl = [pid for pid, _, name in table if name.strip().lower() == "wsl.exe"]
    return {"windows_cpu_percent": cpu, "windows_busy_processes": busy_processes(table, wsl) if table else None}


def windows_unreadable(load):
    """A WSL load whose Windows side could not be read (hosts without the Windows fields: False)."""
    return "windows_cpu_percent" in load and (load["windows_cpu_percent"] is None or
                                              load.get("windows_busy_processes") is None)


def host_load():
    """CPU load + other heavy build processes running now (our own builds are never concurrent)."""
    load = {}
    if os.name == "nt":
        cpu = powershell("(Get-CimInstance Win32_Processor | Measure-Object -Property LoadPercentage "
                         "-Average).Average")
        try:
            load["cpu_percent"] = float(cpu)
        except ValueError:
            load["cpu_percent"] = None
    else:
        # loadavg is informational only: its 1-min decay still carries our own previous build.
        load["loadavg"] = list(os.getloadavg())
        load["cpu_percent"] = proc_stat_busy()
    load["busy_processes"] = busy_processes(process_table(), os.getpid())
    if os.name != "nt" and is_wsl():  # Windows-side builds (Vortex cl.exe) load the same CPUs
        load.update(windows_load())
    return load


def contended(load, threshold):
    """A build tool (`HEAVY`, versioned names included; not this harness or its ancestors) runs, or
    busy CPU % right now (Windows: processor LoadPercentage; Linux: /proc/stat over 1 s) is over
    `threshold`; under WSL the same two checks on the Windows side (windows_*). Sampled only between
    our builds, so no process counted is one of our builds."""
    if load["busy_processes"] or load.get("windows_busy_processes") or load.get("windows_unreadable"):
        return True
    for key in ("cpu_percent", "windows_cpu_percent"):
        if load.get(key) is not None and load[key] > threshold:
            return True
    return False


_warned_windows_load = []
WINDOWS_LOAD_RETRIES = 3  # extra reads of an unreadable Windows load before a sample is flagged contended
WINDOWS_LOAD_RETRY_S = 10


def strict_windows_load(args):
    """--wait-idle under WSL without --allow-no-windows-load: a Windows load must be readable."""
    return args.wait_idle is not None and not getattr(args, "allow_no_windows_load", False)


def preflight_windows_load(args):
    """D95 refusal, once at startup (never mid-run: a multi-hour run must not die on one powershell.exe
    hiccup). Under WSL a Windows load that cannot be read makes a --wait-idle run blind to Windows-side
    builds, so it exits 2 (--allow-no-windows-load overrides). Without --wait-idle the run goes on and
    records null with a warning. Returns the probed Windows load (None off WSL)."""
    if not is_wsl():
        return None
    started = time.monotonic()
    load = windows_load()
    if windows_unreadable(load):
        if strict_windows_load(args):
            print("error: windows load unreadable from WSL (powershell.exe missing or failed); --wait-idle cannot "
                  "see Windows-side builds. Fix interop or pass --allow-no-windows-load", flush=True)
            sys.exit(2)
    else:
        print(f"windows load readable from WSL ({time.monotonic() - started:.1f}s): {load}", flush=True)
    return load


def read_host_load(args):
    """host_load() for a gate. An unreadable Windows load never exits mid-run: --wait-idle re-reads a few
    times, then the sample is flagged contended (blind to Windows-side builds) with a warning; without
    --wait-idle (or with --allow-no-windows-load) it is recorded as null with one warning."""
    load = host_load()
    strict = strict_windows_load(args)
    for _ in range(WINDOWS_LOAD_RETRIES if strict else 0):
        if not windows_unreadable(load):
            break
        time.sleep(WINDOWS_LOAD_RETRY_S)
        load = host_load()
    if windows_unreadable(load):
        if strict:
            load["windows_unreadable"] = True
            print("WARNING: windows load unreadable from WSL mid-run; sample flagged contended", flush=True)
        elif not _warned_windows_load:
            _warned_windows_load.append(True)
            print("WARNING: windows load unreadable from WSL; recorded as null, Windows-side builds are not seen",
                  flush=True)
    return load


def gate(args):
    """Host load before a sample; with --wait-idle, first waits until the host is quiet (at most
    --max-wait seconds, then the sample runs anyway and is flagged contended)."""
    waited = 0
    load = read_host_load(args)
    limit = getattr(args, "max_wait", None)
    while (args.wait_idle is not None and contended(load, args.wait_idle) and not load.get("windows_unreadable") and
           (limit is None or waited < limit)):
        if waited % 300 == 0:
            print(f"  host busy {load}; waiting", flush=True)
        time.sleep(15)
        waited += 15
        load = read_host_load(args)
    load["contended"] = contended(load, args.quiet_cpu)
    load["waited_s"] = waited
    return load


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
        self.lease, self.lease_events = None, []
        self.lapsed = False  # the lease ran out or was lost since the flag was last cleared

    def take_lease(self, purpose):
        """--lease: wait for the shared host lease, then hold it (scripts/host_lease.py protocol)."""
        args = self.args
        if not args.lease:
            return
        self.purpose = purpose
        self.lease = host_lease.acquire(args.lease, args.lease_owner, args.lease_minutes, purpose,
                                        poll=args.lease_poll)
        self.lease_events.append({"event": "acquired", "purpose": purpose} | self.lease)

    def check_lapse(self):
        """Records (once per lapse) that our lease ran out, or is no longer ours in the lease file
        (taken over, e.g. by a party whose clock runs ahead), while we were still building."""
        if not self.args.lease or self.lease is None or self.lapsed:
            return
        reason = None
        if host_lease.now() >= host_lease.parse(self.lease["until"]):
            reason = "expired"
        else:
            reason = self.lost_to()
        if reason:
            self.lapsed = True
            self.lease_events.append({"event": "lapsed", "reason": reason, "until": self.lease["until"],
                                      "noticed": host_lease.stamp(host_lease.now())})
            print(f"  host lease: {reason} while building; sample flagged contended", flush=True)

    def lost_to(self):
        """None while the lease file holds our active lease; else why not ("lost to <owner>")."""
        current = host_lease.holder(self.args.lease, log=lambda _message: None)
        if current is not None and current["owner"] == self.args.lease_owner:
            return None
        return "lost to " + (current["owner"] if current else "nobody (lease file gone, invalid or expired)")

    def keep_lease(self, boundary, needed_s=0.0):
        """Before every build: renew a lease that runs out within --lease-margin minutes, or (at a
        sample boundary) before `needed_s` - the projected sample + restore time - is over. If
        another owner waits, renewal is refused; at a sample boundary we then yield (release, queue
        again behind the waiter), inside a sample we finish it (a lapse is recorded, flags the
        sample). At a sample boundary a lease file no longer holding our lease (taken over, gone)
        means we queue again before the next sample. True if we yielded or queued again (the host
        may have changed hands: read the load again)."""
        args = self.args
        if not args.lease or self.lease is None:
            return False
        if not boundary:  # mid-sample: a lapse flags that sample
            self.check_lapse()
        else:  # between samples no sample is running (the restore checked its own): a loss just requeues
            lost = self.lost_to()
            if lost:  # our in-memory lease no longer counts: queue for the host before the next sample
                self.lease_events.append({"event": "requeued", "reason": lost,
                                          "at": host_lease.stamp(host_lease.now())})
                print(f"  host lease: {lost}; queueing again", flush=True)
                self.drop_lease()
                self.take_lease(self.purpose)
                return True
        left = (host_lease.parse(self.lease["until"]) - host_lease.now()).total_seconds()
        if left > max(args.lease_margin * 60, needed_s if boundary else 0.0):
            return False
        renewed = host_lease.renew(args.lease, args.lease_owner, args.lease_minutes, self.purpose)
        if renewed is not None:
            self.lease = renewed
            self.lease_events.append({"event": "renewed"} | renewed)
            return False
        if not boundary:
            return False
        self.lease_events.append({"event": "yielded", "at": host_lease.stamp(host_lease.now()),
                                  "left_s": round(left, 1), "needed_s": round(needed_s, 1)})
        print("  host lease: another owner waits; yielding", flush=True)
        self.drop_lease()
        self.take_lease(self.purpose)
        return True

    def drop_lease(self):
        if self.args.lease and self.lease is not None:
            host_lease.release(self.args.lease, self.args.lease_owner)
            self.lease = None

    def run(self, tool, label):
        """One build of `tool`; returns (completed run with wall_ms + cpu_ms, rebuilt)."""
        self.keep_lease(boundary=False)
        marker = tool.before()
        try:
            run = execute(tool.command(), tool.cwd(), tool.env(), self.args.timeout)
        except subprocess.TimeoutExpired as error:
            raise Failure("timeout", f"{label}: build exceeded {self.args.timeout} s") from error
        if run.returncode:
            self.logs += 1
            log = self.log_dir / f"{self.logs:04d}-{tool.name}.log"
            log.write_text(f"{tool.command()}\n--- stdout\n{run.stdout}\n--- stderr\n{run.stderr}\n")
            tail = "\n".join((run.stdout + run.stderr).strip().splitlines()[-20:])
            raise Failure("failed", f"{label}: exit {run.returncode} (log {log}):\n{tail}")
        return run, tool.rebuilt(marker, run)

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


def sample_contention(loads, lapses=()):
    """Per-sample contended flags. `loads` = reading before each sample + one after the last, so
    sample i sits between readings i and i+1; a lease lapse during sample i also flags it."""
    lapses = list(lapses)
    return [bool(loads[i]["contended"] or loads[i + 1]["contended"] or (i < len(lapses) and lapses[i]))
            for i in range(len(loads) - 1)]


def projected_s(durations, key, edits, fallback, factor=1.5):
    """Lease time one more sample of `key` needs: factor x (longest sample + longest restore seen
    so far for it; before the first, `fallback` - the block's warm-up, a full build per tool)."""
    sample = durations.get((key, "sample"), fallback)
    restore = durations.get((key, "restore"), fallback) if edits else 0.0
    return factor * (sample + restore)


def note_duration(durations, key, part, seconds):
    durations[(key, part)] = max(durations.get((key, part), 0.0), seconds)


def run_block(bench, size, opt, base, base_info, dirs, rng, results, samples):
    """All scenarios for one (size, opt); tools interleaved in a fresh random order per sample."""
    args = bench.args
    live = [t for t in bench.tools if t.status != "unavailable"]
    failed = {}  # tool name -> reason; its build state is unknown for the rest of the block
    durations = {}  # ((size, opt, scenario), "sample" | "restore") -> longest seconds seen
    warm_started = time.monotonic()
    for tool in live:
        tool.setup(dirs[tool.name], args.work / size / "build" / f"{tool.name}-{opt}", opt)
        try:
            # A content-keyed store (Crux P1c 14b) outlives a run in the same --work: a cold warm-up
            # keeps a salted edit from hitting objects an earlier run built for the same salt.
            tool.clean()
            bench.run(tool, f"{tool.name} {size} {opt} warm-up")
            bench.verify(tool, expected_exit(args, base_info), f"{tool.name} {size} {opt} warm-up")
        except Failure as error:
            failed[tool.name] = str(error)
    warm_s = time.monotonic() - warm_started
    edits = {}
    for scenario in [s for s in SCENARIOS if s in args.scenarios]:
        records = {t.name: {"size": size, "opt": opt, "scenario": scenario, "tool": t.name, "status": "ok",
                            "samples_ms": [], "cpu_ms": [], "rebuilt": [], "salts": [], "exits": [], "errors": [],
                            "load": [], "lease_lapsed": []}
                   for t in live}
        key = (size, opt, scenario)  # durations key: every sample of the scenario (not per salt)
        for sample in range(samples):
            load = gate(args)  # may wait for a quiet host: the lease check comes after it
            while bench.keep_lease(boundary=True,
                                   needed_s=projected_s(durations, key, scenario in EDIT_OPS, warm_s)):
                load = gate(args)  # the host changed hands: read the load again (and recheck the lease after)
            bench.lapsed = False
            sample_started = time.monotonic()
            for record in records.values():
                record["load"].append(load)
            salt = sample + 1
            expected = expected_exit(args, base_info)
            changed = {}
            if scenario in EDIT_OPS:
                edit_key = (scenario, salt)
                if edit_key not in edits:
                    files, info = make_project(args, size, edit=EDIT_OPS[scenario], salt=salt)
                    edits[edit_key] = ({p: d for p, d in files.items() if base.get(p) != d},
                                       expected_exit(args, info))
                changed, expected = edits[edit_key]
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
                    run, rebuilt = bench.run(tool, label)
                    record["exits"].append(bench.verify(tool, expected, label))
                    record["samples_ms"].append(round(run.wall_ms, 3))
                    record["cpu_ms"].append(None if run.cpu_ms is None else round(run.cpu_ms, 3))
                    record["rebuilt"].append(rebuilt)
                    if run.counters is not None:
                        record.setdefault("counters", []).append(run.counters)
                        record.setdefault("summary", []).append(run.summary)
                    record["salts"].append(salt if scenario in EDIT_OPS else None)
                    if scenario in EDIT_OPS and rebuilt == 0:
                        raise Failure("cache-hit", f"{label}: edit build rebuilt nothing (stale cache hit)")
                except Failure as error:
                    record["status"] = error.status
                    record["errors"].append(str(error))
                    failed[tool.name] = str(error)
                    print(f"  ! {error}", flush=True)
            bench.check_lapse()
            note_duration(durations, key, "sample", time.monotonic() - sample_started)
            if sample == samples - 1:  # load after the last sample: overlap shows on both sides
                load = gate(argparse.Namespace(wait_idle=None, quiet_cpu=args.quiet_cpu))
                for record in records.values():
                    record["load"].append(load)
            restore_started = time.monotonic()
            if changed:  # restore the base, rebuild untimed (keeps the next sample's starting state)
                restore = {p: base[p] for p in changed if p in base}
                for tool in live:
                    write_files(dirs[tool.name], restore, tool.twin)
                for tool in live:
                    if tool.name in failed:
                        continue
                    try:
                        bench.run(tool, f"{tool.name} {size} {opt} restore")
                        bench.verify(tool, expected_exit(args, base_info), f"{tool.name} {size} {opt} restore")
                    except Failure as error:
                        failed[tool.name] = str(error)
                        records[tool.name]["status"] = error.status
                        records[tool.name]["errors"].append(str(error))
                note_duration(durations, key, "restore", time.monotonic() - restore_started)
            bench.check_lapse()  # a lapse during the untimed restore loaded the next owner's host too
            for record in records.values():
                record["lease_lapsed"].append(bench.lapsed)
        for tool in live:
            record = records[tool.name]
            if record["status"] == "ok" and tool.name in failed and not record["samples_ms"]:
                record["status"] = "skipped"
                record["errors"].append(f"earlier failure in this block: {failed[tool.name]}")
            values = record["samples_ms"]
            cpu = [v for v in record["cpu_ms"] if v is not None]
            per_sample = sample_contention(record["load"], record["lease_lapsed"])
            record |= {"median_ms": median(values), "min_ms": min(values) if values else None,
                       "max_ms": max(values) if values else None, "cpu_median_ms": median(cpu),
                       "sample_contended": per_sample, "contended": any(per_sample)}
            results.append(record)
            shown = f"{record['median_ms']:.0f} ms" if record["median_ms"] is not None else record["status"]
            flag = "  CONTENDED" if record["contended"] else ""
            print(f"  {size} {opt} {scenario:9} {tool.name:14} {shown}  rebuilt={record['rebuilt']}{flag}",
                  flush=True)
    for tool in bench.tools:
        if tool.status == "unavailable":
            for scenario in [s for s in SCENARIOS if s in args.scenarios]:
                results.append({"size": size, "opt": opt, "scenario": scenario, "tool": tool.name,
                                "status": "unavailable", "samples_ms": [], "median_ms": None,
                                "errors": [tool.reason]})


def make_project(args, size, edit="none", salt=1):
    """(files, project.json info) of the selected shape (`size` is "vortex" for the vortex shape)."""
    if args.shape == "vortex":
        return gen_vortex.generate(args.seed, edit=edit, salt=salt)
    return gen_project.generate(args.seed, size, edit=edit, salt=salt)


def expected_exit(args, info):
    """--command test: the tests binary exits 0 when every test passes; else the evaluator's exit."""
    return info["expected_test_exit"] if args.command == "test" else info["expected_exit"]


def pair_ratios(results, a, b):
    rows = []
    index = {(r["size"], r["opt"], r["scenario"], r["tool"]): r for r in results}
    for (size, opt, scenario, tool), record in index.items():
        if tool != a:
            continue
        other = index.get((size, opt, scenario, b))
        if not other or record["status"] != "ok" or other["status"] != "ok":
            continue
        if "cached_from" in record or "cached_from" in other:
            continue  # a cached row was measured in another run: no sample pairs (`cached_ab` holds its ratio)
        pairs = list(zip(record["samples_ms"], other["samples_ms"]))
        # A one-sided null drops the pair; the CPU medians below cover the same pairs as the ratio.
        cpu = [(x, y) for x, y in zip(record.get("cpu_ms", []), other.get("cpu_ms", [])) if x and y]
        rows.append({"size": size, "opt": opt, "scenario": scenario, "a": a, "b": b, "pairs": len(pairs),
                     "ratio_median": round(median([x / y for x, y in pairs]), 4) if pairs else None,
                     "cpu_ratio_median": round(median([x / y for x, y in cpu]), 4) if cpu else None,
                     "cpu_pairs": len(cpu),
                     "a_median_ms": record["median_ms"], "b_median_ms": other["median_ms"],
                     "a_cpu_median_ms": median([x for x, _ in cpu]) if cpu else None,
                     "b_cpu_median_ms": median([y for _, y in cpu]) if cpu else None})
    return rows


CPU_NOISE = 0.05  # documented A/A noise of a paired median CPU ratio (docs/PERFORMANCE.md "CPU-time gates", D194)
CPU_FLOOR_MS = 5.0  # a ratio over the limit fails only when the CPU medians differ by at least this much


def cpu_pair_problem(pair):
    """A CPU ratio is trusted only when every wall pair also has a CPU value on both sides: a missed process
    gives a null sample (D194), and a median over the few that survived is outside the sized noise. Returns
    the failure text, or None. A row without `cpu_pairs` (written before it existed) fails too."""
    have, want = pair.get("cpu_pairs"), pair.get("pairs")
    if have is None or want is None or have < want:
        return f"only {have} of {want} pairs have CPU samples on both sides"
    return None


def cpu_verdict(document, max_ratio, floor_ms=CPU_FLOOR_MS, a="crux", b="crux-baseline", scenarios=None):
    """Ratio verdict of a CPU-clock A/B (D194): (problems, notes). Every ok `a` row needs a paired CPU ratio
    against `b` (a failed side or any missing CPU sample fails closed: `cpu_pairs` must equal `pairs`); a ratio above `max_ratio` fails unless
    the CPU medians differ by less than `floor_ms` (a 10k noop is ~15 ms of process start: +-1 ms is 7%)."""
    problems, notes = [], []
    pairs = {(r["size"], r["opt"], r["scenario"]): r for r in document.get("ab", []) if r["a"] == a and r["b"] == b}
    for row in document.get("results", []):
        if row["tool"] != a or (scenarios is not None and row["scenario"] not in scenarios):
            continue
        where = f"{row['size']} {row['opt']} {row['scenario']}"
        pair = pairs.get((row["size"], row["opt"], row["scenario"]))
        ratio = pair.get("cpu_ratio_median") if pair else None
        if row.get("status") != "ok" or ratio is None:
            problems.append(f"{where}: no paired CPU-time ratio ({a} {row.get('status')}, {b} "
                            f"{'paired' if pair else 'missing or failed'})")
            continue
        lost = cpu_pair_problem(pair)
        if lost:
            problems.append(f"{where}: {lost}")
            continue
        delta = (pair.get("a_cpu_median_ms") or 0.0) - (pair.get("b_cpu_median_ms") or 0.0)
        line = (f"{where}: CPU-time ratio {ratio} (CPU {pair.get('a_cpu_median_ms')} vs {pair.get('b_cpu_median_ms')} "
                f"ms, wall ratio {pair.get('ratio_median')})")
        if ratio > max_ratio and delta >= floor_ms:
            problems.append(line.replace("CPU-time ratio", f"CPU-time ratio > {max_ratio}:", 1))
        else:
            notes.append(line + (f" under the {floor_ms:g} ms floor" if ratio > max_ratio else ""))
    return problems, notes


def sanitizer_cpu_factor(environ=None):
    """CRUX_SANITIZER_CPU_FACTOR (D152: the TSan build's ctest environment sets 3; unset = 1). Absolute CPU /
    wall bounds in tests multiply by it; ratios do not (both sides run under the same sanitizer)."""
    raw = (os.environ if environ is None else environ).get("CRUX_SANITIZER_CPU_FACTOR", "1")
    try:
        factor = float(raw)
    except ValueError:
        raise ValueError(f"CRUX_SANITIZER_CPU_FACTOR={raw!r}: not a number") from None
    if not factor >= 1:
        raise ValueError(f"CRUX_SANITIZER_CPU_FACTOR={raw!r}: must be >= 1")
    return factor


class MergeError(Exception):
    pass


def merge(old, new, allow_downgrade=False, log=print):
    """`--update`: new rows replace old ones with the same key; everything else of `old` stays.
    Refuses a different seed or generator format (different programs). An ok row is never replaced by
    an unavailable / skipped one unless `allow_downgrade`. Old A/B pairs are replaced where the new
    run measured pairs; where crux was re-timed without a baseline they are marked stale."""
    for what, a, b in (("seed", old["settings"].get("seed"), new["settings"].get("seed")),
                       ("generator format_version", old["generator"].get("format_version"),
                        new["generator"].get("format_version"))):
        if a != b:
            raise MergeError(f"--update: {what} differs ({a} in the file, {b} in this run)")

    def key(row):
        return row["size"], row["opt"], row["scenario"], row["tool"]
    previous = {key(r): r for r in old["results"]}
    kept_old = set()
    incoming = []
    for row in new["results"]:
        before = previous.get(key(row))
        if (not allow_downgrade and before is not None and before["status"] == "ok"
                and row["status"] in ("unavailable", "skipped")):
            kept_old.add(key(row))
            log(f"note: kept ok {' '.join(key(row))}; this run has it {row['status']}")
            continue
        if ("cached_from" in row and before is not None and before["status"] == "ok"
                and "cached_from" not in before):  # a cached reference never replaces a row measured here
            kept_old.add(key(row))
            log(f"note: kept measured {' '.join(key(row))}; this run has it cached")
            continue
        incoming.append(row)
    replaced = {key(r) for r in incoming}
    # Per-row tool provenance (T1.4): `tools[name]` is one record, so when this run measured a tool with another
    # record than the file's (a live crux-baseline binary after cached rows, or another version) the rows that stay
    # keep theirs: a cached row says where it came from (`cached_from`), a live one gets `tool_info`.
    stamped = {name for name in {k[3] for k in replaced}
               if name in old["tools"] and name in new["tools"] and old["tools"][name] != new["tools"][name]}
    results = [r | {"tool_info": r.get("tool_info", old["tools"][r["tool"]])}
               if r["tool"] in stamped and "cached_from" not in r else r
               for r in old["results"] if key(r) not in replaced] + incoming
    merged = dict(old)
    merged["results"] = results
    merged["contended"] = [list(key(r)) for r in results if r.get("contended") and "cached_from" not in r]
    merged["generator"] = old["generator"] | new["generator"]
    measured = {k[3] for k in replaced}  # tool info follows the rows: a kept ok row keeps its tool record
    merged["tools"] = old["tools"] | {name: info for name, info in new["tools"].items()
                                      if name in measured or name not in old["tools"]}
    keys = {(r["size"], r["opt"], r["scenario"]) for r in results}
    paired = {(r["size"], r["opt"], r["scenario"]) for r in new["ab"]}
    retimed = {k[:3] for k in replaced if k[3] in ("crux", "crux-baseline")}
    ab = []
    for row in old["ab"]:
        where = (row["size"], row["opt"], row["scenario"])
        if where in paired:
            continue
        if where in retimed:
            row = row | {"stale": "crux re-timed by a later run without --baseline-crux"}
        ab.append(row)
    merged["ab"] = [r for r in ab + new["ab"] if (r["size"], r["opt"], r["scenario"]) in keys]
    # `cached_ab` (T1.3): new comparisons replace the same (scenario, a, b); a live pair of the scenario supersedes
    # its cached ones; the rest stays, marked stale when crux or its baseline was re-timed in this run.
    # A fresh comparison whose cached reference row was not kept (a measured row stays, above) would describe a row
    # that is not in the file: dropped.
    fresh = []
    for row in new.get("cached_ab", []):
        if (row["size"], row["opt"], row["scenario"], row["b"]) in kept_old:
            log(f"note: dropped cached comparison {row['size']} {row['opt']} {row['scenario']} {row['a']}/{row['b']}; "
                f"its cached reference row was not kept")
            continue
        fresh.append(row)
    fresh_keys = {(r["size"], r["opt"], r["scenario"], r["a"], r["b"]) for r in fresh}
    cached = []
    for row in old.get("cached_ab", []):
        where = (row["size"], row["opt"], row["scenario"])
        if where in paired or where + (row["a"], row["b"]) in fresh_keys:
            continue
        if where in retimed:
            row = row | {"stale": "crux re-timed by a later run without a cached comparison"}
        cached.append(row)
    merged["cached_ab"] = [r for r in cached + fresh if (r["size"], r["opt"], r["scenario"]) in keys]
    merged["reruns"] = old.get("reruns", []) + [
        {name: new[name] for name in ("invocation", "started_utc", "finished_utc", "harness_sha256", "load",
                                      "settings", "lease_events", "tools")}
        | {"replaced": sorted(list(k) for k in replaced), "kept_old": sorted(list(k) for k in kept_old)}]
    if new["harness_sha256"] != old["harness_sha256"] or new["tools"] != old["tools"]:
        log("note: harness or tool versions differ from the merged file (each rerun records its own)")
    return merged


def default_owner():
    """Unique per run, so a Windows run and a WSL run never mistake each other's lease for their own;
    the `crux` prefix names the side (scripts/host_lease.py `side`)."""
    host = re.sub(r"[^A-Za-z0-9_.]", "_", platform.node() or "host")
    return f"crux-{sys.platform}-{host}-{os.getpid()}"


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


class CacheMiss(Exception):
    """The cached baseline cannot be used and nothing else can supply one (exit 2)."""


def needed_rows(args):
    """(size, opt, scenario) of every row this run asks for."""
    return [(size, opt, scenario) for size in args.sizes for opt in opts_for(size, args)
            for scenario in SCENARIOS if scenario in args.scenarios]


def plan_cache(args, tools, host, log=print):
    """--baseline-cache: (tools still to measure, {name: Resolution} of the cached ones). The crux baseline
    (--baseline-version) is cached as "crux-baseline"; a miss needs --baseline-crux (paired run, as before),
    else CacheMiss names the field. A twin (c, cpp) is cached by toolchain identity; a miss measures it."""
    if args.baseline_cache is None:
        return tools, {}
    index = bench_baselines.load_index(args.baseline_cache)
    key = bench_baselines.run_key(host, args.seed, gen_project.FORMAT_VERSION)
    needed = needed_rows(args)
    cached = {}
    if args.baseline_version and any(t.name == "crux" for t in tools):
        found = bench_baselines.resolve(index, "crux", key, needed, version=args.baseline_version)
        if found.hit:
            cached["crux-baseline"] = found
            for tool in tools:  # an explicit binary must be the cached release (it serves the near-budget reruns)
                if tool.name == "crux-baseline" and tool.version != found.identity:
                    raise CacheMiss(f"--baseline-crux is {tool.version!r}, cached baseline "
                                    f"{args.baseline_version} is {found.identity!r} (field: identity)")
        elif not args.baseline_crux:
            raise CacheMiss(f"baseline cache miss ({', '.join(found.fields)}): {found.why}; pass --baseline-crux "
                            "to measure the baseline paired")
        else:
            log(f"baseline cache miss ({', '.join(found.fields)}): {found.why}; measuring --baseline-crux paired")
    for tool in tools:
        if tool.name in ("c", "cpp") and tool.status != "unavailable":
            found = bench_baselines.resolve(index, tool.name, key, needed, identity=tool.version)
            if found.hit:
                cached[tool.name] = found
            else:
                log(f"cache miss {tool.name} ({', '.join(found.fields)}): {found.why}; measuring it")
    return [t for t in tools if t.name not in cached], cached


def baseline_binary(version, index_path=None):
    """crux of release `version` (index commit; built once into the baselines dir) for a live paired run."""
    index = bench_baselines.load_index(index_path or bench_baselines.DEFAULT_INDEX)
    entries = [e for e in index["entries"] if e["tool"] == "crux" and e.get("version") == version]
    if not entries:
        raise bench_baselines.BaselineError(f"no crux entry for version {version} in the baseline index")
    return bench_baselines.ensure_baseline_binary(entries[0])


def rerun_argv(args, size, opt, scenarios, out, baseline):
    """main() arguments of one near-budget paired rerun (D93): crux against the baseline binary, NEAR_SAMPLES
    samples, merged into `out` with --update. No cache and no budgets (no further rerun)."""
    argv = ["--crux", str(args.crux), "--baseline-crux", str(baseline), "--work", str(args.work), "--out", str(out),
            "--update", "--label", args.label, "--seed", str(args.seed), "--order-seed", str(args.order_seed),
            "--sizes", size, "--opts", opt, "--opts-1m", opt, "--scenarios", ",".join(scenarios), "--tools", "crux",
            "--shape", args.shape, "--command", args.command,
            "--samples", str(bench_baselines.NEAR_SAMPLES), "--samples-1m", str(bench_baselines.NEAR_SAMPLES),
            "--quiet-cpu", str(args.quiet_cpu), "--lease-minutes", str(args.lease_minutes),
            "--lease-margin", str(args.lease_margin), "--lease-poll", str(args.lease_poll)]
    for flag, value in (("--timeout", args.timeout), ("--wait-idle", args.wait_idle), ("--max-wait", args.max_wait),
                        ("--lease", args.lease), ("--lease-owner", args.lease_owner if args.lease else None)):
        if value is not None:
            argv += [flag, str(value)]
    if args.allow_no_windows_load:
        argv.append("--allow-no-windows-load")
    if args.keep_work:
        argv.append("--keep-work")
    if args.crux_counters:
        argv.append("--crux-counters")
    argv += [f"--crux-env={item}" for item in args.crux_env]
    argv += [f"--crux-arg={item}" for item in args.crux_arg]
    argv += [f"--baseline-crux-arg={item}" for item in args.baseline_crux_arg]
    return argv


def near_budget_reruns(args, near, out, baseline, log=print):
    """Re-run the near-budget rows paired against `baseline`, one (size, opt) block at a time; 0 or main's rc."""
    groups = {}
    for row in near:
        groups.setdefault((row["size"], row["opt"]), []).append(row["scenario"])
    for (size, opt), scenarios in groups.items():
        log(f"near-budget rerun {size} {opt} {','.join(scenarios)}: {bench_baselines.NEAR_SAMPLES} samples paired "
            f"against {baseline}")
        code = main(rerun_argv(args, size, opt, scenarios, out, baseline))
        if code:
            return code
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--crux", type=Path, required=True, help="crux executable (cruxc beside it)")
    parser.add_argument("--baseline-crux", type=Path, help="A/B: baseline crux (cruxc beside it)")
    parser.add_argument("--crux-counters", action="store_true",
                        help="include --timings counters for each live Crux build sample, including a live baseline. "
                             "Requires --command build. "
                             "Writing the report is part of the measured time.")
    parser.add_argument("--baseline-cache", nargs="?", type=Path, const=bench_baselines.DEFAULT_INDEX, metavar="INDEX",
                        help="reference rows from committed result JSONs through this index instead of measuring "
                             "them (D92; default index benchmarks/performance/baselines.json): the crux baseline "
                             "named by --baseline-version and the C / C++ twins (by toolchain identity). A miss "
                             "measures the twin; a baseline miss needs --baseline-crux, else exit 2 naming the field")
    parser.add_argument("--baseline-version", metavar="V",
                        help="crux baseline release taken from the cache (index `version`, e.g. 0.3.13); implies "
                             "--baseline-cache")
    parser.add_argument("--budgets", nargs="?", type=Path, const=bench_baselines.DEFAULT_BUDGETS, metavar="FILE",
                        help="benchmarks/budgets.json: rows whose candidate median is >= (1 - --near-budget) x "
                             "budget are re-run paired against the baseline binary (7 samples) and merged (D93); "
                             "needs --baseline-version or --baseline-crux")
    parser.add_argument("--near-budget", type=float, default=bench_baselines.NEAR_BUDGET, metavar="FRACTION",
                        help="with --budgets: rerun rows within this fraction of the budget (default 0.05)")
    parser.add_argument("--crux-env", action="append", default=[], metavar="NAME=VALUE",
                        help="environment for --crux builds only, not the baseline (test hook, e.g. "
                             "CRUX_INTERNAL_SLOW_LLVM_IR_MS; recorded in tools.crux.extra_env)")
    parser.add_argument("--crux-arg", action="append", default=[], metavar="ARG",
                        help="extra `crux build` argument for --crux builds only, not the baseline "
                             "(repeatable, e.g. --crux-arg=-j --crux-arg=1)")
    parser.add_argument("--baseline-crux-arg", action="append", default=[], metavar="ARG",
                        help="extra `crux build` argument for --baseline-crux builds only (repeatable)")
    parser.add_argument("--debug", metavar="BASE,CANDIDATE",
                        help="H1.4 debug A/B: baseline side builds with --debug=BASE, crux side with "
                             "--debug=CANDIDATE (none|lines|full); --baseline-crux defaults to --crux")
    parser.add_argument("--work", type=Path, required=True, help="scratch directory (projects, build dirs)")
    parser.add_argument("--out", type=Path, help="result JSON (default benchmarks/performance/<date>/...)")
    parser.add_argument("--label", default="baseline")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--sizes", help="default 10k,100k (vortex shape: vortex)")
    parser.add_argument("--shape", choices=gen_project.SHAPES, default="classic",
                        help="generated project (vortex: scripts/gen_vortex.py, twins crux + cpp)")
    parser.add_argument("--command", choices=("build", "test"), default="build",
                        help="test (vortex only): time `crux test` / the C++ app_tests target"),
    parser.add_argument("--opts", default="O0,O2")
    parser.add_argument("--opts-1m", default="O0", help="opt levels at 1M (default O0: D88, 1M O2 only on request)")
    parser.add_argument("--jobs", type=int, help="ninja -j for the C / C++ twins (default: this process's CPUs = "
                                                 "crux's default worker count)")
    parser.add_argument("--scenarios", help="default: every scenario of the shape")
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
                        help="before each sample wait until no other build tool runs and busy CPU <= PCT %% "
                             "(Windows LoadPercentage / Linux /proc/stat over 1 s)")
    parser.add_argument("--max-wait", type=float, metavar="S",
                        help="with --wait-idle: wait at most S seconds per sample, then run it flagged contended "
                             "(default: wait as long as it takes)")
    parser.add_argument("--allow-no-windows-load", action="store_true",
                        help="under WSL with --wait-idle: carry on when the Windows CPU / process load cannot be "
                             "read (default: exit 2; without --wait-idle it is recorded as null)")
    parser.add_argument("--quiet-cpu", type=float, default=25.0, metavar="PCT",
                        help="CPU load above which a load sample counts as contended (default 25)")
    parser.add_argument("--check", action="store_true",
                        help="exit 1 unless every result of an available tool has status ok")
    parser.add_argument("--clock", choices=("wall", "cpu"), default="wall",
                        help="cpu (D194): the verdict is the paired CPU-time ratio of crux vs a live baseline in "
                             "the same window (--baseline-crux, or --baseline-version's binary, built once from "
                             "the index commit); no reference cache, no near-budget rerun (budgets are wall), "
                             "no host lease needed. wall (default): as before")
    parser.add_argument("--max-cpu-ratio", type=float, metavar="R",
                        help="with --clock cpu --check: exit 1 when a crux row's paired CPU-time ratio is above R "
                             "(and the CPU medians differ by >= --cpu-floor-ms) or missing")
    parser.add_argument("--cpu-floor-ms", type=float, default=CPU_FLOOR_MS, metavar="MS",
                        help=f"with --max-cpu-ratio: ignore a ratio whose CPU medians differ by less (default "
                             f"{CPU_FLOOR_MS:g})")
    parser.add_argument("--keep-work", action="store_true", help="keep generated projects and build dirs")
    parser.add_argument("--lease", type=Path, metavar="PATH",
                        help="shared host lease file (scripts/host_lease.py): wait for it and hold it per "
                             "(size, opt) block; renewed before a sample unless another owner waits")
    parser.add_argument("--lease-owner", default=default_owner(),
                        help="lease owner, unique per run (default crux-<platform>-<host>-<pid>)")
    parser.add_argument("--lease-minutes", type=float, default=60.0, help="lease length (max 60)")
    parser.add_argument("--lease-margin", type=float, default=10.0, metavar="MIN",
                        help="before every build, renew when the lease ends within MIN minutes (default 10 >= "
                             "1.5x the longest single build seen, 1M O2 crux ~5.2 min); at a sample boundary "
                             "(after the idle gate) also when it ends before 1.5x the longest sample + restore "
                             "measured so far; yield only there")
    parser.add_argument("--lease-poll", type=float, default=60.0, help="seconds between lease checks")
    parser.add_argument("--update", action="store_true",
                        help="merge into an existing --out file: results of this run replace the same "
                             "(size, opt, scenario, tool) rows; the run is logged under 'reruns'. Refused "
                             "if seed or generator format differ")
    parser.add_argument("--allow-downgrade", action="store_true",
                        help="with --update: let unavailable / skipped rows replace ok ones")
    args = parser.parse_args(argv)
    if hasattr(signal, "SIGTERM"):
        # Default SIGTERM skips `finally`; raise instead so a killed run still drops its host lease.
        signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(128 + signum))
    vortex = args.shape == "vortex"
    args.sizes = (args.sizes or ("vortex" if vortex else "10k,100k")).split(",")
    tests = args.command == "test"
    args.scenarios = args.scenarios or ",".join(s for s in SCENARIOS if tests or s != "test-body")
    args.opts = args.opts.split(",")
    args.opts_1m = args.opts_1m.split(",")
    args.scenarios = args.scenarios.split(",")
    selected = args.tools.split(",")
    if args.crux_counters and tests:
        parser.error("--crux-counters requires --command build")
    if args.crux_counters and "--timings" in args.crux_arg + args.baseline_crux_arg:
        parser.error("--crux-counters supplies its own --timings path")
    if args.command == "test" and not vortex:
        parser.error("--command test needs --shape vortex (the classic project has no tests)")
    if "test-body" in args.scenarios and not tests:
        parser.error("scenario test-body needs --command test (a build-only run never compiles the tests)")
    sizes = ("vortex",) if vortex else gen_project.SIZES
    for value, allowed, name in ((args.sizes, sizes, "size"), (args.opts, ("O0", "O1", "O2"), "opt"),
                                 (args.opts_1m, ("O0", "O1", "O2"), "opt"),
                                 (args.scenarios, SCENARIOS, "scenario"), (selected, TOOLS, "tool")):
        bad = [v for v in value if v not in allowed]
        if bad:
            parser.error(f"unknown {name}: {', '.join(bad)}")
    if args.samples < 1 or args.samples_1m < 1:
        parser.error("samples must be >= 1")
    if args.jobs is None:
        args.jobs = process_cpus()
    elif args.jobs < 1:
        parser.error("--jobs must be >= 1")
    if args.debug is not None:
        levels = args.debug.split(",")
        if len(levels) != 2 or any(level not in ("none", "lines", "full") for level in levels):
            parser.error("--debug needs BASE,CANDIDATE levels from none|lines|full (e.g. none,full)")
        # H1.4: the same binary on both sides unless a baseline is named; one level per side.
        args.baseline_crux = args.baseline_crux or args.crux
        args.baseline_crux_arg.append(f"--debug={levels[0]}")
        args.crux_arg.append(f"--debug={levels[1]}")
    explicit_cache = args.baseline_cache is not None
    if args.baseline_version and args.baseline_cache is None:
        args.baseline_cache = bench_baselines.DEFAULT_INDEX
    if not 0 <= args.near_budget < 1:
        parser.error("--near-budget must be in [0, 1)")
    if args.budgets is not None and not (args.baseline_version or args.baseline_crux):
        parser.error("--budgets needs --baseline-version or --baseline-crux (near-budget rows are re-run paired)")
    if args.clock == "cpu":
        if args.budgets is not None:
            parser.error("--budgets is a wall claim: run it with --clock wall")
        if explicit_cache:
            parser.error("--baseline-cache is a wall claim (rows from another window): --clock cpu pairs live")
        if not (args.baseline_version or args.baseline_crux):
            parser.error("--clock cpu needs --baseline-crux or --baseline-version (a live paired baseline)")
        args.baseline_cache = None  # implied by --baseline-version; cached rows are never paired
    elif args.max_cpu_ratio is not None:
        parser.error("--max-cpu-ratio needs --clock cpu")
    if args.max_cpu_ratio is not None and args.max_cpu_ratio < 1:
        parser.error("--max-cpu-ratio must be >= 1")
    crux_env = {}
    for item in args.crux_env:
        name, sep, value = item.partition("=")
        if not sep or not name:
            parser.error(f"--crux-env needs NAME=VALUE, got {item!r}")
        crux_env[name] = value
    sys.setrecursionlimit(10_000)
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    started = datetime.datetime.now(datetime.timezone.utc)
    harness = sha256(Path(__file__))  # at start: the script may be edited while a long run goes on
    if args.clock == "cpu" and not args.baseline_crux:
        try:
            args.baseline_crux = baseline_binary(args.baseline_version)
        except (bench_baselines.BaselineError, OSError, ValueError) as error:
            print(f"error: --clock cpu baseline {args.baseline_version}: {error}", file=sys.stderr)
            return 2

    clang = find_clang(args.clang)
    ninja = find_ninja(args.ninja)
    include, lib = paths_arg(args.include), paths_arg(args.lib)
    makers = {
        "crux": lambda: [Crux("crux", args.crux, crux_env, args.crux_arg, record_counters=args.crux_counters)] + (
            [Crux("crux-baseline", args.baseline_crux, extra_args=args.baseline_crux_arg,
                  record_counters=args.crux_counters)] if args.baseline_crux else []),
        "c": lambda: [Ninja("c", clang, ninja, "c11", include, lib, args.jobs)],
        "cpp": lambda: [Ninja("cpp", cxx_for(clang), ninja, "c++20", include, lib, args.jobs)],
        "rust": lambda: [Cargo("rust", args.cargo)],
        "go": lambda: [Go("go", args.go, args.work)],
        "c3": lambda: [C3("c3", args.c3c)],
    }
    tools = [tool for name in TOOLS if name in selected for tool in makers[name]()]
    for tool in tools:
        tool.tests = args.command == "test"
        if vortex and tool.twin not in VORTEX_TOOLS and tool.status != "unavailable":
            tool.unavailable(f"no {tool.twin} twin of the vortex shape")
    for tool in tools:
        print(f"{tool.name}: {tool.status} {tool.version or tool.reason}", flush=True)

    preflight_windows_load(args)
    host = host_info()
    try:
        budgets = bench_baselines.load_budgets(args.budgets) if args.budgets is not None else None
        tools, cached = plan_cache(args, tools, host)
    except (CacheMiss, bench_baselines.BaselineError, OSError, ValueError, KeyError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    loads, results, generator = [], [], {"format_version": gen_project.FORMAT_VERSION}
    bench = Bench(args, tools)
    rng = random.Random(args.order_seed)
    for size in args.sizes:
        print(f"generating {size}", flush=True)
        base, info = make_project(args, size)
        generator[size] = {"lines": info["crux"]["lines"], "bytes": info["crux"]["bytes"],
                           "modules": info["shape"]["modules"], "packages": info["shape"]["packages"],
                           "functions": info["shape"]["functions"], "expected_exit": info["expected_exit"]}
        if "vortex_format" in info:
            generator[size] |= {"vortex_format": info["vortex_format"], "test_lines": info["crux"]["test_lines"],
                                "tests": info["tests"], "app_tests": info["app_tests"]}
        dirs = {}
        for tool in tools:
            dirs[tool.name] = args.work / size / tool.name
            if tool.status != "unavailable":
                write_files(dirs[tool.name], base, tool.twin)
        samples = args.samples_1m if size == "1M" else args.samples
        for opt in opts_for(size, args):
            bench.take_lease(f"crux build benchmark {size} {opt} ({args.label})")
            try:
                load = gate(args)
                loads.append({"when": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                              "size": size, "opt": opt} | load)
                print(f"block {size} {opt} ({samples} samples) load {load}", flush=True)
                run_block(bench, size, opt, base, info, dirs, rng, results, samples)
            finally:
                bench.drop_lease()
        del base
        if not args.keep_work:
            remove(args.work / size)
    loads.append({"when": "end"} | host_load())

    needed = needed_rows(args)
    for name, found in cached.items():
        results += bench_baselines.cached_rows(found, name, needed)
    ab = pair_ratios(results, "crux", "crux-baseline") if args.baseline_crux else []
    cab = bench_baselines.cached_ab(results)
    document = {
        "schema_version": SCHEMA, "label": args.label, "invocation": sys.argv if argv is None else [sys.argv[0], *argv],
        "started_utc": started.isoformat(timespec="seconds"),
        "finished_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "harness_sha256": harness, "host": host, "load": loads,
        "settings": {"seed": args.seed, "sizes": args.sizes, "opts": args.opts, "opts_1m": args.opts_1m,
                     "shape": args.shape, "command": args.command,
                     "jobs": args.jobs, "scenarios": args.scenarios, "samples": args.samples, "samples_1m": args.samples_1m, "order_seed": args.order_seed,
                     "timeout_s": args.timeout, "wait_idle": args.wait_idle, "max_wait_s": args.max_wait,
                     "quiet_cpu": args.quiet_cpu, "lease": str(args.lease) if args.lease else None,
                     "measure_version": bench_baselines.MEASURE_VERSION,
                     "baseline_cache": str(args.baseline_cache) if args.baseline_cache else None,
                     "baseline_version": args.baseline_version,
                     "budgets": str(args.budgets) if args.budgets is not None else None,
                     "near_budget": args.near_budget if args.budgets is not None else None,
                     "clock": args.clock, "max_cpu_ratio": args.max_cpu_ratio,
                     "cpu_floor_ms": args.cpu_floor_ms if args.max_cpu_ratio is not None else None,
                     "cpu_method": CPU_METHOD},
        "lease_events": bench.lease_events,
        "contended": [[r["size"], r["opt"], r["scenario"], r["tool"]] for r in results
                      if r.get("contended") and "cached_from" not in r],
        "generator": generator,
        "tools": {t.name: t.describe() for t in tools} | {
            name: {"status": "cached", "reason": None, "version": found.identity,
                   "cached_from": sorted({e["source"] for e in found.entries})} for name, found in cached.items()},
        "results": results, "ab": ab, "cached_ab": cab,
    }
    out = args.out or (ROOT / "benchmarks" / "performance" / started.strftime("%Y-%m-%d") /
                       f"{host['os']}-builds-{args.label}.json")
    out.parent.mkdir(parents=True, exist_ok=True)
    if args.update and out.exists():
        try:
            document = merge(json.loads(out.read_text()), document, allow_downgrade=args.allow_downgrade)
        except MergeError as error:
            fallback = out.with_name(out.stem + f"-unmerged-{started.strftime('%H%M%S')}.json")
            fallback.write_text(json.dumps(document, indent=1) + "\n")
            print(f"error: {error}; this run written to {fallback}")
            return 2
    out.write_text(json.dumps(document, indent=1) + "\n")
    print(f"wrote {out}")
    if document["contended"]:
        print(f"WARNING: {len(document['contended'])} results ran on a contended host (see 'contended')")
    for row in ab:
        print(f"A/B {row['size']} {row['opt']} {row['scenario']}: ratio {row['ratio_median']}")
    for row in cab:
        print(f"cached A/B {row['size']} {row['opt']} {row['scenario']} vs {row['b']}: ratio {row['ratio_median']}")
    if not args.keep_work:
        for path in args.work.glob("go-std*"):
            remove(path)
    near = bench_baselines.near_rows(results, budgets, args.near_budget) if budgets is not None else []
    if near:
        for row in near:
            print(f"near budget {row['size']} {row['opt']} {row['scenario']}: {row['median_ms']:.0f} ms of "
                  f"{row['budget_ms']} ms")
        try:
            baseline = args.baseline_crux or bench_baselines.ensure_baseline_binary(
                cached["crux-baseline"].entries[0])
        except (bench_baselines.BaselineError, KeyError, OSError) as error:
            print(f"error: near-budget rerun needs a baseline binary: {error}", file=sys.stderr)
            return 2
        code = near_budget_reruns(args, near, out, baseline)
        if code:
            return code
        document = json.loads(out.read_text())  # the merged file: rerun rows replaced the unpaired ones
        results = document["results"]
        for row in near:
            measured = [r for r in results if (r["size"], r["opt"], r["scenario"]) == (row["size"], row["opt"],
                        row["scenario"]) and r["tool"] == "crux"]
            pair = [r for r in document["ab"] if (r["size"], r["opt"], r["scenario"]) == (row["size"], row["opt"],
                    row["scenario"])]
            if measured and measured[0]["median_ms"] is not None:
                ratio = pair[-1]["ratio_median"] if pair else None
                print(f"rerun {row['size']} {row['opt']} {row['scenario']}: crux {measured[0]['median_ms']:.0f} ms "
                      f"(budget {row['budget_ms']}), paired ratio {ratio}")
    if args.check:
        bad = [r for r in results if r["status"] not in ("ok", "unavailable")]
        if args.lease and (host_lease.read(args.lease) or {}).get("owner") == args.lease_owner:
            print(f"FAIL lease {args.lease} still held after the run")
            return 1
        if args.lease and not any(e["event"] == "acquired" for e in bench.lease_events):
            print("FAIL --lease given but no lease was taken")
            return 1
        for record in bad:
            print(f"FAIL {record['size']} {record['opt']} {record['scenario']} {record['tool']}: "
                  f"{record['status']} {record['errors']}")
        slow = []
        if args.max_cpu_ratio is not None:
            slow, notes = cpu_verdict(document, args.max_cpu_ratio, args.cpu_floor_ms)
            for line in notes:
                print(f"  {line}")
            for line in slow:
                print(f"FAIL {line}")
            if not slow:
                print(f"CPU-time verdict: every crux / crux-baseline ratio <= {args.max_cpu_ratio}")
        return 1 if bad or slow else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
