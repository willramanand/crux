"""ctest std-com (H9.3c, native-interop.md `### COM`, D-C72 / D-C75): `std::os::windows::com::Com<T>` against a
clang-compiled C counter object, at O0 and O2 (--release).

Usage: python -I tests/interop_twins/test_com.py <cruxc> <work_dir>

The C twin is a COM-shaped object (vtable pointer first, IUnknown's three slots, then `Add` and
`Poll`) that counts its references. The Crux side declares `ICounter` the way `crux bind-c --com`
emits it (a sealed struct with `impl unsafe com::Interface`, `fn ICounter.iid()`, wrapper methods) and
checks:
- N21 `clone` / drop pair to AddRef / Release: the C reference count after every step, and the
  object freed exactly once at the end.
- N22 `cast<U>` to an IID the object lacks fails with `E_NOINTERFACE` and leaks no reference;
  `cast` to a supported IID adds exactly one.
- N23 a method marked `status` returns a positive code (`DXGI_STATUS_OCCLUDED`) as the value; a
  negative one is the failure; `HResult.message()` has the system text on Windows.
- N24 `Com<ICounter>` moved to a thread compiles and runs (`ICounter impl unsafe Transfer`);
  sharing `&Com<ICounter>` across threads is E0863 (no `Share` opt-in), and so is moving a
  `Com<IOther>` without one.
The module itself is platform-neutral except `initialize` / `create_instance` (ole32): the
Linux leg builds and runs the same program (no ole32 on the link line).
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""

C_SOURCE = r"""
#include <stdint.h>
#include <stddef.h>

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } Guid;
typedef struct ICounter ICounter;
typedef struct {
    int32_t (*QueryInterface)(ICounter *, const Guid *, void **);
    uint32_t (*AddRef)(ICounter *);
    uint32_t (*Release)(ICounter *);
    int32_t (*Add)(ICounter *, int32_t, int32_t *);
    int32_t (*Poll)(ICounter *);
} ICounterVtbl;
struct ICounter { const ICounterVtbl *lpVtbl; };
typedef struct { ICounter base; uint32_t refs; int32_t total; } Counter;

static const Guid IID_IUnknown = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const Guid IID_ICounter = {0x11223344, 0x5566, 0x7788, {1, 2, 3, 4, 5, 6, 7, 8}};
static uint32_t g_refs, g_freed;
/* No libc headers (the twin builds without an SDK environment): a fixed pool, own compare. */
static Counter pool[8];
static unsigned pool_used;

static int same(const Guid *a, const Guid *b) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (size_t i = 0; i < sizeof(Guid); ++i)
        if (x[i] != y[i]) return 0;
    return 1;
}

static uint32_t c_addref(ICounter *self) { return g_refs = ++((Counter *)self)->refs; }
static uint32_t c_release(ICounter *self) {
    Counter *c = (Counter *)self;
    g_refs = --c->refs;
    if (c->refs == 0) { ++g_freed; c->base.lpVtbl = NULL; return 0; }
    return c->refs;
}
static int32_t c_qi(ICounter *self, const Guid *iid, void **out) {
    if (same(iid, &IID_IUnknown) || same(iid, &IID_ICounter)) {
        c_addref(self);
        *out = self;
        return 0;
    }
    *out = NULL;
    return (int32_t)0x80004002; /* E_NOINTERFACE */
}
static int32_t c_add(ICounter *self, int32_t n, int32_t *out) {
    Counter *c = (Counter *)self;
    if (n < 0) return (int32_t)0x80070057; /* E_INVALIDARG */
    c->total += n;
    *out = c->total;
    return 0;
}
static int32_t c_poll(ICounter *self) {
    return ((Counter *)self)->total > 10 ? 0x087A0001 /* DXGI_STATUS_OCCLUDED */ : 0;
}
static const ICounterVtbl vtbl = {c_qi, c_addref, c_release, c_add, c_poll};

