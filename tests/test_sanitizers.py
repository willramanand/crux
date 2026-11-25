"""H1.5 sanitizer checks (docs/architecture/debug-sanitizers.md step 5, Notes `### H1.5 slices`).

  test_sanitizers.py CRUXC WORK [LLVM_SYMBOLIZER]

Slices 5a (Windows) + 5b (Linux), `--sanitize=address`:
  - D84 / D511: CRUX_INTERNAL_RUNTIME_FAULT=heap-overflow makes ASan report heap-buffer-overflow
    naming the Crux allocation site file:line (`--debug=lines`); without it the program runs clean.
    Also under `--trace-resources` (the traced runtime's allocate path).
  - D81: the Crux CGU objects of the sanitized build call the ASan checks (their own loads are
    instrumented, not only the runtime); the plain build's objects and executable have none.
    `--emit-llvm` keeps IR whose Crux functions carry `sanitize_address` (D513).
  - D510 (security, Windows): the ASan DLL is published beside the exe; a fake DLL of that name in
    a PATH directory is never loaded (the exe still runs and still reports through the real
    runtime). A deleted copy makes the next build a miss that restores it. Linux links the static
    runtime (D512): no file beside the exe.
  - D509: the sanitized build has its own cache slot; rebuilding the same set is a hit.
  - D508: an unknown set E0005 (thread: tests/test_tsan.py), `check --sanitize` E0005; fuzzer sets without
    `--fuzz-target` E0005 (slice 5d).
LLVM_SYMBOLIZER (optional, empty or `*-NOTFOUND` = none): the absolute llvm-symbolizer path the
ASan runtime variants bake in (D514). The programs run WITHOUT ASAN_SYMBOLIZER_PATH, so off
Windows the report names the Crux file:line through the baked path alone.
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

WINDOWS = os.name == "nt"
DLL = "clang_rt.asan_dynamic-x86_64.dll"
ALLOC_LINE = 8
SOURCE = """module demo::asan;

struct Item {
    value: i32;
}

