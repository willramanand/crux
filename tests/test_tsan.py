"""R8.2 `--sanitize=thread` checks (docs/architecture/concurrency.md section 8, Steps R8.2).

  test_tsan.py CRUXC WORK

Where `capabilities` lists `thread` (Linux hosts with the TSan runtime archive, D-R8.11):
  - a deliberate data race (two threads write one local through raw pointers, no ordering) makes
    the TSan runtime report `data race` naming the Crux closure, exit 66;
  - std::thread start / join (the Packet's atomic refcount) and an `Atomic<i64>` counter bumped
    by two threads run clean (exit 42, no report): futex / atomic edges need no annotation;
  - thread::scope (R8.3) children borrowing main's locals, one never joined, run clean;
  - std::sync (R8.4) Mutex / Condvar / Once / Barrier guarding plain data run clean;
  - R8.5: println from 4 threads, `stdout().lock()`, a static Mutex and a thread_local Cell
    run clean;
  - R8.7: std::jobs scopes (a private pool, nested scopes on the shared pool) run clean;
  - R8.6: 4 producers send AtomicShared clones through a bounded channel (clone / upgrade /
    drop on every thread) and run clean;
  - `--emit-llvm` keeps IR whose Crux functions carry `sanitize_thread`;
  - a time-limited stress loop (<= STRESS_SECONDS, stops early when WORK/STOP exists) reruns the
    clean program; every run stays clean.
Elsewhere (Windows, macOS, a host without the archive): `--sanitize=thread` is E0816.
The programs run with TSAN_OPTIONS pinned, never the caller's (G10 sets its own for cruxc).
"""
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

STRESS_SECONDS = 10.0

RACE = """module demo::race;
import std::thread;

/// Test only: points at a local of `main`, which joins the thread before it returns.
struct Racy impl unsafe Transfer { p: i64*; }

fn main(): i32 {
    var x: i64 = 0;
    let mine = Racy { p: &raw mut x };
    let theirs = Racy { p: &raw mut x };
    let h = thread::start(fn [move theirs](): i64 {
        unsafe {
            *theirs.p = *theirs.p + 1;
        }
        return 0;
    });
    unsafe {
        *mine.p = *mine.p + 1;
    }
    let ignored = (move h).join();
    return 0;
}
"""

