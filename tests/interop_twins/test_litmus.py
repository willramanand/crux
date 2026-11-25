"""ctest litmus (H4.4, memory-model.md `### G. Litmus plan (H4.4)`; R8.2 slice 2 rerun on Crux threads).

Usage: python -I tests/interop_twins/test_litmus.py <cruxc> <work_dir>

Classic litmus shapes over `static` `Atomic<u32>` cells, run on real threads, outcome histogram per
test. Forbidden outcomes must never appear:

| test | orders | threads | forbidden |
| --- | --- | --- | --- |
| MP   | release / acquire | 2 | reader sees flag = 1, data = 0 |
| SB   | seq_cst | 2 | both loads 0 |
| LB   | release / acquire | 2 | both loads 1 |
| CoRR | relaxed | 2 | second read older than the first (1 then 0) |
| IRIW | seq_cst | 4 | readers disagree on the order of the two independent stores |

Sensitivity control (harness-blind check): SB with release / acquire is allowed to show both loads
0 (store buffering) and must do so at least once on x86-64; a harness that never shows it cannot
see reorderings at all, so the run fails. A blind run is rerun up to CONTROL_RETRIES times (all
checks again); still blind on a host with < 2 CPUs -> skip with a message (threads never overlap).
The C driver's hook CRUX_LITMUS_FAIL_THREAD=<n> fakes a failed start of worker n (part 1b).

Two harnesses share the Crux bodies (`export C fn`):
1. C twin (H4.4): a clang-compiled C driver starts the threads (CreateThread / pthread), a
   sense-reversing spin barrier per round, small per-thread jitter, and calls the Crux bodies.
   O2 (`--release`) at ROUNDS, O0 at ROUNDS / 10.
2. Crux threads (R8.2 slice 2): the same loop written in Crux over `thread::scope`. Linux with a
   captured TSan runtime also builds it with `--sanitize=thread` (fewer rounds; TSan must report
   nothing; TSan serializes enough that the control is not required there).

Time limit: every test stops after LITMUS_MS (default 10000 ms) or when the stop file (env
CRUX_LITMUS_STOP, default <work>/STOP) exists; the histogram then covers the rounds done, which
must reach MIN_ROUNDS. Env CRUX_LITMUS_ROUNDS overrides ROUNDS.
"""
import json
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
ROUNDS = int(os.environ.get("CRUX_LITMUS_ROUNDS", "1000000"))
LITMUS_MS = int(os.environ.get("CRUX_LITMUS_MS", "10000"))
MIN_ROUNDS = 20000
CONTROL_RETRIES = 2
X86 = platform.machine().lower() in ("amd64", "x86_64")

# name, threads, forbidden outcome codes, control (must be seen at least once on x86-64)
TESTS = [
    ("MP", 2, {1}, None),
    ("SB", 2, {0}, None),
    ("LB", 2, {3}, None),
    ("CoRR", 2, {1}, None),
    ("IRIW", 4, {5}, None),
    ("SB-relacq-control", 2, set(), 0),
]

