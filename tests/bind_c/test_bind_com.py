"""ctest bind-c-com (H9.3b, native-interop.md `### COM`, D-C71 / D-C72 / D-C75): `crux bind-c --com`.

Usage: python -I tests/bind_c/test_bind_com.py <crux> <cruxc> <work_dir>

Windows: binds tests/bind_c/fixture/com.h (CINTERFACE shape) with com-overlay.toml, compares the
output with the golden, then calls a C++ implementation (virtual methods: the real MSVC member
ABI, so the 8-byte `Pair` result proves the member form) through the generated wrappers, O0 and
O2: HRESULT -> `fails`, `status` value, member-form + explicit `RetVal` records (56 B `Desc`),
typed and `riid` / `void**` out-parameters adopted as `Com<T>` with exact reference counts.
Every OS: `--com` with a non-Windows target is a clean refusal, nothing written; a conflicting
DEFINE_GUID drops the IID (never guessed).
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
FIXTURE = HERE / "fixture"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""

TWIN = r"""
#include <stdint.h>

struct Guid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
struct Pair { int32_t x, y; };
struct Desc { uint64_t a; uint32_t b, c; uint64_t d[5]; };

static const Guid IID_IUnknown = {0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const Guid IID_ICounter = {0x11223344, 0x5566, 0x7788, {1, 2, 3, 4, 5, 6, 7, 8}};
static uint32_t g_refs;

static bool same(const Guid *a, const Guid *b) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (unsigned i = 0; i < sizeof(Guid); ++i)
        if (x[i] != y[i]) return false;
    return true;
}

/* Declared like the C++ half of a MIDL header: the vtable order is com.h's ICounterVtbl. */
struct Counter {
    virtual int32_t __stdcall QueryInterface(const Guid *iid, void **out) {
        if (same(iid, &IID_IUnknown) || same(iid, &IID_ICounter)) {
            AddRef();
            *out = this;
            return 0;
        }
        *out = nullptr;
        return (int32_t)0x80004002;
    }
    virtual uint32_t __stdcall AddRef() { return g_refs = ++refs; }
    virtual uint32_t __stdcall Release() { return g_refs = --refs; }
    virtual int32_t __stdcall Add(int n, int *out) {
        if (n < 0) return (int32_t)0x80070057;
        total += n;
        *out = total;
        return 0;
    }
    virtual int32_t __stdcall Poll() { return total > 10 ? 0x087A0001 : 0; }
    virtual Pair __stdcall GetPair(int scale) { return Pair{total * scale, -7}; }
    virtual Desc __stdcall GetDesc() {
        return Desc{0x1122334455667788ull, (uint32_t)total, 56, {0, 0, 0, 0, 99}};
    }
    virtual uint32_t __stdcall Count() { return (uint32_t)total; }
    virtual void __stdcall Reset() { total = 0; }
    virtual int32_t __stdcall Clone(Counter **out) {
        AddRef();
        *out = this;
        return 0;
    }
    virtual int32_t __stdcall Query(int tag, const Guid *iid, void **out) {
        if (tag == 0) {
            *out = nullptr;
            return (int32_t)0x80004005; /* E_FAIL */
        }
        return QueryInterface(iid, out);
    }
    uint32_t refs = 0;
    int32_t total = 0;
};

static Counter the_counter;

extern "C" Counter *counter_make() {
    the_counter.refs = g_refs = 1;
    return &the_counter;
}
extern "C" uint32_t counter_refs() { return g_refs; }

/* H9.3d (D-C398): drive a Crux-implemented ICounter (bind-c --com-implement) through the C++
   member ABI: virtual calls, the hidden RetVal of GetPair / GetDesc. 0 = all pass. */
extern "C" int counter_drive(Counter *c) {
    int total = 0;
    if (c->Add(5, &total) != 0 || total != 5) return 1;
    if (c->Add(-1, &total) != (int32_t)0x80070057) return 2;
    Pair p = c->GetPair(3);
    if (p.x != 15 || p.y != -7) return 3;
    Desc d = c->GetDesc();
    if (d.a != 0x1122334455667788ull || d.b != 5 || d.c != 56 || d.d[4] != 99) return 4;
    if (c->Count() != 5 || c->Poll() != 0) return 5;
    c->Reset();
    if (c->Count() != 0) return 6;
    void *out = (void *)1;
    if (c->QueryInterface(&IID_ICounter, &out) != 0 || out != c || c->Release() != 1) return 7;
    if (c->QueryInterface(&IID_IUnknown, &out) != 0 || out != c || c->Release() != 1) return 8;
    const Guid other = {1, 2, 3, {0}};
    out = (void *)1;
    if (c->QueryInterface(&other, &out) != (int32_t)0x80004002 || out != nullptr) return 9;
    if (c->AddRef() != 2 || c->Release() != 1) return 10;
    if (c->Query(0, &IID_ICounter, &out) != (int32_t)0x80004005 || out != nullptr) return 11;
    return 0;
}

/* H9.3 Bstr: IText over the real oleaut32 allocator (the Crux side links oleaut32 through
   std::os::windows::bstr; nothing here names the library). */