fn main(): i32 {
    let item = new Item { value: 3 };
    return item.value - 3;
}
"""
# raw-memory.md A15: `p.read()` bitwise-copies the owner; `v` and `o` both free it.
A15_SOURCE = """module main;
struct Item{value:i32;}
fn main():i32{
    let o=new Item{value:1};
    let p=&raw o;
    unsafe{
        let v=p.read();
    }
    return 0;
}
"""
# raw-memory.md A17: `&raw` of a local outlives its function (raw pointers are untracked).
A17_SOURCE = """module main;
fn leak():const i32*{
    let x:i32=5;
    return &raw x;
}
fn main():i32{
    let p=leak();
    var y:i32=0;
    unsafe{
        y=p.read();
    }
    return y-5;
}
"""
# R5.1a: `new` of over-aligned types (64 / 4096) and a plain one; R5.1b: the raw trio
# (realloc of a 4096-aligned block); exit 0 = aligned + freed.
ALIGNED_SOURCE = """module main;
import std::memory;
@layout::align(64) struct A{v:i32;}
@layout::align(4096) struct B{v:u8;}
struct P{x:i64;}
fn main():i32{
    let a=new A{v:1};
    let b=new B{v:2};
    let c=new P{x:3};
    let pa=&raw *a;
    let pb=&raw *b;
    if(pa.addr()%64!=0||pb.addr()%4096!=0){return 1;}
    var spare:u8=0;
    let f=&raw mut spare;
    let r=memory::alloc(100,4096)??f;
    if(r==f){return 2;}
    unsafe{
        r.add(99).write(5);
        let s=memory::realloc(r,100,4096,200)??f;
        if(s==f){return 3;}
        if(s.add(99).read()!=5){return 4;}
        memory::free(s,200,4096);
    }
    return a.v+(b.v as i32)+(c.x as i32)-6;
}
"""
# R5.2a/b: `Heap` through `interface Allocator` (alloc / realloc / free, every byte
# written + read back), wrapped in testing::Counting; exit 0 = clean round trip, nothing live.
# HX1.6: one byte past a raw over-aligned block lands in its slack (old Windows: malloc + align
# slack, old Linux: aligned_alloc rounding), which ASan must report.
SLACK_SOURCE = """module main;
import std::memory;
fn main():i32{
    var spare:u8=0;
    let f=&raw mut spare;
    let p=memory::alloc(8,64)??f;
    unsafe{
        p.add(8).write(1);
        memory::free(p,8,64);
    }
    return 0;
}
"""
# HX1.6 debt (Windows only): the slack case pinned to a malloc block that is already 64-aligned,
# the layout that left old runtimes no slack (overflow reported past the malloc block instead).
# The raw block pointer sits in the word below the payload; its low byte says the alignment.
# Exit 2 = no such block found (test bug, not a pass).
SLACK_ALIGNED_SOURCE = """module main;
import std::memory;
fn main():i32{
    var spare:u8=0;
    let f=&raw mut spare;
    var size:usize=1;
    while(size<4096){
        let p=memory::alloc(size,64)??f;
        unsafe{
            if((p.sub(8).read()&63)==0){
                p.add(size).write(1);
                return 0;
            }
        }
        size+=1;
    }
    return 2;
}
"""
# HX1.6: a raw free whose size differs from the allocation (UB) stops the ASan variant.
BAD_FREE_SOURCE = """module main;
import std::memory;
fn main():i32{
    var spare:u8=0;
    let f=&raw mut spare;
    let p=memory::alloc(32,8)??f;
    unsafe{
        memory::free(p,16,8);
    }
    return 0;
}
"""
HEAP_SOURCE = """module main;
import std::memory::Layout;
import std::memory::AllocError;
import std::memory::Allocator;
import std::memory::Heap;
import std::memory::testing::Counting;
fn trip<A: Allocator>(a: &A): i32 fails AllocError {
    let l = try Layout.array<u8>(100);
    let p = try a.alloc(l);
    var i: usize = 0;
    unsafe {
        while (i < 100) { p.add(i).write(i as u8); i = i + 1; }
        let q = try a.realloc(p, l, 5000);
        q.add(4999).write(1);
        i = 0;
        while (i < 100) { if (q.add(i).read() != (i as u8)) { return ok(1); } i = i + 1; }
        a.free(q, try Layout.from_size_align(5000, 1));
    }
    return ok(0);
}
fn main(): i32 {
    let c = Counting.new(Heap {});
    let r = match trip(&c) { ok(v) => v, err(e) => 2, };
    if (c.live_blocks() != 0) { return 3; }
    return r;
}
"""
# R5.3a: Shared / Weak: clones, a Weak outliving the value (block freed by the Weak), the value's
# own box dropped once, upgrade after the last strong -> null; exit 0 = clean under ASan.
SHARED_SOURCE = """module main;
import std::shared::Shared; import std::sync::AtomicShared;
import std::shared::Weak;
struct Item { v: i32; }
struct Holder { item: own Item; }
fn main(): i32 {
    let a = Shared.new(Holder { item: new Item { v: 7 } });
    let b = a.clone();
    let w = b.downgrade();
    if (a.get().item.v + b.get().item.v != 14) { return 1; }
    { let gone = move a; }
    { let gone = move b; }
    if let s = w.upgrade() { return 2; }
    let w2 = w.clone();
    if (w2.strong_count() != 0) { return 3; }
    return 0;
}
"""
# R5.3b: AllocRef over a Shared<Counting<Heap>>: alloc / realloc / free through the vtable, the
# holder's strong reference released through the drop slot; exit 0 = clean under ASan.
ARRAYLIST_SOURCE = """module main;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::memory::AllocRef;
import std::shared::Shared; import std::sync::AtomicShared;
import std::collection::ArrayList;
struct Value { v: i64; }
struct Boxed { inner: own Value; }
fn main(): i32 {
    let c = AtomicShared.new(Counting.new(Heap {}));
    {
        var xs = ArrayList<Boxed>.using(AllocRef.shared(c.clone()));
        var i: i64 = 0;
        while (i < 200) { xs.push(Boxed { inner: new Value { v: i } }); i = i + 1; }
        let last = xs.pop();
        if (xs.len() != 199 || xs[198].inner.v != 198) { return 1; }
        // R5.4b: shifting ops + truncate / shrink move or drop each owned element once.
        xs.insert(0, Boxed { inner: new Value { v: -1 } });
        xs.insert(100, Boxed { inner: new Value { v: -2 } });
        let front = xs.remove(0);
        let mid = xs.swap_remove(10);
        xs.truncate(50);
        xs.shrink_to_fit();
        if (front.inner.v != -1 || mid.inner.v != 10 || xs[10].inner.v != 198) { return 3; }
        if (xs.len() != 50 || xs.capacity() != 50) { return 4; }
        xs.clear();
        xs.shrink_to_fit();
    }
    if (c.get().live_blocks() != 0) { return 2; }
    return 0;
}
"""

ALLOCREF_SOURCE = """module main;
import std::memory::Heap;
import std::memory::Layout;
import std::memory::AllocError;
import std::memory::testing::Counting;
import std::memory::AllocRef;
import std::shared::Shared; import std::sync::AtomicShared;
fn trip(a: &AllocRef): i32 fails AllocError {
    let layout = try Layout.from_size_align(16, 8);
    let p = try a.alloc(layout);
    var q = p;
    unsafe { q = try a.realloc(p, layout, 64); }
    unsafe { a.free(q, try Layout.from_size_align(64, 8)); }
    return ok(0);
}
fn main(): i32 {
    let c = AtomicShared.new(Counting.new(Heap {}));
    {
        let r = AllocRef.shared(c.clone());
        if (match trip(&r) { ok(v) => false, err(e) => true, }) { return 1; }
        let h = AllocRef.heap();
        if (match trip(&h) { ok(v) => false, err(e) => true, }) { return 2; }
    }
    if (c.strong_count() != 1 || c.get().live_blocks() != 0) { return 3; }
    return 0;
}
"""
ARENA_SOURCE = """module main;
import std::memory::arena::Arena;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::memory::AllocRef;
import std::shared::Shared; import std::sync::AtomicShared;
@layout::align(4096) struct Page { v: u8; }
struct Pair { a: i64; b: i32; }
fn main(): i32 {
    let c = AtomicShared.new(Counting.new(Heap {}));
    {
        var arena = Arena.new(AllocRef.shared(c.clone()));
        var round = 0;
        while (round < 3) {
            var i: i64 = 0;
            while (i < 5000) {
                let p = arena.create(Pair { a: i, b: 1 });
                p.a = p.a + 1;
                if (i % 1000 == 0) { let q = arena.create(Page { v: 7 }); q.v = 8; }
                i = i + 1;
            }
            arena.reset();
            round = round + 1;
        }
        let last = arena.create(Pair { a: 1, b: 2 });
        if (last.a + last.b as i64 != 3) { return 1; }
    }
    if (c.get().live_blocks() != 0) { return 2; }
    return 0;
}
"""
STRING_SOURCE = """module main;
import std::memory::Heap;
import std::memory::testing::Counting;
import std::memory::AllocRef;
import std::shared::Shared; import std::sync::AtomicShared;
import std::collection::ArrayList;
import std::string::String;
fn main(): i32 {
    let c = AtomicShared.new(Counting.new(Heap {}));
    {
        var s = String.using(AllocRef.shared(c.clone()));
        var i = 0;
        while (i < 300) { s.push('\\u{E9}'); s.push_str("ab"); i = i + 1; }
        if (s.len() != 1200) { return 1; }
        s.clear();
        s.push('\\u{1F600}');
        var bytes = ArrayList<u8>.using(AllocRef.shared(c.clone()));
        bytes.push(0xC3); bytes.push(0x28);
        let bad = match String.from_utf8(move bytes) { ok(t) => false, err(e) => true, };
        if (!bad) { return 2; }
        let raw: u8[9] = [0x61, 0xF1, 0x80, 0x80, 0xE1, 0x80, 0xC2, 0x62, 0xF4];
        var j = 0;
        while (j < 100) {
            s.push_utf8_lossy(raw[0..9 - (j % 9) as usize]);
            let grown = match s.try_reserve(64) { ok() => true, err(e) => false, };
            if (!grown) { return 4; }
            j = j + 1;
        }
    }
    if (c.get().live_blocks() != 0) { return 3; }
    return 0;
}
"""
# DF.1a: an array of owned elements: built, overwritten (old dropped once), dropped in reverse.
OWNED_ARRAY_SOURCE = """module main;
import std::memory;
import std::slice;
struct M { id: i32; }
struct D { m: own M; }
drop fn D(self: &mut D) {}
fn make(id: i32): D { return {m: new M{id: id}}; }
fn main(): i32 {
    var a: D[3] = [make(1), make(2), make(3)];
    var i = 0;
    while (i < 50) { a[(i % 3) as usize] = make(i); i = i + 1; }
    // DF.1b: owned elements moved out / exchanged through a view (no leak, no double free).
    let v: SliceMut<D> = &mut a;
    let old = memory::replace(&mut v[0], make(60));
    slice::swap(v, 0, 1);
    slice::swap(v, 1, 0);
    if (old.m.id != 48) { return 2; }
    var hs: ((own M)?)[4] = [null; 4];
    hs[1] = new M{id: 7};
    hs[1] = new M{id: 8};
    let r: &D = &a[2];
    if (r.m.id != 47) { return 1; }
    return 0;
}
"""
# The asan pass's out-of-line report call for a 4-byte load (Crux `item.value`).
ASAN_CHECK = b"__asan_report_load4"


class Failures:
    def __init__(self):
        self.count = 0

    def check(self, ok: bool, message: str) -> None:
        if not ok:
            self.count += 1
            print(f"test_sanitizers: FAIL: {message}", file=sys.stderr)


def cruxc_run(cruxc: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([cruxc, *args], capture_output=True, text=True, timeout=300)


def codes(result: subprocess.CompletedProcess) -> list[str]:
    try:
        return [d["code"] for d in json.loads(result.stdout)["diagnostics"]]
    except (ValueError, KeyError):
        return []


def objects(cache: Path) -> dict[Path, bytes]:
    return {p: p.read_bytes() for p in (cache / "objects").rglob("*") if p.is_file()}


def symbolizer_argument(value: str) -> str:
    """CMake passes an unfound program as `<VAR>-NOTFOUND`: that is no symbolizer."""
    return "" if not value or value.endswith("-NOTFOUND") else value


def main() -> int:
    if len(sys.argv) not in (3, 4):
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, work = sys.argv[1], Path(sys.argv[2])
    symbolizer = symbolizer_argument(sys.argv[3] if len(sys.argv) == 4 else "")
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    source, cache, out = work / "overflow.cx", work / "cache", work / "out"
    source.write_text(SOURCE, encoding="utf-8")
    suffix = ".exe" if WINDOWS else ""
    exe, traced, timing = out / f"o{suffix}", out / f"t{suffix}", work / "timing.json"
    # D514: a plain user run, no symbolizer in the environment; the baked path symbolizes.
    run_env = {k: v for k, v in os.environ.items() if k not in ("ASAN_SYMBOLIZER_PATH", "ASAN_OPTIONS")}
    if not WINDOWS:
        # No PATH either: the ASan runtime would otherwise fall back to an llvm-symbolizer or
        # binutils addr2line found there (absent on a stock Ubuntu with only llvm-symbolizer-23).
        run_env["PATH"] = ""
    f = Failures()
    f.check(symbolizer_argument("CRUX_LLVM_SYMBOLIZER-NOTFOUND") == "", "NOTFOUND taken as a symbolizer path")

    def build(*flags: str, output: Path = exe) -> bool:
        result = cruxc_run(cruxc, "build", str(source), "-o", str(output), "--cache-root", str(cache),
                           "--timings", str(timing), "--format", "json", *flags)
        f.check(result.returncode == 0, f"build {flags}: {result.stdout}{result.stderr}")
        return json.loads(timing.read_text())["cache_hit"] if result.returncode == 0 else False

    def run(env_extra: dict | None = None, program: Path = exe) -> subprocess.CompletedProcess:
        return subprocess.run([str(program)], capture_output=True, text=True, timeout=60,
                              env=run_env | (env_extra or {}))

    def reports_line(program: Path, what: str) -> None:
        clean = run(program=program)
        f.check(clean.returncode == 0, f"{what}: exit {clean.returncode}: {clean.stderr[-2000:]}")
        fault = run({"CRUX_INTERNAL_RUNTIME_FAULT": "heap-overflow"}, program=program)
        f.check(fault.returncode != 0, f"{what}: heap-overflow fault did not fail the program")
        f.check("AddressSanitizer: heap-buffer-overflow" in fault.stderr,
                f"{what}: no ASan report: {fault.stderr[-2000:]}")
        f.check(f"overflow.cx:{ALLOC_LINE}" in fault.stderr,
                f"{what}: report names no Crux file:line: {fault.stderr[-2000:]}")

    asan = ("--sanitize=address", "--debug=lines")
    # D509: plain build first; the sanitized one is a miss in its own slot.
    build("--debug=lines")
    f.check(b"__asan_report" not in exe.read_bytes(), "plain build imports ASan")
    plain_objects = objects(cache)
    f.check(plain_objects and not any(ASAN_CHECK in b for b in plain_objects.values()),
            f"plain Crux objects: {len(plain_objects)}, some with ASan checks")
    slots_plain = {p.name for p in (cache / "cache").iterdir()}
    f.check(not build(*asan), "sanitized build after a plain one must miss")
    slots = {p.name for p in (cache / "cache").iterdir()}
    f.check(len(slots - slots_plain) == 1, f"sanitized build has its own slot: {slots_plain} -> {slots}")
    # D81: the Crux code itself is instrumented (the ASan panic runtime alone would also put
    # __asan_report into the executable).
    sanitized_objects = {p: b for p, b in objects(cache).items() if p not in plain_objects}
    f.check(sanitized_objects and all(ASAN_CHECK in b for b in sanitized_objects.values()),
            f"sanitized Crux objects without {ASAN_CHECK!r}: {sorted(p.name for p in sanitized_objects)}")
    f.check(not WINDOWS or (out / DLL).is_file(), "ASan DLL not published beside the executable")
    f.check(WINDOWS or not (out / DLL).exists(), "Linux sanitized build published a DLL")
    f.check(build(*asan), "unchanged sanitized rebuild must hit")
    if not WINDOWS:
        # D514: the configured absolute symbolizer is baked into the sanitized program.
        f.check(not symbolizer or os.path.isabs(symbolizer), f"symbolizer path not absolute: {symbolizer}")
        f.check(not symbolizer or f"external_symbolizer_path=\"{symbolizer}\"".encode() in exe.read_bytes(),
                f"sanitized program does not name the configured symbolizer {symbolizer}")
    # D84 / D511: clean run, then the planted heap overflow names the Crux line (plain + traced).
    reports_line(exe, "sanitized program")
    if not WINDOWS:
        # D514: an empty ASAN_SYMBOLIZER_PATH counts as unset, so the baked path still symbolizes.
        empty = run({"CRUX_INTERNAL_RUNTIME_FAULT": "heap-overflow", "ASAN_SYMBOLIZER_PATH": ""})
        f.check(f"overflow.cx:{ALLOC_LINE}" in empty.stderr,
                f"empty ASAN_SYMBOLIZER_PATH: report names no Crux file:line: {empty.stderr[-2000:]}")
    build(*asan, "--trace-resources", output=traced)
    reports_line(traced, "sanitized --trace-resources program")
    # D513: --emit-llvm keeps the IR the asan pass instruments.
    build(*asan, "--emit-llvm", output=out / f"ir{suffix}")
    kept = [p for p in (cache / "cache").rglob("*.ll")]
    f.check(any("sanitize_address" in p.read_text(encoding="utf-8") for p in kept),
            f"--emit-llvm IR has no sanitize_address: {kept}")
    if WINDOWS:
        # D510 (security): a fake runtime DLL first on PATH is never loaded.
        planted = work / "planted"
        planted.mkdir()
        (planted / DLL).write_bytes(b"MZ not a real image" + b"\0" * 512)
        path_env = {"PATH": str(planted) + os.pathsep + os.environ.get("PATH", "")}
        hostile = run(path_env)
        f.check(hostile.returncode == 0, f"planted PATH DLL broke the program (loaded?): exit {hostile.returncode}")
        hostile_fault = run(path_env | {"CRUX_INTERNAL_RUNTIME_FAULT": "heap-overflow"})
        f.check("AddressSanitizer: heap-buffer-overflow" in hostile_fault.stderr,
                "with a planted PATH DLL the real ASan runtime did not report")
        # A deleted copy is restored by the next build (a miss), never looked up elsewhere.
        (out / DLL).unlink()
        f.check(not build(*asan), "build with the ASan DLL deleted must miss")
        f.check((out / DLL).is_file(), "deleted ASan DLL not restored")
    # raw-memory.md A15 / A17 (H2.2b slice 2, D664): UB the compiler accepts in `unsafe`, which
    # ASan reports in dev: `p.read()` of an owner then both copies drop (double free), and a
    # `&raw` of a returned function's local read later (stack-use-after-return; the runtime
    # option turns the fake stack on). A block-scoped local is not caught (no lifetime markers).
    for name, text, kind, line, extra in (
            ("a15", A15_SOURCE, "attempting double-free", None, {}),
            ("a17", A17_SOURCE, "stack-use-after-return", "a17.cx:10",
             {"ASAN_OPTIONS": "detect_stack_use_after_return=1"})):
        program_source, program = work / f"{name}.cx", out / f"{name}{suffix}"
        program_source.write_text(text, encoding="utf-8")
        result = cruxc_run(cruxc, "build", str(program_source), "-o", str(program), "--cache-root",
                           str(cache), "--format", "json", *asan)
        f.check(result.returncode == 0, f"{name} build: {result.stdout}{result.stderr}")
        report = run(extra, program=program)
        f.check(report.returncode != 0 and f"AddressSanitizer: {kind}" in report.stderr,
                f"{name}: no {kind} report: exit {report.returncode}: {report.stderr[-2000:]}")
        f.check(not line or line in report.stderr, f"{name}: report names no {line}: {report.stderr[-2000:]}")
    # R5.1a: over-aligned `new` (_aligned_malloc / aligned_alloc + the matching free, trace
    # header padded to align) runs clean under ASan, plain and traced.
    aligned_source = work / "aligned.cx"
    aligned_source.write_text(ALIGNED_SOURCE, encoding="utf-8")
    for flags in ((), ("--trace-resources",)):
        program = out / f"aligned{len(flags)}{suffix}"
        result = cruxc_run(cruxc, "build", str(aligned_source), "-o", str(program), "--cache-root",
                           str(cache), "--format", "json", *asan, *flags)
        f.check(result.returncode == 0, f"aligned {flags} build: {result.stdout}{result.stderr}")
        clean = run(program=program)
        f.check(clean.returncode == 0, f"aligned {flags}: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.2a: std Heap round trip through the Allocator interface runs clean under ASan.
    heap_source = work / "heap.cx"
    heap_source.write_text(HEAP_SOURCE, encoding="utf-8")
    program = out / f"heap{suffix}"
    result = cruxc_run(cruxc, "build", str(heap_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"heap build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"heap: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.3a: Shared / Weak drop + free order runs clean under ASan.
    shared_source = work / "shared.cx"
    shared_source.write_text(SHARED_SOURCE, encoding="utf-8")
    program = out / f"shared{suffix}"
    result = cruxc_run(cruxc, "build", str(shared_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"shared build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"shared: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.3b: AllocRef shared + heap round trips and drop-slot release run clean under ASan.
    alloc_ref_source = work / "alloc_ref.cx"
    alloc_ref_source.write_text(ALLOCREF_SOURCE, encoding="utf-8")
    program = out / f"alloc_ref{suffix}"
    result = cruxc_run(cruxc, "build", str(alloc_ref_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"alloc_ref build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"alloc_ref: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.4a: ArrayList growth (realloc), pops, element drops and the block free run clean.
    arraylist_source = work / "arraylist.cx"
    arraylist_source.write_text(ARRAYLIST_SOURCE, encoding="utf-8")
    program = out / f"arraylist{suffix}"
    result = cruxc_run(cruxc, "build", str(arraylist_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"arraylist build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"arraylist: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.5a: String growth, clear, from_utf8's error path (bytes dropped) run clean. R5.5b:
    # push_utf8_lossy over truncated ill-formed tails + try_reserve run clean.
    string_source = work / "string.cx"
    string_source.write_text(STRING_SOURCE, encoding="utf-8")
    program = out / f"string{suffix}"
    result = cruxc_run(cruxc, "build", str(string_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"string build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"string: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # R5.6b: Arena chunks (doubling, an over-aligned own chunk, resets, drop) run clean.
    arena_source = work / "arena.cx"
    arena_source.write_text(ARENA_SOURCE, encoding="utf-8")
    program = out / f"arena{suffix}"
    result = cruxc_run(cruxc, "build", str(arena_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"arena build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"arena: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # DF.1a: owned array elements stored, overwritten and dropped run clean.
    owned_array_source = work / "owned_array.cx"
    owned_array_source.write_text(OWNED_ARRAY_SOURCE, encoding="utf-8")
    program = out / f"owned_array{suffix}"
    result = cruxc_run(cruxc, "build", str(owned_array_source), "-o", str(program), "--cache-root",
                       str(cache), "--format", "json", *asan)
    f.check(result.returncode == 0, f"owned_array build: {result.stdout}{result.stderr}")
    clean = run(program=program)
    f.check(clean.returncode == 0, f"owned_array: exit {clean.returncode}: {clean.stderr[-2000:]}")
    # HX1.6: over-aligned slack is poisoned (or absent), and a mismatched raw free stops.
    # Windows reports the poisoned slack as use-after-poison, Linux (exact size) as overflow.
    # Windows always reserves slack past the payload, so a 64-aligned malloc block reports the same.
    slack_kind = "use-after-poison" if WINDOWS else "heap-buffer-overflow"
    slack_cases = [("slack", SLACK_SOURCE, f"AddressSanitizer: {slack_kind}")]
    if WINDOWS:
        slack_cases.append(("slack_aligned", SLACK_ALIGNED_SOURCE, "AddressSanitizer: use-after-poison"))
    for name, text, want in (*slack_cases,
                             ("bad_free", BAD_FREE_SOURCE, "P0009: free with a size or align")):
        program_source, program = work / f"{name}.cx", out / f"{name}{suffix}"
        program_source.write_text(text, encoding="utf-8")
        result = cruxc_run(cruxc, "build", str(program_source), "-o", str(program), "--cache-root",
                           str(cache), "--format", "json", *asan)
        f.check(result.returncode == 0, f"{name} build: {result.stdout}{result.stderr}")
        report = run(program=program)
        f.check(report.returncode != 0 and want in report.stderr,
                f"{name}: no {want!r}: exit {report.returncode}: {report.stderr[-2000:]}")
    # D508: sets that do not build here, and check.
    # Fuzzer sets without --fuzz-target are E0005 (slice 5d; tests/test_fuzzer.py builds them).
    # `thread` builds where capabilities lists it (R8.2); tests/test_tsan.py covers both sides.
    for flag, code in (("--sanitize=fuzzer", "E0005"),
                       ("--sanitize=address,fuzzer", "E0005"), ("--sanitize=memory", "E0005"),
                       ("--sanitize=", "E0005")):
        result = cruxc_run(cruxc, "build", str(source), "-o", str(work / f"x{suffix}"), "--cache-root", str(cache),
                           "--format", "json", flag)
        f.check(result.returncode != 0 and codes(result) == [code], f"{flag}: want {code}: {result.stdout}")
        if flag in ("--sanitize=memory", "--sanitize="):
            # One list of spellings (sanitizer_names) feeds the message.
            f.check(all(n in result.stdout for n in ("address", "fuzzer", "address,fuzzer", "thread")),
                    f"{flag}: message does not list every set: {result.stdout}")
    result = cruxc_run(cruxc, "check", str(source), "--format", "json", "--sanitize=address")
    f.check(result.returncode != 0 and codes(result) == ["E0005"], f"check --sanitize: {result.stdout}")
    if f.count == 0:
        print("sanitize-address: Crux code instrumented, report names Crux line (+trace), "
              f"IR attr, {'PATH DLL ignored, ' if WINDOWS else ''}slot + hit, errors ok")
    return f.count


if __name__ == "__main__":
    sys.exit(main())