# Each body returns its read bits already shifted; the outcome is the OR over threads (< 16).
BODIES = """
static X: Atomic<u32> = Atomic.new(0);
static Y: Atomic<u32> = Atomic.new(0);

export C fn litmus_reset() {
    X.store_explicit(0, .relaxed);
    Y.store_explicit(0, .relaxed);
}

// MP: data relaxed, flag release / acquire. Forbidden: flag 1, data 0 (code 1).
export C fn mp_t0(): u32 {
    X.store_explicit(1, .relaxed);
    Y.store_explicit(1, .release);
    return 0;
}
export C fn mp_t1(): u32 {
    let flag = Y.load_explicit(.acquire);
    let data = X.load_explicit(.relaxed);
    return flag | (data << 1);
}

// SB seq_cst. Forbidden: both 0 (code 0).
export C fn sb_t0(): u32 {
    X.store(1);
    return Y.load();
}
export C fn sb_t1(): u32 {
    Y.store(1);
    return X.load() << 1;
}

// LB release / acquire. Forbidden: both 1 (code 3).
export C fn lb_t0(): u32 {
    let r = X.load_explicit(.acquire);
    Y.store_explicit(1, .release);
    return r;
}
export C fn lb_t1(): u32 {
    let r = Y.load_explicit(.acquire);
    X.store_explicit(1, .release);
    return r << 1;
}

// CoRR relaxed. Forbidden: first read 1, second 0 (code 1).
export C fn corr_t0(): u32 {
    X.store_explicit(1, .relaxed);
    return 0;
}
export C fn corr_t1(): u32 {
    let a = X.load_explicit(.relaxed);
    let b = X.load_explicit(.relaxed);
    return a | (b << 1);
}

// IRIW seq_cst. Forbidden: reader 2 sees X then not Y, reader 3 sees Y then not X (code 5).
export C fn iriw_t0(): u32 {
    X.store(1);
    return 0;
}
export C fn iriw_t1(): u32 {
    Y.store(1);
    return 0;
}
export C fn iriw_t2(): u32 {
    let a = X.load();
    let b = Y.load();
    return a | (b << 1);
}
export C fn iriw_t3(): u32 {
    let c = Y.load();
    let d = X.load();
    return (c << 2) | (d << 3);
}

// Control: SB with release / acquire may show both 0 (store buffering).
export C fn sbra_t0(): u32 {
    X.store_explicit(1, .release);
    return Y.load_explicit(.acquire);
}
export C fn sbra_t1(): u32 {
    Y.store_explicit(1, .release);
    return X.load_explicit(.acquire) << 1;
}
"""