extern "C" __declspec(dllimport) wchar_t *__stdcall SysAllocStringLen(const wchar_t *, unsigned);
extern "C" __declspec(dllimport) unsigned __stdcall SysStringLen(wchar_t *);
struct MemoryCounters {
    unsigned long cb, faults;
    size_t peak_ws, ws, peak_paged, paged, peak_nonpaged, nonpaged, commit, peak_commit;
};
extern "C" __declspec(dllimport) void *__stdcall GetCurrentProcess();
extern "C" __declspec(dllimport) int __stdcall K32GetProcessMemoryInfo(void *, MemoryCounters *,
                                                                     unsigned long);
static const Guid IID_IText = {0x99aabbcc, 0xddee, 0xff00,
                               {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80}};

struct Text {
    virtual int32_t __stdcall QueryInterface(const Guid *iid, void **out) {
        if (same(iid, &IID_IUnknown) || same(iid, &IID_IText)) {
            *out = this;
            return 0;
        }
        *out = nullptr;
        return (int32_t)0x80004002;
    }
    virtual uint32_t __stdcall AddRef() { return 2; }
    virtual uint32_t __stdcall Release() { return 1; }
    virtual int32_t __stdcall Echo(wchar_t *in, wchar_t **out) {
        if (!in) {
            *out = nullptr;
            return 0;
        }
        unsigned n = SysStringLen(in);
        if (n == 4 && in[0] == L'f' && in[1] == L'a' && in[2] == L'i' && in[3] == L'l') {
            *out = nullptr;
            return (int32_t)0x80004005;
        }
        *out = SysAllocStringLen(in, n);
        return *out ? 0 : (int32_t)0x8007000E;
    }
    virtual uint32_t __stdcall Length(wchar_t *value) { return value ? SysStringLen(value) : 0; }
    virtual int32_t __stdcall Name(wchar_t **out) {
        *out = SysAllocStringLen(L"twin", 4);
        return 0;
    }
};

static Text the_text;
extern "C" Text *text_make() { return &the_text; }
/* Private commit in MiB (leak trace: a leaked BSTR per round trip shows up here). */
extern "C" uint32_t text_commit_mib() {
    MemoryCounters m = {};
    m.cb = sizeof m;
    K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    return (uint32_t)(m.commit >> 20);
}
"""

MAIN = """module main;

import bound;
import bound::Desc;
import bound::ICounter;
import bound::IText;
import bound::Pair;
import std::atomic::Atomic;
import std::collection::ArrayList;
import std::memory;
import std::os::windows::bstr::Bstr;
import std::os::windows::com;
import std::os::windows::com::Com;
import std::os::windows::com::IUnknown;

extern C fn counter_make(): ICounter*;
extern C fn counter_refs(): u32;
extern C fn counter_drive(c: ICounter*): c_int;
extern C fn text_make(): IText*;
extern C fn text_commit_mib(): u32;

fn refs(): u32 {
    // SAFETY: reads a C counter.
    unsafe {
        return counter_refs();
    }
}

fn make(): Com<ICounter> {
    // SAFETY: a fresh reference for us.
    unsafe {
        return Com<ICounter>.from_raw(counter_make());
    }
}

fn commit_mib(): u32 {
    // SAFETY: reads a C counter.
    unsafe {
        return text_commit_mib();
    }
}

fn make_text(): Com<IText> {
    // SAFETY: a fresh reference for us.
    unsafe {
        return Com<IText>.from_raw(text_make());
    }
}

// ok(index of the first failing check), 0 = all pass. H9.3e: every wrapper call is safe code.
fn run(): i32 fails com::HResult {
    let c = make();
    var total: c_int = 0;
    try c.get().Add(5, &mut total);
    if (total != 5) {
        return ok(1);
    }
    if ((try c.get().Poll()).code() != com::S_OK) {
        return ok(2);
    }
    try c.get().Add(10, &mut total);
    if ((try c.get().Poll()).code() != 0x087A0001) {
        return ok(3);
    }
    match c.get().Add(-1, &mut total) {
        ok() => {
            return ok(4);
        },
        err(e) => {
            if (e.code() != -2147024809) {
                return ok(5);
            }
        },
    }
    let p = c.get().GetPair(3);
    if (p.x != 45 || p.y != -7) {
        return ok(6);
    }
    let d = c.get().GetDesc();
    if (d.a != 0x1122334455667788 || d.b != 15 || d.c != 56 || d.d[4] != 99) {
        return ok(7);
    }
    if (c.get().Count() != 15) {
        return ok(8);
    }
    c.get().Reset();
    if (c.get().Count() != 0) {
        return ok(9);
    }
    {
        let k = try c.get().Clone();
        if (refs() != 2) {
            return ok(10);
        }
    }
    if (refs() != 1) {
        return ok(11);
    }
    {
        let u = try c.get().Query<IUnknown>(1);
        if (refs() != 2) {
            return ok(12);
        }
    }
    match c.get().Query<ICounter>(0) {
        ok(q) => {
            return ok(13);
        },
        err(e) => {
            if (e.code() != com::E_FAIL) {
                return ok(14);
            }
        },
    }
    if (refs() != 1) {
        return ok(15);
    }
    return text_checks();
}

fn text(units: Slice<u16>): Bstr {
    match Bstr.from_units(units) {
        ok(b) => {
            return move b;
        },
        err(e) => {
            return Bstr.empty();
        },
    }
}