ICounter *counter_make(void) {
    Counter *c = &pool[pool_used++ % 8];
    c->base.lpVtbl = &vtbl;
    c->total = 0;
    c->refs = g_refs = 1;
    return &c->base;
}
uint32_t counter_refs(void) { return g_refs; }
uint32_t counter_freed(void) { return g_freed; }
"""

DECLS = """\
import std::memory;
import std::os::windows::com;
import std::os::windows::com::Com;
import std::os::windows::com::Guid;
import std::os::windows::com::HResult;
import std::os::windows::com::IUnknown;
import std::os::windows::com::IUnknownVtbl;

// What `crux bind-c --com` emits for the C twin's ICounter.
c struct ICounterVtbl {
    QueryInterface: extern C fn(ICounter*, const Guid*, void**): i32;
    AddRef: extern C fn(ICounter*): u32;
    Release: extern C fn(ICounter*): u32;
    Add: extern C fn(ICounter*, i32, i32*): i32;
    Poll: extern C fn(ICounter*): i32;
}

/// Invariant: as bind-c --com emits it (H9.3e): sealed, so only COM objects hold one; the IID
/// is the C twin's; the vtable pointer comes first.
struct ICounter impl unsafe com::Interface {
    lpVtbl: const ICounterVtbl*;
    com_seal: com::Sealed;
}

/// Invariant: the C twin's counters are only touched by the thread holding the reference.
ICounter impl unsafe Transfer;

type CounterPtr = ICounter*;

fn ICounter.iid(): Guid {
    return Guid { data1: 0x11223344, data2: 0x5566, data3: 0x7788, data4: [1, 2, 3, 4, 5, 6, 7, 8] };
}

fn ICounter.this(self: &ICounter): ICounter* {
    // SAFETY: `self` is the interface struct a live object starts with.
    unsafe {
        return memory::transmute<CounterPtr>(&raw *self);
    }
}

fn ICounter.Add(self: &ICounter, n: i32): i32 fails HResult {
    var out: i32 = 0;
    var hr: i32 = 0;
    // SAFETY: a live object; Add writes one i32.
    unsafe {
        hr = ((*self.lpVtbl).Add)(self.this(), n, &raw mut out);
    }
    discard try com::check(hr);
    return ok(out);
}

// `status` method: positive codes are the value.
fn ICounter.Poll(self: &ICounter): HResult fails HResult {
    var hr: i32 = 0;
    // SAFETY: a live object.
    unsafe {
        hr = ((*self.lpVtbl).Poll)(self.this());
    }
    return ok(HResult.new(try com::check(hr)));
}

/// Invariant: sealed like ICounter; no object answers its IID (QueryInterface fails).
struct IOther impl unsafe com::Interface {
    lpVtbl: const IUnknownVtbl*;
    com_seal: com::Sealed;
}

fn IOther.iid(): Guid {
    return Guid { data1: 0xDEAD, data2: 1, data3: 2, data4: [0, 0, 0, 0, 0, 0, 0, 1] };
}

extern C fn counter_make(): ICounter*;
extern C fn counter_refs(): u32;
extern C fn counter_freed(): u32;

fn refs(): u32 {
    // SAFETY: reads a C counter.
    unsafe {
        return counter_refs();
    }
}

fn freed(): u32 {
    // SAFETY: reads a C counter.
    unsafe {
        return counter_freed();
    }
}