C_SOURCE = r"""
#include <stdatomic.h>
#include <stdint.h>
#ifdef _WIN32
/* kernel32 prototypes (no Windows SDK headers needed; Crux links kernel32). */
typedef void *HANDLE;
typedef unsigned long DWORD;
typedef void *LPVOID;
#define WINAPI __stdcall
#define INFINITE 0xFFFFFFFFul
__declspec(dllimport) HANDLE WINAPI CreateThread(void *, unsigned long long,
                                                 DWORD(WINAPI *)(LPVOID), LPVOID, DWORD, DWORD *);
__declspec(dllimport) DWORD WINAPI WaitForSingleObject(HANDLE, DWORD);
__declspec(dllimport) int WINAPI CloseHandle(HANDLE);
__declspec(dllimport) int WINAPI SwitchToThread(void);
__declspec(dllimport) unsigned long long WINAPI GetTickCount64(void);
__declspec(dllimport) DWORD WINAPI GetFileAttributesA(const char *);
__declspec(dllimport) DWORD WINAPI GetEnvironmentVariableA(const char *, char *, DWORD);
static void yield_cpu(void) { SwitchToThread(); }
static uint64_t now_ms(void) { return GetTickCount64(); }
static int file_exists(const char *p) { return GetFileAttributesA(p) != 0xFFFFFFFFul; }
static int env_get(const char *name, char *out, DWORD size) {
    DWORD n = GetEnvironmentVariableA(name, out, size);
    return n > 0 && n < size;
}
#else
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static void yield_cpu(void) { sched_yield(); }
static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static int file_exists(const char *p) { return access(p, F_OK) == 0; }
static int env_get(const char *name, char *out, unsigned long size) {
    const char *v = getenv(name);
    if (!v || strlen(v) + 1 > size) return 0;
    memcpy(out, v, strlen(v) + 1);
    return 1;
}
#endif

typedef uint32_t (*body_fn)(void);
extern void litmus_reset(void);
extern uint32_t mp_t0(void), mp_t1(void), sb_t0(void), sb_t1(void), lb_t0(void), lb_t1(void);
extern uint32_t corr_t0(void), corr_t1(void), iriw_t0(void), iriw_t1(void), iriw_t2(void),
    iriw_t3(void), sbra_t0(void), sbra_t1(void);

static const struct { uint32_t threads; body_fn body[4]; } tests[] = {
    {2, {mp_t0, mp_t1}},
    {2, {sb_t0, sb_t1}},
    {2, {lb_t0, lb_t1}},
    {2, {corr_t0, corr_t1}},
    {4, {iriw_t0, iriw_t1, iriw_t2, iriw_t3}},
    {2, {sbra_t0, sbra_t1}},
};

static _Atomic uint32_t arrived;
static _Atomic uint32_t sense;
static _Atomic uint32_t quit;
static uint32_t nthreads;
static uint32_t current;
static uint32_t result[4];
static uint64_t hist[16];
static volatile uint32_t sink;

static void barrier(uint32_t *local) {
    uint32_t s = *local ^ 1u;
    *local = s;
    if (atomic_fetch_add(&arrived, 1) == nthreads - 1) {
        atomic_store(&arrived, 0);
        atomic_store(&sense, s);
        return;
    }
    unsigned spins = 0;
    while (atomic_load_explicit(&sense, memory_order_acquire) != s) {
        if (++spins > 4096) {
            yield_cpu();
            spins = 0;
        }
    }
}

/* Small per-thread delay that changes every round: shifts the threads' start against each other. */
static void jitter(uint64_t round, uint32_t tid) {
    uint32_t k = (uint32_t)((round * 7u + tid * 3u) % 8u);
    while (k--) sink = k;
}

static void worker_loop(uint32_t tid) {
    uint32_t local = 0;
    uint64_t round = 0;
    for (;;) {
        barrier(&local);
        if (atomic_load_explicit(&quit, memory_order_relaxed)) return;
        jitter(round, tid);
        result[tid] = tests[current].body[tid]();
        barrier(&local);
        round++;
    }
}

#ifdef _WIN32
static DWORD WINAPI run(LPVOID p) { worker_loop((uint32_t)(uintptr_t)p); return 0; }
#else
static void *run(void *p) { worker_loop((uint32_t)(uintptr_t)p); return 0; }
#endif

uint64_t litmus_count(uint32_t outcome) { return outcome < 16 ? hist[outcome] : 0; }

/* Runs test `which` for up to `rounds` rounds or `ms` milliseconds; returns the rounds done. */
uint64_t litmus_run(uint32_t which, uint64_t rounds, uint32_t ms) {
    char stop[1024];
    int has_stop = env_get("CRUX_LITMUS_STOP", stop, sizeof stop);
    current = which;
    nthreads = tests[which].threads;
    for (int i = 0; i < 16; i++) hist[i] = 0;
    atomic_store(&arrived, 0);
    atomic_store(&sense, 0);
    atomic_store(&quit, 0);
    litmus_reset();
#ifdef _WIN32
    HANDLE workers[4];
#else
    pthread_t workers[4];
#endif
    /* Test hook: CRUX_LITMUS_FAIL_THREAD=<digit> fakes a failed start of that worker. */
    char fail[4];
    uint32_t fail_at = env_get("CRUX_LITMUS_FAIL_THREAD", fail, sizeof fail) &&
                               fail[0] >= '1' && fail[0] <= '9'
                           ? (uint32_t)(fail[0] - '0')
                           : 0;
    uint32_t started = 1;
    for (; started < nthreads; started++) {
        if (started == fail_at) break;
#ifdef _WIN32
        workers[started] = CreateThread(0, 0, run, (LPVOID)(uintptr_t)started, 0, 0);
        if (!workers[started]) break;
#else
        if (pthread_create(&workers[started], 0, run, (void *)(uintptr_t)started) != 0) break;
#endif
    }
    if (started < nthreads) {
        /* A thread failed to start: the started workers wait in the first barrier (sense 1),
           which can never fill. Set quit, release that barrier, join them, report 0 rounds. */
        atomic_store(&quit, 1);
        atomic_store(&sense, 1);
        for (uint32_t t = 1; t < started; t++) {
#ifdef _WIN32
            WaitForSingleObject(workers[t], INFINITE);
            CloseHandle(workers[t]);
#else
            pthread_join(workers[t], 0);
#endif
        }
        return 0;
    }
    uint64_t start = now_ms();
    uint32_t local = 0;
    uint64_t done = 0;
    for (;;) {
        barrier(&local);
        if (atomic_load_explicit(&quit, memory_order_relaxed)) break;
        jitter(done, 0);
        result[0] = tests[which].body[0]();
        barrier(&local);
        uint32_t outcome = 0;
        for (uint32_t t = 0; t < nthreads; t++) outcome |= result[t];
        hist[outcome & 15u]++;
        litmus_reset();
        done++;
        if (done >= rounds) atomic_store(&quit, 1);
        else if ((done & 1023u) == 0 &&
                 (now_ms() - start >= ms || (has_stop && file_exists(stop))))
            atomic_store(&quit, 1);
    }
    for (uint32_t t = 1; t < nthreads; t++) {
#ifdef _WIN32
        WaitForSingleObject(workers[t], INFINITE);
        CloseHandle(workers[t]);
#else
        pthread_join(workers[t], 0);
#endif
    }
    return done;
}
"""