CLEAN = """module demo::clean;
import std::thread;
import std::jobs;
import std::atomic::Atomic;
import std::sync::Barrier;
import std::sync::Condvar;
import std::sync::Mutex;
import std::sync::Once;
import std::sync;
import std::sync::AtomicShared;
import std::cell::Cell;
import std::io;
import std::io::Write;

static SHARED: Mutex<u64> = Mutex.new(0);
thread_local static DEPTH: Cell<u32> = Cell.new(0);

/// Test only: points at an atomic local of `main`, which joins every thread before it returns.
struct Counter impl unsafe Transfer { p: Atomic<i64>*; }

fn bump(c: Counter): i64 {
    var i: i64 = 0;
    while (i < 1000) {
        unsafe {
            let ignored = (*c.p).fetch_add_wrapping(1);
        }
        i = i + 1;
    }
    return 0;
}

fn main(): i32 {
    var total = Atomic<i64>.new(0);
    let a = Counter { p: &raw mut total };
    let b = Counter { p: &raw mut total };
    let ha = thread::start(fn [move a](): i64 { return bump(a); });
    let hb = thread::start(fn [move b](): i64 { return bump(b); });
    let ra = (move ha).join();
    let rb = (move hb).join();
    var k: u64 = 0;
    var acc: u64 = 0;
    while (k < 50) {
        let v = k;
        let h = thread::start(fn [move v](): u64 { return v * 2; });
        acc = acc + (move h).join();
        k = k + 1;
    }
    let detached = thread::start(fn (): u64 { return 1; });
    // R8.3: scoped threads borrow main's array and write a `&mut` capture; one is never
    // joined, so only the scope's own wait orders its write before the read below.
    let data: u64[4] = [1, 2, 3, 4];
    var both: u64 = 0;
    var late: u64 = 0;
    thread::scope(fn(s: &thread::Scope) {
        let x = s.start(fn(): u64 { return data[0] + data[1]; });
        let y = s.start(fn(): u64 { return data[2] + data[3]; });
        let z = s.start(fn(): u64 { late = 5; return 0; });
        both = (move x).join() + (move y).join();
    });
    if (both != 10 || late != 5) {
        return 2;
    }
    // R8.4: plain (non-atomic) data behind a Mutex, a Condvar handoff, a Once and a Barrier;
    // only their futex-word acquire / release edges order the accesses.
    let hits = Mutex<u64>.new(0);
    let ready = Mutex<u32>.new(0);
    let changed = Condvar.new();
    let table = Once<u64>.new();
    let gate = Barrier.new(4);
    thread::scope(fn(s: &thread::Scope) {
        var n: u32 = 0;
        while (n < 4) {
            let worker = s.start(fn(): u64 {
                gate.wait();
                var i: u32 = 0;
                while (i < 1000) {
                    var g = hits.lock();
                    *g.get_mut() += 1;
                    i += 1;
                }
                return *table.get_or_init(fn(): u64 { return 3; });
            });
            n += 1;
        }
        let p = s.start(fn(): u32 {
            var g = ready.lock();
            *g.get_mut() = 7;
            changed.notify_all();
            return 0;
        });
        var w = ready.lock();
        changed.wait_while(&mut w, fn(v: &mut u32): bool { return *v == 0; });
    });
    if ((move hits).into_inner() != 4000 || (move ready).into_inner() != 7) {
        return 3;
    }
    // R8.5: println from 4 threads (only the stdout lock orders the shared buffer), a static
    // Mutex, a thread_local Cell per thread, `stdout().lock()` on main meanwhile.
    thread::scope(fn(s: &thread::Scope) {
        var n: u32 = 0;
        while (n < 4) {
            let printer = s.start(fn(): u32 {
                var i: u32 = 0;
                while (i < 200) {
                    discard io::println($"tsan line {i}");
                    DEPTH.set(DEPTH.get() + 1);
                    var g = SHARED.lock();
                    *g.get_mut() += 1;
                    i += 1;
                }
                return DEPTH.get();
            });
            n += 1;
        }
        var out = io::stdout();
        var lock = out.lock();
        discard io::write_all(&mut lock, "locked\\n".bytes());
    });
    if (SHARED.with(fn(v: &mut u64): u64 { return *v; }) != 800 || DEPTH.get() != 0) {
        return 4;
    }
    // R8.6: 4 producers over a 4-slot channel carry AtomicShared clones of one plain-data box
    // (cloned and dropped on every thread; the last drop may land on any of them) plus a
    // Mutex-free u64 payload; only the channel's lock and the atomic counts order them.
    let ch = sync::channel<AtomicShared<u64>>(4);
    let rx = move ch.receiver;
    let tx = move ch.sender;
    let five: u64 = 5;
    let boxed = AtomicShared.new(five);
    var p: u32 = 0;
    while (p < 4) {
        let mine = tx.clone();
        let item = boxed.clone();
        let w = item.downgrade();
        let h = thread::start(fn [move mine, move item, move w](): u32 {
            var i: u32 = 0;
            while (i < 500) {
                discard mine.send(item.clone());
                if let up = w.upgrade() { discard up.get(); }
                i += 1;
            }
            return 0;
        });
        p += 1;
    }
    { let gone = move tx; let last = move boxed; }
    var got: u64 = 0;
    while (true) {
        if let v = rx.recv() { got += *v.get(); } else { break; }
    }
    if (got != 10000) {
        return 5;
    }
    // R8.7: jobs on a 3-worker pool (and the shared pool) borrow main's array and write a
    // `&mut` capture from an unjoined job; nested scopes; only the queue lock, the done flags
    // and the scope count order them.
    let pool = jobs::Pool.new(3);
    var jlate: u64 = 0;
    let jsum = pool.scope(fn(s: &jobs::Scope): u64 {
        let ja = s.start(fn(): u64 { return data[0] + data[1]; });
        let jb = s.start(fn(): u64 {
            let ji = s.start(fn(): u64 { return 3; });
            return (move ji).join() + data[3]; });
        let jc = s.start(fn(): u64 { jlate = 6; return 0; });
        return (move ja).join() + (move jb).join();
    });
    let nested = jobs::scope(fn(s: &jobs::Scope): u64 {
        let jx = s.start(fn(): u64 {
            return jobs::scope(fn(t: &jobs::Scope): u64 {
                let jy = t.start(fn(): u64 { return data[1]; });
                return (move jy).join(); }); });
        return (move jx).join();
    });
    if (jsum != 10 || jlate != 6 || nested != 2) {
        return 6;
    }
    if (total.load() != 2000 || acc != 2450 || ra + rb != 0) {
        return 1;
    }
    return 42;
}
"""