// H9.3 Bstr: [in] borrow, callee-allocated [out] (BSTR* and LPBSTR), embedded NUL, null, a
// failing call, and a leak trace (20000 round trips of 16 KiB strings).
fn text_checks(): i32 fails com::HResult {
    let t = make_text();
    let nul: u16[3] = [104, 0, 105];
    let b = text(nul[..]);
    if (t.get().Length(&b) != 3) {
        return ok(30);
    }
    let e = try t.get().Echo(&b);
    if (e.len() != 3 || e.units()[1] != 0 || e.units()[2] != 105) {
        return ok(31);
    }
    let empty = Bstr.empty();
    let none = try t.get().Echo(&empty);
    if (!none.is_empty() || none.as_raw() != null) {
        return ok(32);
    }
    if (t.get().Length(&empty) != 0) {
        return ok(33);
    }
    let fail: u16[4] = [102, 97, 105, 108];
    let failing = text(fail[..]);
    match t.get().Echo(&failing) {
        ok(v) => {
            return ok(34);
        },
        err(f) => {
            if (f.code() != com::E_FAIL) {
                return ok(35);
            }
        },
    }
    let name = try t.get().Name();
    if (name.to_string() != "twin") {
        return ok(36);
    }
    // to_string is lossy: one U+FFFD per unpaired surrogate (a pair stays one code point).
    let lone: u16[6] = [104, 0xD800, 105, 0xD83D, 0xDE00, 0xDC00];
    let l = text(lone[..]);
    if (l.to_string() != "h\\u{FFFD}i\\u{1F600}\\u{FFFD}") {
        return ok(39);
    }
    // Past MAX_UNITS the u32 byte prefix would overflow: refused before any unit is read
    // (the over-long slice is never touched).
    var huge = lone[..];
    // SAFETY: from_units reads only len() before its guard refuses the slice.
    unsafe {
        huge = Slice.from_raw_parts(&lone, &raw lone[0], 2147483648);
    }
    match Bstr.from_units(huge) {
        ok(v) => {
            return ok(40);
        },
        err(e) => {
            match e {
                .out_of_memory => {
                    return ok(41);
                },
                .invalid_layout => {},
            }
        },
    }
    var big = ArrayList<u16>.new();
    for (var i: usize = 0; i < 8192; i += 1) {
        big.push(97);
    }
    let before = commit_mib();
    for (var round: u32 = 0; round < 20000; round += 1) {
        let x = text(big.as_slice());
        let y = try t.get().Echo(&x);
        if (y.len() != 8192) {
            return ok(37);
        }
    }
    if (commit_mib() > before + 32) {
        return ok(38);
    }
    return ok(0);
}

// H9.3d (D-C398): a Crux ICounter (bind-c --com-implement ICounter) the C++ twin drives.
struct CruxCounter impl bound::ICounterImpl {
    total: Atomic<i32>;
}

fn CruxCounter.Add(self: &CruxCounter, n: c_int, total: c_int*?): bound::HRESULT {
    if (n < 0) {
        return -2147024809; // E_INVALIDARG
    }
    let now = self.total.load() + n;
    self.total.store(now);
    if let out = total {
        // SAFETY: an optional out total, written when given.
        unsafe {
            out.write(now);
        }
    }
    return 0;
}

fn CruxCounter.Poll(self: &CruxCounter): bound::HRESULT {
    return 0;
}

fn CruxCounter.GetPair(self: &CruxCounter, result: Pair*, scale: c_int): Pair* {
    // SAFETY: the member-form hidden result slot the caller passes (never null).
    unsafe {
        result.write(Pair { x: self.total.load() * scale, y: -7 });
    }
    return result;
}

fn CruxCounter.GetDesc(self: &CruxCounter, RetVal: Desc*?): Desc*? {
    if let out = RetVal {
        // SAFETY: the caller's result slot.
        unsafe {
            out.write(Desc { a: 0x1122334455667788, b: self.total.load() as c_uint, c: 56,
                             d: [0, 0, 0, 0, 99] });
        }
    }
    return RetVal;
}

fn CruxCounter.Count(self: &CruxCounter): bound::UINT {
    return self.total.load() as c_uint;
}

fn CruxCounter.Reset(self: &CruxCounter) {
    self.total.store(0);
}

fn CruxCounter.Clone(self: &CruxCounter, ppCounter: ICounter**?): bound::HRESULT {
    return -2147467263; // E_NOTIMPL
}

fn CruxCounter.Query(self: &CruxCounter, tag: c_int, riid: bound::REFIID?, ppv: void**?): bound::HRESULT {
    if let out = ppv {
        // SAFETY: a non-null out slot is writable.
        unsafe {
            memory::transmute<OptSlot>(out).write(null);
        }
    }
    return -2147467259; // E_FAIL
}

type OptSlot = (void*?)*;

fn served(): i32 {
    let c = ICounter.implement(CruxCounter { total: Atomic<i32>.new(0) });
    // SAFETY: the twin drives the object only during the call; c holds a reference throughout.
    unsafe {
        return counter_drive(c.as_raw());
    }
}