C_TWIN_SOURCE = """module app;
import std::atomic::Atomic;
import std::io;
extern C fn litmus_run(which: u32, rounds: u64, ms: u32): u64;
extern C fn litmus_count(outcome: u32): u64;
""" + BODIES + """
fn run(rounds: u64) fails io::Error {
    var t: u32 = 0;
    while (t < TESTS) {
        var done: u64 = 0;
        unsafe { done = litmus_run(t, rounds, LIMIT_MS); }
        try io::println($"test {t} rounds {done}");
        var o: u32 = 0;
        while (o < 16) {
            var c: u64 = 0;
            unsafe { c = litmus_count(o); }
            if (c != 0) {
                try io::println($"outcome {t} {o} {c}");
            }
            o += 1;
        }
        t += 1;
    }
    return ok();
}

fn main(): i32 {
    match run(ROUNDS) {
        ok() => { return 0; },
        err(e) => { return 1; },
    }
}
"""

# The same loop on Crux threads: thread::scope workers, a sense-reversing barrier over statics, a
# watchdog thread for the time limit and the stop file.
CRUX_THREADS_SOURCE = """module app;
import std::atomic::Atomic;
import std::fs;
import std::io;
import std::path::PathView;
import std::thread;
import std::time::Duration;
""" + BODIES + """
static ARRIVED: Atomic<u32> = Atomic.new(0);
static SENSE: Atomic<u32> = Atomic.new(0);
static QUIT: Atomic<u32> = Atomic.new(0);
static EXPIRED: Atomic<u32> = Atomic.new(0);
static FINISHED: Atomic<u32> = Atomic.new(0);
static NEXT_ID: Atomic<u32> = Atomic.new(1);
static THREADS: Atomic<u32> = Atomic.new(2);
static CURRENT: Atomic<u32> = Atomic.new(0);
static R0: Atomic<u32> = Atomic.new(0);
static R1: Atomic<u32> = Atomic.new(0);
static R2: Atomic<u32> = Atomic.new(0);
static R3: Atomic<u32> = Atomic.new(0);
static SINK: Atomic<u32> = Atomic.new(0);

fn body(test: u32, tid: u32): u32 {
    if (test == 0) { if (tid == 0) { return mp_t0(); } return mp_t1(); }
    if (test == 1) { if (tid == 0) { return sb_t0(); } return sb_t1(); }
    if (test == 2) { if (tid == 0) { return lb_t0(); } return lb_t1(); }
    if (test == 3) { if (tid == 0) { return corr_t0(); } return corr_t1(); }
    if (test == 4) {
        if (tid == 0) { return iriw_t0(); }
        if (tid == 1) { return iriw_t1(); }
        if (tid == 2) { return iriw_t2(); }
        return iriw_t3();
    }
    if (tid == 0) { return sbra_t0(); }
    return sbra_t1();
}

fn put(tid: u32, v: u32) {
    if (tid == 0) { R0.store_explicit(v, .relaxed); return; }
    if (tid == 1) { R1.store_explicit(v, .relaxed); return; }
    if (tid == 2) { R2.store_explicit(v, .relaxed); return; }
    R3.store_explicit(v, .relaxed);
}

fn barrier(local: &mut u32) {
    let s = *local ^ 1;
    *local = s;
    if (ARRIVED.fetch_add_wrapping(1) == THREADS.load_explicit(.relaxed) - 1) {
        ARRIVED.store(0);
        SENSE.store(s);
        return;
    }
    var spins: u32 = 0;
    while (SENSE.load_explicit(.acquire) != s) {
        spins += 1;
        if (spins > 4096) {
            thread::yield_now();
            spins = 0;
        }
    }
}

fn jitter(round: u64, tid: u32) {
    var k = ((round * 7 + (tid as u64) * 3) % 8) as u32;
    while (k > 0) {
        k -= 1;
        SINK.store_explicit(k, .relaxed);
    }
}

fn worker() {
    let tid = NEXT_ID.fetch_add_wrapping(1);
    var local: u32 = 0;
    var round: u64 = 0;
    while (true) {
        barrier(&mut local);
        if (QUIT.load_explicit(.relaxed) != 0) { return; }
        jitter(round, tid);
        put(tid, body(CURRENT.load_explicit(.relaxed), tid));
        barrier(&mut local);
        round += 1;
    }
}

fn stop_requested(): bool {
    match fs::exists(PathView.new("STOP_PATH".bytes())) {
        ok(yes) => { return yes; },
        err(e) => { return false; },
    }
}

// Sets EXPIRED after LIMIT_MS or once the stop file exists; ends when the test finished.
fn watchdog() {
    var waited: u64 = 0;
    while (FINISHED.load() == 0) {
        if (waited >= LIMIT_MS || stop_requested()) {
            EXPIRED.store(1);
            return;
        }
        thread::sleep(Duration.from_millis(20));
        waited += 20;
    }
}

struct Tally {
    done: u64;
    hist: u64[16];
}

fn main_loop(test: u32, rounds: u64): Tally {
    var local: u32 = 0;
    var done: u64 = 0;
    var hist: u64[16] = [0; 16];
    while (true) {
        barrier(&mut local);
        if (QUIT.load_explicit(.relaxed) != 0) { return Tally { done: done, hist: hist }; }
        jitter(done, 0);
        R0.store_explicit(body(test, 0), .relaxed);
        barrier(&mut local);
        let outcome = R0.load_explicit(.relaxed) | R1.load_explicit(.relaxed) |
            R2.load_explicit(.relaxed) | R3.load_explicit(.relaxed);
        hist[(outcome & 15) as usize] += 1;
        litmus_reset();
        R0.store_explicit(0, .relaxed);
        R1.store_explicit(0, .relaxed);
        R2.store_explicit(0, .relaxed);
        R3.store_explicit(0, .relaxed);
        done += 1;
        if (done >= rounds || EXPIRED.load_explicit(.relaxed) != 0) {
            QUIT.store(1);
        }
    }
    return Tally { done: done, hist: hist };
}

fn run_test(test: u32, threads: u32, rounds: u64): Tally {
    CURRENT.store(test);
    THREADS.store(threads);
    NEXT_ID.store(1);
    ARRIVED.store(0);
    SENSE.store(0);
    QUIT.store(0);
    EXPIRED.store(0);
    FINISHED.store(0);
    litmus_reset();
    return thread::scope(fn(s: &thread::Scope): Tally {
        let w = s.start(fn(): u32 { watchdog(); return 0; });
        let a = s.start(fn(): u32 { worker(); return 0; });
        if (threads == 4) {
            let b = s.start(fn(): u32 { worker(); return 0; });
            let c = s.start(fn(): u32 { worker(); return 0; });
        }
        let tally = main_loop(test, rounds);
        FINISHED.store(1);
        return tally;
    });
}

fn run(rounds: u64) fails io::Error {
    var t: u32 = 0;
    while (t < TESTS) {
        var threads: u32 = 2;
        if (t == 4) { threads = 4; }
        let tally = run_test(t, threads, rounds);
        try io::println($"test {t} rounds {tally.done}");
        var o: usize = 0;
        while (o < 16) {
            if (tally.hist[o] != 0) {
                try io::println($"outcome {t} {o} {tally.hist[o]}");
            }
            o += 1;
        }
        t += 1;
    }
    return ok();
}

fn main(): i32 {
    match run(ROUNDS) {
        ok() => { return 0; },
        err(e) => { return 1; },
    }
}
"""