fn make(): Com<ICounter> {
    // SAFETY: counter_make returns a fresh object with one reference for us.
    unsafe {
        return Com<ICounter>.from_raw(counter_make());
    }
}
"""

CRUX_SOURCE = "module main;\n\nimport std::thread;\n" + DECLS + """
// Exit code = index of the first failing check (0 = all pass).
fn checks(): i32 {
    {
        let a = make();
        if (refs() != 1) {
            return 1;
        }
        let b = a.clone();
        if (refs() != 2) {
            return 2;
        }
        {
            let c = b.clone();
            if (refs() != 3) {
                return 3;
            }
        }
        if (refs() != 2) {
            return 4;
        }
        // N22: unsupported IID -> E_NOINTERFACE, count unchanged.
        match a.cast<IOther>() {
            ok(o) => {
                return 5;
            },
            err(e) => {
                if (e.code() != com::E_NOINTERFACE || !e.failed()) {
                    return 6;
                }
            },
        }
        if (refs() != 2) {
            return 7;
        }
        match a.cast<IUnknown>() {
            ok(u) => {
                if (refs() != 3) {
                    return 8;
                }
            },
            err(e) => {
                return 9;
            },
        }
        if (refs() != 2) {
            return 10;
        }
        // N23: S_OK value, failure, status value.
        match a.get().Add(4) {
            ok(v) => {
                if (v != 4) {
                    return 11;
                }
            },
            err(e) => {
                return 12;
            },
        }
        match a.get().Add(-1) {
            ok(v) => {
                return 13;
            },
            err(e) => {
                if (e.code() != -2147024809) {
                    return 14;
                }
                if (WINDOWS && e.message().len() == 0) {
                    return 15;
                }
            },
        }
        match a.get().Poll() {
            ok(s) => {
                if (s.code() != com::S_OK) {
                    return 16;
                }
            },
            err(e) => {
                return 17;
            },
        }
        discard a.get().Add(10);
        match a.get().Poll() {
            ok(s) => {
                if (s.code() != 0x087A0001 || s.failed()) {
                    return 18;
                }
            },
            err(e) => {
                return 19;
            },
        }
        // N21: into_raw / from_raw keep the count.
        let raw = (move b).into_raw();
        if (refs() != 1 + 1) {
            return 20;
        }
        // SAFETY: `raw` carries the reference `into_raw` gave back.
        unsafe {
            discard Com<ICounter>.from_raw(raw);
        }
        if (refs() != 1 || freed() != 0) {
            return 21;
        }
    }
    if (freed() != 1) {
        return 22;
    }
    // N24: a Com<ICounter> moved to another thread (Transfer opt-in).
    let moved = make();
    let worker = thread::start(fn [move moved](): i32 {
        let local = move moved;
        match local.get().Add(7) {
            ok(v) => {
                return v;
            },
            err(e) => {
                return -1;
            },
        }
    });
    if ((move worker).join() != 7 || freed() != 2) {
        return 23;
    }
    return 0;
}

fn main(): i32 {
    return checks();
}
"""

WINDOWS_CONST = {True: "const WINDOWS: bool = true;\n", False: "const WINDOWS: bool = false;\n"}

# N24 negatives: compile-only (`check`), each must be E0863.
NEGATIVES = {
    "share": "module main;\n\nimport std::thread;\n" + DECLS + """
fn main() {
    let c = make();
    let r = &c;
    thread::scope(fn(s: &thread::Scope) {
        let h = s.start(fn(): i32 {
            discard r.get().Add(1);
            return 0;
        });
        discard (move h).join();
    });
}
""",
    "transfer": "module main;\n\nimport std::thread;\n" + DECLS + """
fn other(): Com<IOther> {
    // SAFETY: never run (compile-only check).
    unsafe {
        return Com<IOther>.from_raw(memory::transmute<OtherPtr>(counter_make()));
    }
}

type OtherPtr = IOther*;

fn main() {
    let o = other();
    let h = thread::start(fn [move o](): i32 {
        let local = move o;
        return 0;
    });
    discard (move h).join();
}
""",
    # Windows only: CoUninitialize must run on the thread that called CoInitializeEx.
    "apartment": """module main;

import std::thread;
import std::os::windows::com;
import std::os::windows::ole;

fn run(): i32 fails com::HResult {
    let a = try ole::initialize();
    let h = thread::start(fn [move a](): i32 {
        let local = move a;
        return 0;
    });
    return ok((move h).join());
}

fn main() {
    match run() {
        ok(v) => {},
        err(e) => {},
    }
}
""",
}

# Windows only: `std::os::windows::ole` against the system's WIC class (no C twin; ole32 import library).
OLE_SOURCE = """module main;

import std::os::windows::com;
import std::os::windows::com::Com;
import std::os::windows::com::Guid;
import std::os::windows::com::IUnknown;
import std::os::windows::ole;

fn wic_factory(): Guid {
    return Guid { data1: 0xcacaf262, data2: 0x9370, data3: 0x4615,
                  data4: [0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a] };
}

fn create(clsid: &Guid): i32 {
    match ole::create_instance<IUnknown>(clsid) {
        ok(u) => {
            let again = u.clone();
            return 0;
        },
        err(e) => {
            return e.code();
        },
    }
}