fn main(): i32 {
    match run() {
        ok(v) => {
            if (v != 0) {
                return v;
            }
            let s = served();
            if (s != 0) {
                return 200 + s;
            }
            return 0;
        },
        err(e) => {
            return 100;
        },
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


UNSAFE_HEAD = """module main;

import bound::ICounter;
import bound::ISized;
import std::os::windows::com;
import std::os::windows::com::Com;

"""

UNSAFE_TAIL = """
fn main(): i32 {
    return 0;
}
"""

# H9.3e RED cases: safe code reaches a COM vtable only through a Com<X> a COM call gave it.
UNSAFE_CASES = {
    # An unproved (raw-pointer) wrapper stays `unsafe fn`.
    "raw_call": ("E0830", """fn raw(s: &Com<ISized>): i32 fails com::HResult {
    try s.get().GetMany(0, null);
    return ok(0);
}
"""),
    # The struct is sealed: no literal names its private fields.
    "forged_literal": ("E0111", """fn forged(c: &Com<ICounter>): u32 {
    let fake = ICounter { lpVtbl: c.get().lpVtbl, com_seal: com::Sealed {} };
    return fake.Count();
}
"""),
    # Sealed = not Copy: no copy of the object outlives its Com<X>.
    "copy_out": ("E0205", """fn copy(c: &Com<ICounter>): u32 {
    let x = *c.get();
    return x.Count();
}
"""),
    # A user struct cannot claim to be an interface without an audited `impl unsafe`.
    "safe_impl": ("E0422", """struct Fake impl com::Interface {
    lpVtbl: const void*;
}

fn Fake.iid(): com::Guid {
    return ICounter.iid();
}
"""),
}

GUID_ONLY_MAIN = """module main;

import bound;

fn main(): i32 {
    return 0;
}
"""


def bind(crux, out, target, extra=(), header="com.h", overlay="com-overlay.toml"):
    args = [str(crux), "bind-c", "--header", str(FIXTURE / header), "--module", "bound",
            "--target", target, "--out", str(out), "--overlay",
            str(FIXTURE / overlay)] + list(extra)
    return subprocess.run(args, capture_output=True, text=True, timeout=120)


def main():
    crux, cruxc, work = (Path(a).resolve() for a in sys.argv[1:4])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    linux = bind(crux, work / "linux.cx", "linux-x64", ["--com"])
    expect("--com with a linux target refused, nothing written",
           linux.returncode == 1 and "--com binds Windows COM interfaces" in linux.stderr and
           not (work / "linux.cx").exists(), linux.stdout + linux.stderr)
    plain = bind(crux, work / "plain.cx", "linux-x64")
    expect("same header binds without --com on linux", plain.returncode == 0, plain.stderr)
    alone = bind(crux, work / "alone.cx", "windows-x64", ["--com-implement", "ICounter"])
    expect("H9.3d: --com-implement without --com refused",
           alone.returncode == 1 and "--com-implement needs --com" in alone.stderr,
           alone.stdout + alone.stderr)
    # H9.3d (D-C398): opt-in servers; an IID-less or unknown name is a reported skip.
    served = bind(crux, work / "served.cx", "windows-x64",
                  ["--com", "--com-implement", "ICounter", "--com-implement", "IOrphan",
                   "--com-implement", "INope"])
    if expect("bind-c --com-implement ICounter IOrphan INope", served.returncode == 0,
              served.stdout + served.stderr):
        text = (work / "served.cx").read_text(encoding="utf-8")
        expect("ICounterImpl + ICounter.implement emitted",
               "\npub interface ICounterImpl {\n" in text and
               "\npub fn ICounter.implement<T: ICounterImpl + Share + Transfer>(value: T): "
               "com::Com<ICounter> {" in text and
               "let iids: com::Guid[1] = [ICounter.iid()];" in text)
        expect("IOrphan (no IID) and INope (unbound) are reported skips, nothing emitted",
               "IOrphanImpl" not in text and "interface IOrphan: no Crux implementation" in
               served.stderr and "INope: --com-implement names no bound COM interface" in
               served.stderr, served.stderr)
    # D-C399: QueryInterface answers only listed bases (ITwin has IBase's shape, unrelated);
    # an unnamed C parameter's argN fallback never reuses a C name (`arg2`).
    based = bind(crux, work / "based.cx", "windows-x64",
                 ["--com", "--com-implement", "IDerived:IBase", "--com-implement", "IBase:IDerived"],
                 header="com-bases.h")
    if expect("bind-c --com-implement IDerived:IBase", based.returncode == 0,
              based.stdout + based.stderr):
        text = (work / "based.cx").read_text(encoding="utf-8")
        expect("IDerived QI answers IBase, never same-shape ITwin",
               "let iids: com::Guid[2] = [IDerived.iid(), IBase.iid()];" in text and
               "ITwin.iid()" not in text.split("IDerivedImpl", 1)[-1], text)
        expect("argN fallback skips a taken C name",
               "fn Get(self: &Self, arg2: c_int, arg2_: c_int): HRESULT;" in text, text)
        expect("a base that is not a vtable prefix is a reported skip",
               "IBaseImpl" not in text and "base IDerived is no bound COM interface" in
               based.stderr, based.stderr)
    twice = bind(crux, work / "twice.cx", "windows-x64",
                 ["--com", "--com-implement", "IDerived", "--com-implement", "IDerived:IBase"],
                 header="com-bases.h")
    expect("one interface named twice refused",
           twice.returncode == 2 and "--com-implement names IDerived twice" in twice.stderr,
           twice.stderr)
    if os.name != "nt":
        print("SKIP Windows legs (COM objects need a Windows host)")
    else:
        windows_legs(crux, cruxc, work)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all bind-c --com checks pass")
    return 0


def wrapper_line(text, method):
    """The `pub [unsafe] fn I.M(` line of one wrapper, else empty."""
    for line in text.splitlines():
        if line.startswith((f"pub fn {method}(", f"pub fn {method}<",
                            f"pub unsafe fn {method}(", f"pub unsafe fn {method}<")):
            return line
    return ""


def status_legs(crux, work):
    """RF2.d.4 (F-032, D-C386): `[[status]]` on a base interface covers derived interfaces."""
    out = work / "status" / "bound.cx"
    out.parent.mkdir()
    ran = bind(crux, out, "windows-x64", ["--com"], header="com-status.h",
               overlay="com-status-overlay.toml")
    text = out.read_text(encoding="utf-8") if ran.returncode == 0 else ""
    if not expect("bind-c --com com-status.h", ran.returncode == 0, ran.stdout + ran.stderr):
        return
    status = ": com::HResult fails com::HResult {"
    expect("[[status]] ISwap.Present returns the success code",
           wrapper_line(text, "ISwap.Present") ==
           "pub fn ISwap.Present(self: &ISwap, SyncInterval: UINT, Flags: UINT)" + status, text)
    expect("derived ISwap3.Present inherits the base [[status]] entry",
           wrapper_line(text, "ISwap3.Present") ==
           "pub fn ISwap3.Present(self: &ISwap3, SyncInterval: UINT, Flags: UINT)" + status and
           "return com::status(((*self.lpVtbl).Present)(com_this, SyncInterval, Flags) as i32);"
           in text, text)
    expect("other methods and unrelated interfaces keep com::require",
           wrapper_line(text, "ISwap3.Present1").endswith(" fails com::HResult {") and
           status not in wrapper_line(text, "ISwap3.Present1") and
           status not in wrapper_line(text, "ISwap.ResizeBuffers") and
           status not in wrapper_line(text, "IOther.Present") and
           wrapper_line(text, "IOther.Present").endswith(" fails com::HResult {"), text)


def unsound_legs(crux, work):
    """H9.3e verifier round (D-C358..D-C361): annotations that understate the callee's reach."""
    out = work / "unsound" / "bound.cx"
    out.parent.mkdir()
    ran = bind(crux, out, "windows-x64", ["--com"], header="com-unsound.h",
               overlay="com-unsound-overlay.toml")
    text = out.read_text(encoding="utf-8") if ran.returncode == 0 else ""
    if not expect("bind-c --com com-unsound.h", ran.returncode == 0, ran.stdout + ran.stderr):
        return

    def unsafe(method):
        return wrapper_line(text, f"IHole.{method}").startswith("pub unsafe fn ")

    def safe(method):
        return wrapper_line(text, f"IHole.{method}").startswith("pub fn ")

    expect("MIDL-sized trailing `Y**` / `BSTR*` keep the raw array parameter (unsafe)",
           unsafe("SetMany") and "items: IHole**?" in wrapper_line(text, "IHole.SetMany") and
           unsafe("Names") and "names: BSTR*?" in wrapper_line(text, "IHole.Names"), text)
    expect("unannotated trailing `Y**` / `BSTR*` result forms are `unsafe fn`",
           unsafe("Bare") and "com::Com<IHole>" in wrapper_line(text, "IHole.Bare") and
           unsafe("BareText") and "bstr::Bstr" in wrapper_line(text, "IHole.BareText"), text)
    expect("`__RPC__deref_out_opt` single out slots stay the safe result forms",
           wrapper_line(text, "IHole.One") ==
           "pub fn IHole.One(self: &IHole): com::Com<IHole> fails com::HResult {" and
           wrapper_line(text, "IHole.OneText") ==
           "pub fn IHole.OneText(self: &IHole): bstr::Bstr fails com::HResult {", text)
    expect("a count-like integer beside a SAL pointer keeps it raw (unsafe)",
           unsafe("SetTargets") and unsafe("SetSized") and unsafe("GetCounted"), text)
    expect("overlay [[single]] proves a counted pointer; no count = proved",
           wrapper_line(text, "IHole.SetOne") ==
           "pub fn IHole.SetOne(self: &IHole, NumViews: UINT, pTarget: &HOLE_POINT) {" and
           wrapper_line(text, "IHole.SetAt") ==
           "pub fn IHole.SetAt(self: &IHole, Index: UINT, pTarget: &HOLE_POINT) {", text)
    for method in ("Write", "View", "Jump", "Slot", "Token", "GetHandle"):
        expect(f"address-like value keeps IHole.{method} unsafe", unsafe(method),
               wrapper_line(text, f"IHole.{method}"))
    expect("F-029: an anonymous inner union / struct holding an address or raw pointer keeps "
           "the wrapper unsafe; a pointer-free one stays safe",
           unsafe("Prebuild") and unsafe("SetRange") and
           wrapper_line(text, "IHole.SetPlain") ==
           "pub fn IHole.SetPlain(self: &IHole, pDesc: &HOLE_PLAIN_DESC) {", text)
    expect("non-const character pointers stay raw in every direction",
           unsafe("Rename") and unsafe("Fill") and unsafe("Mark") and
           "&mut WCHAR" not in text and "&mut c_char" not in text, text)
    # D-C362: the aggregation outer unknown is kept by the callee without AddRef.
    for method, outer in (("Make", "pUnkOuter"), ("MakeCall", "pCtrlUnk"),
                          ("MakeLic", "pUnkOuter_"), ("Aggregate", "punkOuter"),
                          ("Control", "pUnkControlling"), ("Controlled", "controllingUnknown"),
                          ("Wrap", "OuterObject"), ("WrapOuter", "pOuter")):
        expect(f"aggregation outer keeps IHole.{method} unsafe, `{outer}` a raw pointer",
               unsafe(method) and f"{outer}: IHole*?" in wrapper_line(text, f"IHole.{method}"),
               wrapper_line(text, f"IHole.{method}"))
    # D-C363: retention is not in a header, so an interface borrow is default-deny; the borrow
    # type stays (`&X` / `(&X)?`), only an [[addref]] entry makes the wrapper safe.
    expect("an interface argument without [[addref]] keeps the wrapper unsafe (retention)",
           wrapper_line(text, "IHole.Keep") ==
           "pub unsafe fn IHole.Keep(self: &IHole, pObject: &IHole) {" and
           wrapper_line(text, "IHole.KeepOpt") ==
           "pub unsafe fn IHole.KeepOpt(self: &IHole, pObject: (&IHole)?) {" and
           wrapper_line(text, "IHole.Use") ==
           "pub unsafe fn IHole.Use(self: &IHole, pSink: &IHole) {",
           text)
    expect("[[addref]] per method / per interface (`*`) proves the borrow",
           wrapper_line(text, "IHole.Advise") ==
           "pub fn IHole.Advise(self: &IHole, pSink: &IHole, pCookie: &mut ULONG) fails "
           "com::HResult {" and
           wrapper_line(text, "IVouch.Attach") ==
           "pub fn IVouch.Attach(self: &IVouch, pHole: &IHole) {" and
           wrapper_line(text, "IVouch.AttachOpt") ==
           "pub fn IVouch.AttachOpt(self: &IVouch, pHole: (&IHole)?) {", text)
    expect("[[addref]] never proves an aggregation outer",
           wrapper_line(text, "IVouch.Outer") ==
           "pub unsafe fn IVouch.Outer(self: &IVouch, pUnkOuter: IHole*?) {",
           wrapper_line(text, "IVouch.Outer"))
    expect("every IHole wrapper is accounted for",
           all(wrapper_line(text, f"IHole.{m}") for m in (
               "SetMany", "Names", "Bare", "BareText", "One", "OneText", "SetTargets",
               "SetSized", "GetCounted", "SetOne", "SetAt", "Write", "View", "Jump", "Slot",
               "Token", "GetHandle", "Rename", "Fill", "Mark", "Make", "MakeCall", "MakeLic",
               "Aggregate", "Control", "Controlled", "Wrap", "WrapOuter", "Keep", "KeepOpt",
               "Use", "Advise", "Prebuild", "SetRange", "SetPlain")), text)
    typo = work / "unsound" / "typo.toml"
    typo.write_text('schema = 1\n[[single]]\ninterface = "IHole"\nmethod = "SetOne"\n'
                    'param = "pTargte"\n[[address]]\ntype = "HOLE_TOKNE"\n'
                    '[[addref]]\ninterface = "IHole"\nmethod = "Advize"\nreason = "typo"\n'
                    '[[addref]]\ninterface = "IHole"\nmethod = "SetAt"\nreason = "no interface"\n'
                    '[[addref]]\ninterface = "IVouhc"\nmethod = "*"\nreason = "typo"\n',
                    encoding="utf-8")
    ran = bind(crux, work / "unsound" / "typo.cx", "windows-x64", ["--com"],
               header="com-unsound.h", overlay=typo)
    typo_text = ((work / "unsound" / "typo.cx").read_text(encoding="utf-8")
                 if ran.returncode == 0 else "")
    expect("overlay [[single]] / [[address]] typos are reported, the wrapper stays unsafe",
           "no such COM parameter IHole.SetOne.pTargte" in typo_text and
           "HOLE_TOKNE" in typo_text and wrapper_line(typo_text, "IHole.SetOne").startswith("pub unsafe fn "),
           ran.stdout + ran.stderr + typo_text)
    expect("[[addref]] typos / entries vouching nothing are reported; nothing is proved",
           "IHole.Advize" in typo_text and "IHole.SetAt" in typo_text and
           "IVouhc.*" in typo_text and
           wrapper_line(typo_text, "IHole.Advise").startswith("pub unsafe fn ") and
           wrapper_line(typo_text, "IVouch.Attach").startswith("pub unsafe fn "),
           ran.stdout + ran.stderr + typo_text)
    for bad, why in (('method = "Advise"\n', "reason missing"),
                     ('method = "Advise"\nreason = ""\n', "empty reason"),
                     ('method = "A*"\nreason = "x"\n', "method not an identifier or *"),
                     ('method = "Advise"\nreason = "x"\nparam = "p"\n', "unknown key"),
                     ('method = "Advise"\nreason = "x"\n[[addref]]\ninterface = "IHole"\n'
                      'method = "Advise"\nreason = "y"\n', "listed twice")):
        bad_toml = work / "unsound" / "bad.toml"
        bad_toml.write_text('schema = 1\n[[addref]]\ninterface = "IHole"\n' + bad,
                            encoding="utf-8")
        ran = bind(crux, work / "unsound" / "bad.cx", "windows-x64", ["--com"],
                   header="com-unsound.h", overlay=bad_toml)
        expect(f"[[addref]] refused: {why}", ran.returncode != 0 and "[[addref]]" in ran.stderr,
               ran.stdout + ran.stderr)


def windows_legs(crux, cruxc, work):
    bound = work / "bound.cx"
    # H9.3d: the golden includes the ICounter server (ICounterImpl, thunks, implement).
    ran = bind(crux, bound, "windows-x64", ["--com", "--com-implement", "ICounter"])
    if not expect("bind-c --com windows-x64", ran.returncode == 0, ran.stdout + ran.stderr):
        return
    golden = FIXTURE / "com.windows-x64.cx.golden"
    text = bound.read_text(encoding="utf-8")
    expect("output == golden", text == golden.read_text(encoding="utf-8"),
           f"re-record: copy {bound} to {golden}")
    expect("conflicting DEFINE_GUID drops the IID",
           "IID_IOrphan is defined twice with different values" in text and
           "IOrphan impl unsafe com::Interface" not in text and "IOrphan.iid" not in text)
    expect("MIDL_INTERFACE text gives IMidl's IID",
           "IMidl impl unsafe com::Interface" in text and
           "data1: 0xa1b2c3d4, data2: 0xe5f6, data3: 0x718, data4: [0x29, 0x3a, 0x4b, 0x5c, "
           "0x6d, 0x7e, 0x8f, 0x90]" in text)
    expect("an unbindable slot stays layout-only; later slots keep their wrappers",
           "    /// Not bound (see the skip line); layout only.\n    pub Take: void*?;\n" in text
           and "pub fn IMidl.After(" in text and "IMidl.Take(" not in text, text)
    expect("a pointer to an unbound record degrades to an untyped pointer in a slot",
           "pub unsafe fn IMidl.Peek(self: &IMidl, value: (const void*)?) fails com::HResult"
           in text, text)
    expect("RF1.e: an anonymous union member binds as a named inner c union; slot typed",
           "pub c union Barrier_0 {\n    pub Transition: TransitionB;\n"
           "    pub Aliasing: AliasingB;\n}" in text and
           "    pub Flags: c_int;\n    pub anonymous: Barrier_0;\n}" in text and
           "pub unsafe fn IMidl.ResourceBarrier(self: &IMidl, n: UINT, barriers: "
           "(const Barrier*)?)" in text, text)
    expect("H9.3e: interface structs are sealed and an unsafe com::Interface impl",
           "pub struct ICounter impl unsafe com::Interface {\n"
           "    lpVtbl: const ICounterVtbl*;\n    com_seal: com::Sealed;\n}" in text and
           "pub lpVtbl" not in text, text)
    expect("H9.3e: proved wrappers are safe; `_Out_ int*` is `&mut c_int`",
           "pub fn ICounter.Add(self: &ICounter, n: c_int, total: &mut c_int) fails "
           "com::HResult" in text and
           "pub fn ICounter.Count(self: &ICounter): UINT" in text and
           "pub fn ICounter.Query<U: com::Interface>(self: &ICounter, tag: c_int): com::Com<U>"
           in text, text)
    expect("a sized `_Out_writes_(n) Y**` keeps raw parameters; `_COM_Outptr_` is a Com<Y>",
           "pub unsafe fn ISized.GetMany(self: &ISized, n: UINT, items: ISized**?) fails "
           "com::HResult" in text and
           "pub fn ISized.GetOne(self: &ISized): com::Com<ISized> fails com::HResult"
           in text, text)
    expect("BSTR [in] = &bstr::Bstr borrow; BSTR* / LPBSTR [out] = owned bstr::Bstr",
           "pub fn IText.Echo(self: &IText, in: &bstr::Bstr): bstr::Bstr fails "
           "com::HResult" in text and
           "pub fn IText.Length(self: &IText, value: &bstr::Bstr): UINT" in text and
           "pub fn IText.Name(self: &IText): bstr::Bstr fails com::HResult" in text and
           "import std::os::windows::bstr;" in text, text)
    sized = work / "sized" / "bound.cx"
    sized.parent.mkdir()
    ran = bind(crux, sized, "windows-x64", ["--com"], header="com-sized.h")
    sized_text = sized.read_text(encoding="utf-8") if ran.returncode == 0 else ""
    expect("`_Inout_updates_(n)` / `_Outptr_result_buffer_(n)` slots keep raw parameters too",
           "pub unsafe fn IBuf.Update(self: &IBuf, n: UINT, items: IBuf**?) fails com::HResult"
           in sized_text and
           "pub unsafe fn IBuf.Fill(self: &IBuf, n: UINT, items: IBuf**?) fails com::HResult"
           in sized_text and
           "pub fn IBuf.GetOne(self: &IBuf): com::Com<IBuf> fails com::HResult"
           in sized_text, ran.stdout + ran.stderr + sized_text)
    expect("`_Inout_ BSTR*` keeps the raw pointer (unsafe); `_Out_ BSTR*` is the owned Bstr",
           "pub unsafe fn IBuf.Swap(self: &IBuf, text: BSTR*?) fails com::HResult" in sized_text
           and "pub fn IBuf.Take(self: &IBuf): bstr::Bstr fails com::HResult" in sized_text,
           sized_text)
    # IBuf.Pick borrows an interface no [[addref]] vouches for (D-C363): unsafe, same types.
    expect("H9.3e: `__RPC__out` / `__RPC__in(_opt)` prove; sized or unannotated stay unsafe",
           "pub fn IBuf.Size(self: &IBuf, w: &mut UINT, h: &mut UINT) fails com::HResult"
           in sized_text and
           "pub unsafe fn IBuf.Pick(self: &IBuf, other: (&IBuf)?, vendor: (&GUID)?, kind: &GUID) "
           "fails com::HResult" in sized_text and
           "pub unsafe fn IBuf.Load(self: &IBuf, items: (const UINT*)?, n: UINT)" in sized_text
           and "pub unsafe fn IBuf.Note(self: &IBuf, noted: UINT*?)" in sized_text, sized_text)
    expect("a NUL-terminated `__RPC__in LPCWSTR` is never a proved one-element borrow",
           "pub unsafe fn IBuf.Open(self: &IBuf, name: LPCWSTR?) fails com::HResult" in sized_text
           and "&WCHAR" not in sized_text and "&c_ushort" not in sized_text, sized_text)
    expect("MIDL `__RPC__deref_inout_opt[_string] BSTR*` keeps the raw pointer like `_Inout_`",
           "pub unsafe fn IBuf.Edit(self: &IBuf, text: BSTR*?) fails com::HResult" in sized_text
           and "pub unsafe fn IBuf.Edit2(self: &IBuf, text: BSTR*?) fails com::HResult"
           in sized_text, sized_text)
    unsound_legs(crux, work)
    status_legs(crux, work)
    drop = work / "drop" / "bound.cx"
    drop.parent.mkdir()
    ran = bind(crux, drop, "windows-x64", ["--com"], header="com-drop.h")
    drop_text = drop.read_text(encoding="utf-8") if ran.returncode == 0 else ""
    expect("a dropped wrapper with a BSTR parameter leaves no bstr import",
           "method Mixed: of IDrop: parameter names collide" in drop_text and
           "import std::os::windows::bstr;" not in drop_text, ran.stdout + ran.stderr + drop_text)
    typo = work / "typo.cx"
    ran = bind(crux, typo, "windows-x64", ["--com"], overlay="com-typo-overlay.toml")
    typo_text = typo.read_text(encoding="utf-8") if ran.returncode == 0 else ""
    expect("overlay entries naming nothing bound are reported, not dropped",
           ran.returncode == 0 and
           "// overlay ICounterr: no such COM interface bound" in typo_text and
           "// overlay ICounter: no such COM method ICounter.Pol bound" in typo_text and
           "// overlay no_such_function: no such function" in typo_text and
           "// overlay also_missing: no such function" in typo_text and
           "// overlay com_poke: parameter valu does not exist" in typo_text and
           "// overlay ICounter: no such COM method ICounter.Cnt bound (--com): its unsafe "
           "config is not applied" in typo_text,
           ran.stdout + ran.stderr + typo_text)
    expect("overlay [[unsafe]] keeps a provable wrapper `unsafe fn`",
           "pub unsafe fn ICounter.Count(self: &ICounter): UINT" in typo_text and
           "pub fn ICounter.Reset(self: &ICounter)" in typo_text, typo_text)
    guid = work / "guid" / "bound.cx"
    guid.parent.mkdir()
    ran = bind(crux, guid, "windows-x64", ["--com"], header="com-guid-only.h")
    expect("--com over a header with GUID but no interface imports std::os::windows::com",
           ran.returncode == 0 and "com::Guid" in guid.read_text(encoding="utf-8") and
           "import std::os::windows::com;" in guid.read_text(encoding="utf-8"),
           ran.stdout + ran.stderr)
    (guid.parent / "main.cx").write_text(GUID_ONLY_MAIN, encoding="utf-8")
    built = subprocess.run([str(cruxc), "build", str(guid.parent / "main.cx"), "-o",
                            str(guid.parent / f"guid{EXE}"), "--cache-root",
                            str(work / "cache-guid")],
                           capture_output=True, text=True, timeout=300, cwd=guid.parent)
    expect("the GUID-only module compiles", built.returncode == 0, built.stdout + built.stderr)
    expect("malformed MIDL_INTERFACE uuids give no IID",
           "IBadHex impl unsafe com::Interface" not in text and "IShort impl unsafe com::Interface" not in text
           and "no DEFINE_GUID IID_IShort or MIDL_INTERFACE(..) IShort" in text)
    expect("no Share without a citation; Transfer with it",
           "ICounter impl unsafe Share" not in text and
           "/// Invariant: test twin: refcounts are touched only by the thread holding the "
           "reference\nICounter impl unsafe Transfer;" in text)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "twin.cpp").write_text(TWIN, encoding="utf-8")
    (work / "main.cx").write_text(MAIN, encoding="utf-8")
    lib = work / "vendor" / "ccom"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-x", "c++", "-std=c++17", "-O2", "-fno-exceptions", "-fno-rtti", "-c",
                    str(work / "twin.cpp"), "-o", str(work / "twin.o")], check=True)
    subprocess.run([ar, "rcs", str(lib / "ccom-1.0.a"), str(work / "twin.o")], check=True)
    (lib / "ARCHIVES").write_text("ccom-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test twin\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "main=ccom"
    for name, (code, body) in UNSAFE_CASES.items():
        (work / f"{name}.cx").write_text(UNSAFE_HEAD + body + UNSAFE_TAIL, encoding="utf-8")
        refused = subprocess.run([str(cruxc), "check", str(work / f"{name}.cx")],
                                 capture_output=True, text=True, timeout=300, cwd=work, env=env)
        out = refused.stdout + refused.stderr
        expect(f"safe code: {name} is {code}", refused.returncode != 0 and code in out, out)
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"com-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds against the generated binding", built.returncode == 0,
                      built.stdout + built.stderr):
            continue
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect(f"{level} wrappers vs the C++ member ABI (exit = failing check)",
               result.returncode == 0, f"exit {result.returncode}\n{result.stdout}{result.stderr}")


if __name__ == "__main__":
    sys.exit(main())