failures = []


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
        return True
    failures.append(name)
    print(f"FAIL {name}")
    if detail:
        print(detail[-4000:])
    return False


def vendor(work, name, archive):
    lib = work / "vendor" / name
    lib.mkdir(parents=True)
    shutil.copy(archive, lib / archive.name)
    (lib / "ARCHIVES").write_text(archive.name + "\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")


def program(template, rounds, stop):
    # Pasted into a Crux "..." literal: escape the backslash first, then quote / CR / LF.
    stop_text = (str(stop).replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
                 .replace("\r", "\\r"))
    return (template.replace("TESTS", str(len(TESTS))).replace("LIMIT_MS", str(LITMUS_MS))
            .replace("ROUNDS", str(rounds)).replace("STOP_PATH", stop_text))


def parse(output):
    runs, hist = {}, {}
    for line in output.splitlines():
        m = re.fullmatch(r"test (\d+) rounds (\d+)", line.strip())
        if m:
            runs[int(m.group(1))] = int(m.group(2))
            hist.setdefault(int(m.group(1)), {})
            continue
        m = re.fullmatch(r"outcome (\d+) (\d+) (\d+)", line.strip())
        if m:
            hist.setdefault(int(m.group(1)), {})[int(m.group(2))] = int(m.group(3))
    return runs, hist