class Failures:
    def __init__(self):
        self.count = 0

    def check(self, ok: bool, message: str) -> None:
        if not ok:
            self.count += 1
            print(f"test_tsan: FAIL: {message}", file=sys.stderr)


def cruxc_run(cruxc: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([cruxc, *args], capture_output=True, text=True, timeout=300)


def codes(result: subprocess.CompletedProcess) -> list[str]:
    try:
        return [d["code"] for d in json.loads(result.stdout)["diagnostics"]]
    except (ValueError, KeyError):
        return []


def tail(text: str) -> str:
    # Never echo a TSan banner into the ctest log (G10 fails on any `WARNING: ThreadSanitizer`).
    return text[-1500:].replace("WARNING: ThreadSanitizer", "W: TSan")


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, work = sys.argv[1], Path(sys.argv[2])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    f = Failures()
    race_source, clean_source, cache = work / "race.cx", work / "clean.cx", work / "cache"
    race_source.write_text(RACE, encoding="utf-8")
    clean_source.write_text(CLEAN, encoding="utf-8")
    caps = json.loads(cruxc_run(cruxc, "capabilities").stdout)
    if "thread" not in caps["sanitizers"]:
        result = cruxc_run(cruxc, "build", str(race_source), "-o", str(work / "race"), "--cache-root",
                           str(cache), "--format", "json", "--sanitize=thread")
        f.check(result.returncode != 0 and codes(result) == ["E0816"],
                f"--sanitize=thread without a TSan runtime: want E0816: {result.stdout}")
        if f.count == 0:
            print("sanitize-thread: not buildable here (E0816)")
        return f.count
    env = {k: v for k, v in os.environ.items() if not k.startswith("TSAN_")}
    env["TSAN_OPTIONS"] = "exitcode=66 halt_on_error=0"

    def build(source: Path, name: str, *flags: str) -> Path:
        program = work / name
        result = cruxc_run(cruxc, "build", str(source), "-o", str(program), "--cache-root", str(cache),
                           "--format", "json", "--sanitize=thread", *flags)
        f.check(result.returncode == 0, f"build {name}: {result.stdout}{tail(result.stderr)}")
        # D884: no lld `--icf=safe ... SHT_LLVM_ADDRSIG` warning per sanitizer-runtime member.
        f.check("SHT_LLVM_ADDRSIG" not in result.stdout + result.stderr,
                f"build {name}: lld ICF warning flood: {tail(result.stderr)}")
        return program

    def run(program: Path) -> subprocess.CompletedProcess:
        return subprocess.run([str(program)], capture_output=True, text=True, timeout=60, env=env)

    race = run(build(race_source, "race"))
    f.check(race.returncode == 66 and "ThreadSanitizer: data race" in race.stderr
            and "race$$closure0" in race.stderr,
            f"race: want a data race report naming the closure, exit 66: exit {race.returncode}: "
            f"{tail(race.stderr)}")
    clean_program = build(clean_source, "clean")
    clean = run(clean_program)
    f.check(clean.returncode == 42 and "ThreadSanitizer" not in clean.stderr,
            f"clean: want exit 42, no report: exit {clean.returncode}: {tail(clean.stderr)}")
    # D883: the linked runtime object is the TSan-instrumented twin.
    runtimes = list(cache.rglob("panic.o"))
    f.check(bool(runtimes) and all(b"__tsan_func_entry" in p.read_bytes() for p in runtimes),
            f"runtime object not TSan-instrumented: {runtimes}")
    build(clean_source, "clean_ir", "--emit-llvm")
    kept = list((cache / "cache").rglob("*.ll"))
    f.check(any("sanitize_thread" in p.read_text(encoding="utf-8") for p in kept),
            f"--emit-llvm IR has no sanitize_thread: {kept}")
    # Time-limited stress: rerun the clean program until the budget ends or WORK/STOP appears.
    stop, deadline, runs = work / "STOP", time.monotonic() + STRESS_SECONDS, 0
    while time.monotonic() < deadline and not stop.exists() and f.count == 0:
        again = run(clean_program)
        runs += 1
        f.check(again.returncode == 42 and "ThreadSanitizer" not in again.stderr,
                f"stress run {runs}: exit {again.returncode}: {tail(again.stderr)}")
    if f.count == 0:
        print(f"sanitize-thread: race reported (66), std thread + atomics clean, IR attr, "
              f"{runs} stress runs clean")
    return f.count


if __name__ == "__main__":
    sys.exit(main())