fn main(): i32 {
    let wic = wic_factory();
    // CO_E_NOTINITIALIZED before joining an apartment.
    if (create(&wic) != -2147221008) {
        return 1;
    }
    match ole::initialize() {
        ok(apartment) => {
            if (create(&wic) != 0) {
                return 2;
            }
            let bogus = Guid { data1: 0x0badc0de, data2: 1, data3: 2, data4: [0, 0, 0, 0, 0, 0, 0, 3] };
            // REGDB_E_CLASSNOTREG.
            if (create(&bogus) != -2147221164) {
                return 3;
            }
        },
        err(e) => {
            return 4;
        },
    }
    return 0;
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


def diagnostics(stdout):
    codes = []
    for line in stdout.splitlines():
        line = line.strip()
        if line.startswith("{"):
            try:
                envelope = json.loads(line)
            except ValueError:
                continue
            codes += [d.get("code") for d in envelope.get("diagnostics", [])]
    return codes


def main():
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.c").write_text(C_SOURCE, encoding="utf-8")
    source = CRUX_SOURCE + WINDOWS_CONST[os.name == "nt"]
    (work / "main.cx").write_text(source, encoding="utf-8")
    lib = work / "vendor" / "ccom"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(work / "twin.c"), "-o", str(work / "twin.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "ccom-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("ccom-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "main=ccom"
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"com-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds (no ole32 on the link line)", built.returncode == 0,
                      built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} N21-N24 counts / casts / status / thread move (exit = failing check)",
               ran.returncode == 0, f"exit {ran.returncode}\n{ran.stdout}{ran.stderr}")
    # The other OS leg (cross-check): std::os::windows::com is platform-neutral, std::os::windows::ole type-checks.
    other = "linux-x64" if os.name == "nt" else "windows-x64"
    crossed = subprocess.run([str(cruxc), "check", str(work / "main.cx"), "--target", other],
                             capture_output=True, text=True, timeout=120, cwd=work)
    expect(f"{other} check of the same program", crossed.returncode == 0,
           crossed.stdout + crossed.stderr)
    if os.name == "nt":
        folder = work / "ole"
        folder.mkdir()
        (folder / "main.cx").write_text(OLE_SOURCE, encoding="utf-8")
        exe = folder / f"ole{EXE}"
        # H9.6: importing std::os::windows::ole links ole32 by itself (no --link-lib); naming it too
        # links it once.
        built = subprocess.run([str(cruxc), "build", str(folder / "main.cx"), "-o", str(exe),
                                "--cache-root", str(folder / "cache")],
                               capture_output=True, text=True, timeout=300, cwd=folder)
        twice = subprocess.run([str(cruxc), "build", str(folder / "main.cx"), "-o",
                                str(folder / f"ole-named{EXE}"), "--link-lib=ole32",
                                "--cache-root", str(folder / "cache-named")],
                               capture_output=True, text=True, timeout=300, cwd=folder)
        expect("ole builds with --link-lib=ole32 named as well", twice.returncode == 0,
               twice.stdout + twice.stderr)
        if expect("ole builds without --link-lib (std module system link)", built.returncode == 0,
                  built.stdout + built.stderr):
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            expect("ole: CoCreateInstance(WIC factory) ok, unknown CLSID fails, not-initialized "
                   "fails (exit = failing check)", ran.returncode == 0,
                   f"exit {ran.returncode}\n{ran.stdout}{ran.stderr}")
    for name, text in NEGATIVES.items():
        if name == "apartment" and os.name != "nt":
            continue
        folder = work / f"neg-{name}"
        folder.mkdir()
        (folder / "main.cx").write_text(text, encoding="utf-8")
        checked = subprocess.run([str(cruxc), "check", str(folder / "main.cx"), "--format", "json"],
                                 capture_output=True, text=True, timeout=120, cwd=folder)
        codes = diagnostics(checked.stdout)
        expect(f"N24 {name}: E0863", checked.returncode != 0 and set(codes) == {"E0863"},
               f"exit {checked.returncode} codes {codes}\n{checked.stdout}{checked.stderr}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all std::os::windows::com checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