def check(label, output):
    """Checks rounds + forbidden outcomes; returns {test index: shown histogram} of the tests
    whose control outcome was not seen (the caller decides on reruns)."""
    runs, hist = parse(output)
    blind = {}
    for index, (name, _, forbidden, control) in enumerate(TESTS):
        done = runs.get(index, 0)
        seen = hist.get(index, {})
        shown = " ".join(f"{o:04b}:{c}" for o, c in sorted(seen.items()))
        print(f"     {label} {name}: rounds {done}  {shown}")
        expect(f"{label} {name} ran >= {MIN_ROUNDS} rounds", done >= MIN_ROUNDS, output)
        bad = sum(seen.get(o, 0) for o in forbidden)
        expect(f"{label} {name} forbidden outcomes 0", bad == 0, f"{bad} forbidden of {done}")
        if control is not None and seen.get(control, 0) == 0:
            blind[index] = shown
    return blind


def build(cruxc, work, source, label, flags, env, timeout=300):
    exe = work / f"{label}{EXE}"
    built = subprocess.run([str(cruxc), "build", str(source), "-o", str(exe),
                            "--cache-root", str(work / f"cache-{label}")] + flags,
                           capture_output=True, text=True, timeout=timeout, cwd=work, env=env)
    if not expect(f"{label} builds", built.returncode == 0, built.stdout + built.stderr):
        return None
    return exe


def run_once(exe, label, env):
    limit = len(TESTS) * (LITMUS_MS / 1000 + 20) + 60
    ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=limit, cwd=exe.parent,
                         env=env)
    ok = expect(f"{label} exits 0", ran.returncode == 0,
                f"exit {ran.returncode}\n{ran.stdout}\n{ran.stderr}")
    return ran, ok


def run(exe, label, need_control, env=None):
    ran, ok = run_once(exe, label, env)
    if not ok:
        return ran
    blind = check(label, ran.stdout)
    if not (need_control and X86) or not blind:
        return ran
    # The control needs two threads really running at once: a 1-CPU (or starved) host may never
    # interleave them. Rerun the whole program up to CONTROL_RETRIES times (forbidden outcomes
    # are checked on every run); still blind -> skip with a message on < 2 CPUs, else fail.
    for attempt in range(1, CONTROL_RETRIES + 1):
        print(f"     {label}: control not seen, rerun {attempt}/{CONTROL_RETRIES}")
        again, ok = run_once(exe, f"{label} rerun {attempt}", env)
        if not ok:
            return again
        still = check(f"{label} rerun {attempt}", again.stdout)
        # Still blind: report this (the latest) run's histogram, not the first run's.
        blind = {i: still[i] for i in blind if i in still}
        if not blind:
            return ran
    for index, shown in blind.items():
        name = TESTS[index][0]
        if (os.cpu_count() or 1) < 2:
            print(f"skip {label} {name} reordering control: 1 CPU, threads never overlap")
            continue
        expect(f"{label} {name} reordering observed (harness not blind)", False, shown)
    return ran


def tsan_capable(cruxc):
    if not sys.platform.startswith("linux"):
        return False
    caps = subprocess.run([str(cruxc), "capabilities"], capture_output=True, text=True)
    return caps.returncode == 0 and "thread" in json.loads(caps.stdout).get("sanitizers", [])


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    stop = Path(os.environ.get("CRUX_LITMUS_STOP", str(work / "STOP")))
    env = dict(os.environ)
    env["CRUX_LITMUS_STOP"] = str(stop)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "litmus.c").write_text(C_SOURCE, encoding="utf-8")
    subprocess.run([clang, "-O2", "-c", str(work / "litmus.c"), "-o", str(work / "litmus.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(work / "litmus-1.0.a"), str(work / "litmus.o")], check=True)
    vendor(work, "litmus", work / "litmus-1.0.a")
    build_env = dict(env)
    build_env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    build_env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=litmus"

    # 1. C twin driver, O2 full rounds, O0 a tenth.
    twin = None
    for level, flags, rounds in (("O2", ["--release"], ROUNDS), ("O0", [], max(ROUNDS // 10, MIN_ROUNDS))):
        source = work / f"twin-{level}.cx"
        source.write_text(program(C_TWIN_SOURCE, rounds, stop), encoding="utf-8")
        exe = build(cruxc, work, source, f"c-twin-{level}", flags, build_env)
        if exe:
            run(exe, f"c-twin {level}", True, env)
            twin = exe

    # 1b. A worker that fails to start (hook: worker 2 of IRIW's 4) -> the started workers are
    # released + joined and the test reports 0 rounds; old driver: they spun forever (hang).
    if twin:
        stopped = work / "STOP-now"
        stopped.write_text("", encoding="utf-8")
        fail_env = dict(env, CRUX_LITMUS_STOP=str(stopped), CRUX_LITMUS_FAIL_THREAD="2")
        try:
            ran = subprocess.run([str(twin)], capture_output=True, text=True, timeout=120,
                                 cwd=work, env=fail_env)
            runs, _ = parse(ran.stdout)
            iriw = [i for i, t in enumerate(TESTS) if t[1] == 4][0]
            expect("c-twin thread-start failure returns 0 rounds",
                   ran.returncode == 0 and runs.get(iriw) == 0 and runs.get(0, 0) > 0,
                   ran.stdout + ran.stderr)
        except subprocess.TimeoutExpired:
            expect("c-twin thread-start failure returns (no hang)", False)

    # 2. Crux threads (R8.2 slice 2), O2 full rounds.
    source = work / "crux-threads.cx"
    source.write_text(program(CRUX_THREADS_SOURCE, ROUNDS, stop), encoding="utf-8")
    exe = build(cruxc, work, source, "crux-threads-O2", ["--release"], env)
    if exe:
        run(exe, "crux-threads O2", True, env)

    # 3. Crux threads under TSan (Linux, captured runtime): no report, forbidden 0.
    if tsan_capable(cruxc):
        rounds = max(ROUNDS // 20, MIN_ROUNDS)
        source = work / "crux-threads-tsan.cx"
        source.write_text(program(CRUX_THREADS_SOURCE, rounds, stop), encoding="utf-8")
        exe = build(cruxc, work, source, "crux-threads-tsan", ["--release", "--sanitize=thread"],
                    env)
        if exe:
            ran = run(exe, "crux-threads tsan", False, env)
            expect("crux-threads tsan reports nothing", "ThreadSanitizer" not in ran.stderr,
                   ran.stderr)
    else:
        print("skip crux-threads tsan (not linux or no captured TSan runtime)")

    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all litmus tests pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
