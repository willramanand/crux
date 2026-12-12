"""ctest bind-c (R6a.9a, r6a-os-interop.md Steps 9a, D984 / D985): `crux bind-c` over the
fixture header -> golden module (both x86_64 triples), the golden compiles and runs against a
clang-compiled C TU (host, O0), and the refusals: a file outside the include roots, a Crux
name collision (E0611), libclang absent (named error, other subcommands unaffected, crux
does not import libclang), bad usage. CI.3: `--dylib-table` emits a std::dylib table that loads
from a clang-built library (a missing symbol is named) and refuses bad / colliding names.

Usage: python -I tests/bind_c/test_bind_c.py <crux> <cruxc> <work_dir>
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
FIXTURE = HERE / "fixture"
# One golden per target: a C enum's integer type differs (Windows `int`, SysV `unsigned`).
GOLDENS = {"windows-x64": FIXTURE / "shapes.windows-x64.cx.golden",
           "linux-x64": FIXTURE / "shapes.linux-x64.cx.golden"}
TARGETS = ("windows-x64", "linux-x64")
HOST = "windows-x64" if os.name == "nt" else "linux-x64"

C_SOURCE = r"""
#include "shapes.h"
int shapes_add(int a, int b) { return a + b; }
long long shapes_scale(long long value, short by) { return value * by; }
struct Point shapes_point(int x, int y) { struct Point p = {x, y}; return p; }
double shapes_area(Rect r) { return r.size.width * r.size.height + r.origin.x + r.tag[3]; }
size_t shapes_length(const char *text) { size_t n = 0; while (text && text[n]) n++; return n; }
shape_id shapes_count(const struct Node *head) {
    shape_id n = 0;
    for (; head; head = head->next) n += head->id;
    return n;
}
void shapes_fill(int *out, size_t count, int value) { for (size_t i = 0; i < count; i++) out[i] = value; }
void *shapes_identity(void *p) { return p; }
shapes_handle shapes_reopen(shapes_handle handle) { return handle; }
u8 shapes_byte(u8 value) { return value + 1; }
_Bool shapes_flag(unsigned int bits, signed char shift) { return (bits >> shift) & 1; }
float shapes_half(float value) { return value / 2; }
int type(int match) { return match + 100; }
int shapes_printf(const char *format, ...) { return 0; }
long double shapes_wide(void) { return 0; }
enum Color shapes_next_color(enum Color color) { return color == BLUE ? RED : color == RED ? GREEN : BLUE; }
Sign shapes_sign(int value) { return value < 0 ? SIGN_NEG : SIGN_ZERO; }
union Number shapes_number(int value) { union Number n = {0}; n.i = value; return n; }
unsigned long long shapes_flags_sum(struct Flags f) { return f.a + f.b + f.c + f.d; }
int shapes_polygon_sum(const struct Polygon *p) {
    int s = 0;
    for (int i = 0; i < 3; i++) s += p->points[i].x * (i + 1) + p->points[i].y;
    return s + p->weights[1].i + (int)p->color;
}
int shapes_apply(shapes_callback callback, int value) { return callback ? callback(value) : -1; }
int shapes_visit(const struct Visitor *v, int value) {
    int r = v->visit(value);
    v->done(v->context);
    return r;
}
static int doubler(int x) { return 2 * x; }
shapes_callback shapes_doubler(void) { return doubler; }
struct Tally { int total; };
static struct Tally tally;
struct Tally *shapes_tally_new(void) { tally.total = 0; return &tally; }
void shapes_tally_add(struct Tally *t, int value) { t->total += value; }
int shapes_tally_get(const struct Tally *t) { return t->total; }
void shapes_tally_free(struct Tally *t) { t->total = -1; }
static int devices[4];
ShapesDevice shapes_device_open(int id) { devices[id & 3] = id; return (ShapesDevice)&devices[id & 3]; }
int shapes_device_id(ShapesDevice device) { return *(int *)device; }
ShapesBuffer shapes_buffer(unsigned long long id) { return (ShapesBuffer)id; }
unsigned long long shapes_buffer_id(ShapesBuffer buffer) { return (unsigned long long)buffer; }
int shapes_global = 5;
int shapes_nn(int *a, int *b, int *c) { return *a + (b ? *b : 0) + (c ? *c : 0); }
int *shapes_nn_result(shapes_nn_ptr p) { return p; }
int shapes_foreign_abi(int a) { return a * 7; }
int shapes_take_foreign_cb(shapes_foreign_cb cb) { return cb(5) + 1; }
"""

# Every `c struct` / `c union` in the golden -> its C spelling; size / align / offsets of each are
# checked against clang (R6a.9b layout parity). The golden's record set must equal these keys.
C_RECORDS = {"Point": "struct Point", "Size": "Size", "Rect": "Rect", "Node": "struct Node",
             "Number": "union Number", "Flags": "struct Flags", "Polygon": "struct Polygon",
             "Visitor": "struct Visitor", "Slot": "struct Slot", "Big": "struct Big",
             "Big_inner": "__typeof__(((struct Big*)0)->inner)"}


def golden_records(golden):
    """[(name, [(field, is_bitfield)])] for each record in the golden text."""
    records = []
    for match in re.finditer(r"^pub c (?:struct|union) (\w+) \{\n(.*?)^\}", golden, re.M | re.S):
        fields = re.findall(r"^    (@layout::bits\(\d+\) )?pub (\w+):", match.group(2), re.M)
        records.append((match.group(1), [(name, bool(bits)) for bits, name in fields]))
    return records


def layout_sources(records):
    """(C function returning clang's layout table, Crux checks against memory::*)."""
    table, checks = [], []
    for name, fields in records:
        c = C_RECORDS[name]
        rows = [(f"sizeof({c})", f"memory::size_of<shapes::{name}>()"),
                (f"_Alignof({c})", f"memory::align_of<shapes::{name}>()")]
        rows += [(f"__builtin_offsetof({c}, {f})", f"memory::offset_of<shapes::{name}>(.{f})")
                 for f, bits in fields if not bits]
        for c_expr, crux_expr in rows:
            checks.append(f"        if ({crux_expr} as u64 != shapes_layout({len(table)}) as u64) "
                          f"{{ return {200 + len(table)}; }}")
            table.append(c_expr)
    c_source = ("unsigned long long shapes_layout(int i) {\n"
                "    static const unsigned long long t[] = {" + ", ".join(table) + "};\n"
                "    return t[i];\n}\n")
    return c_source, "\n".join(checks)

MAIN_SOURCE = """module app;
import shapes;
import std::memory;
extern C fn shapes_layout(i: c_int): c_ulonglong;
export C fn triple(x: c_int): c_int { return x * 3; }
// H6.1: the header's non-default x86-64 convention (sysv64 on Windows, win64 on Linux).
extern FOREIGN_ABI fn quad(x: c_int): c_int { return x * 4; }
export C fn mark(context: void*?) {
    unsafe {
        if let p = context { p.cast<c_int>().write(p.cast<c_int>().read() + 1); }
    }
}
fn kinds(): i32 {
    unsafe {
        // A qualified constant chain (shapes::E.a.raw()) is E0003 today: bind locals first.
        let sign_neg = shapes::Sign.SIGN_NEG;
        let mode_b = shapes::Mode.MODE_B;
        if (shapes::shapes_next_color(shapes::Color.GREEN) != shapes::Color.BLUE) { return 20; }
        if (shapes::shapes_next_color(.BLUE).raw() != 0) { return 21; }
        if (shapes::shapes_sign(-5) != shapes::Sign.SIGN_NEG || sign_neg.raw() != -2) { return 22; }
        if (mode_b.raw() != 2147483647) { return 23; }
        let n = shapes::shapes_number(0x01020304);
        if (n.bytes[0] != 4 || n.i != 0x01020304) { return 24; }
        let f: shapes::Flags = { a: 1, b: 5, c: 1099511627775, d: 9 };
        if (shapes::shapes_flags_sum(f) != 1099511627790) { return 25; }
        let poly: shapes::Polygon = {
            points: [{ x: 1, y: 2 }, { x: 3, y: 4 }, { x: 5, y: 6 }],
            weights: [shapes::shapes_number(0), shapes::shapes_number(10)],
            color: shapes::Color.BLUE,
        };
        if (shapes::shapes_polygon_sum(&raw poly) != 51) { return 26; }
        if (shapes::shapes_apply(triple, 4) != 12 || shapes::shapes_apply(null, 4) != -1) { return 27; }
        if let d = shapes::shapes_doubler() {
            if (d(21) != 42 || shapes::shapes_apply(d, 5) != 10) { return 28; }
        } else { return 29; }
        var hits: c_int = 0;
        let v: shapes::Visitor = { visit: triple, done: mark, context: (&raw mut hits).cast<void>() };
        if (shapes::shapes_visit(&raw v, 7) != 21 || hits != 1) { return 30; }
        let t = shapes::shapes_tally_new();
        shapes::shapes_tally_add(t, 40);
        shapes::shapes_tally_add(t, 2);
        // T*? -> (const T*)? does not coerce yet: unwrap first.
        if let p = t { if (shapes::shapes_tally_get(p) != 42) { return 31; } } else { return 31; }
        shapes::shapes_tally_free(t);
        let dev = shapes::shapes_device_open(3);
        if (shapes::shapes_device_id(dev) != 3) { return 32; }
        let b = shapes::shapes_buffer(77);
        if (shapes::shapes_buffer_id(b) != 77 || b.repr() != 77) { return 33; }
        if (shapes::shapes_buffer_id(shapes::ShapesBuffer.from_repr(5)) != 5) { return 34; }
    }
    if (shapes::SHAPES_MAX != 64 || shapes::SHAPES_NEG != -3 || shapes::SHAPES_MIX != 65) { return 35; }
    if (shapes::SHAPES_MASK != 2147483648 || shapes::SHAPES_BIG != 4294967296) { return 36; }
    if (shapes::SHAPES_SCALE != 2.5 || shapes::SHAPES_THIRD != 0.25) { return 37; }
    if (shapes::SHAPES_ANON_TWO != 2) { return 38; }
    unsafe {
LAYOUT_CHECKS
    }
    return 0;
}
fn main(): i32 {
    let failed = kinds();
    if (failed != 0) { return failed; }
    var k: i32 = 0;
    unsafe {
        if (shapes::shapes_add(2, 3) != 5) { return 1; }
        if (shapes::shapes_scale(1000000000000, 3) != 3000000000000) { return 2; }
        let p = shapes::shapes_point(7, -2);
        if (p.x != 7 || p.y != -2) { return 3; }
        let r: shapes::Rect = { origin: p, size: { width: 2.0, height: 3.0 }, tag: [1, 2, 3, 4] };
        if (shapes::shapes_area(r) != 17.0) { return 4; }
        if (shapes::shapes_length(c"hi!".ptr()) != 3) { return 5; }
        if (shapes::shapes_length(null) != 0) { return 6; }
        if (shapes::shapes_count(null) != 0) { return 7; }
        // H4.2c: a nullable pointer field (`next: Node*?`) ends C's list walk at NULL.
        var tail: shapes::Node = { next: null, id: 2 };
        let head: shapes::Node = { next: &raw mut tail, id: 40 };
        if (shapes::shapes_count(&raw head) != 42) { return 39; }
        var buffer: c_int[3] = [0, 0, 0];
        shapes::shapes_fill(&raw mut buffer[0], 3, 9);
        if (buffer[0] + buffer[1] + buffer[2] != 27) { return 8; }
        if (!shapes::shapes_flag(4, 2)) { return 9; }
        if (shapes::shapes_half(5.0) != 2.5) { return 10; }
        if (shapes::shapes_reopen(null) != null) { return 12; }
        if (shapes::shapes_byte(41) != 42) { return 13; }
        if (shapes::shapes_foreign_abi(6) != 42) { return 14; }
        if (shapes::shapes_take_foreign_cb(quad) != 21) { return 15; }
        k = shapes::type_(1);
    }
    if (k != 101) { return 11; }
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


def bind(crux, header, out, target=HOST, env=None, extra=()):
    return subprocess.run([str(crux), "bind-c", "--header", str(header), "--module", "shapes",
                           "--target", target, "--out", str(out), *extra],
                          capture_output=True, text=True, timeout=120, env=env)


def stable_manifest(text):
    """The manifest with its host-dependent lines (clang version, key over absolute roots and
    the libclang identity) masked; everything else is golden."""
    text = re.sub(r'^clang = ".*"$', 'clang = "<masked>"', text, flags=re.M)
    return re.sub(r'^key = "[0-9a-f]{64}"$', 'key = "<masked>"', text, flags=re.M)


def skip_report(stderr):
    return "".join(line + "\n" for line in stderr.splitlines()
                   if line.startswith("warning: bind-c: not bound: "))


def golden_cases(crux, work):
    for target in TARGETS:
        golden = GOLDENS[target].read_text(encoding="utf-8")
        out = work / f"shapes-{target}.cx"
        result = bind(crux, FIXTURE / "shapes.h", out, target)
        if expect(f"bind-c {target} exits 0", result.returncode == 0, result.stderr):
            expect(f"bind-c {target} output == golden",
                   out.read_text(encoding="utf-8") == golden, out.read_text(encoding="utf-8"))
            # R6a.9c: manifest + skip report goldens.
            manifest = stable_manifest(
                (work / f"shapes-{target}.bind-c.toml").read_text(encoding="utf-8"))
            expect(f"bind-c {target} manifest == golden",
                   manifest == (FIXTURE / f"shapes.{target}.bind-c.toml.golden").read_text(
                       encoding="utf-8"), manifest)
            report = skip_report(result.stderr)
            expect(f"bind-c {target} skip report == golden (E0606 listed)",
                   report == (FIXTURE / "shapes.skipped.golden").read_text(encoding="utf-8")
                   and "E0606" in report, result.stderr)


def cache_cases(crux, work):
    # R6a.9c: same inputs -> hit (no libclang load, output untouched, skip report replayed);
    # header edit / output edit / other libclang -> miss.
    cache = work / "cache"
    shutil.copytree(FIXTURE, cache / "src")
    header, out = cache / "src" / "shapes.h", cache / "shapes.cx"
    first = bind(crux, header, out)
    expect("cache: first run generates (miss)",
           first.returncode == 0 and "up to date" not in first.stdout, first.stdout + first.stderr)
    stamp = out.stat().st_mtime_ns
    second = bind(crux, header, out)
    expect("cache: same inputs -> hit, output untouched, skip report replayed",
           second.returncode == 0 and "is up to date" in second.stdout
           and out.stat().st_mtime_ns == stamp
           and skip_report(second.stderr) == skip_report(first.stderr) != "",
           second.stdout + second.stderr)
    # Review fix (perf): the libclang digest is memoized by (size, mtime) beside the per-user
    # cache secret, so a no-op run does not re-hash the library. A memo with the matching stamp
    # is trusted (tampered digest -> key miss proves it was read); a gone memo is re-hashed.
    memo_env = dict(os.environ)
    memo_env["CRUX_INTERNAL_CACHE_SECRET_FILE"] = str(cache / "secret" / "cache-key")
    warm = bind(crux, header, out, env=memo_env)
    memos = list((cache / "secret").glob("libclang-*"))
    expect("cache: libclang digest memo written, run is a hit",
           "is up to date" in warm.stdout and len(memos) == 1
           and re.fullmatch(r"\d+ -?\d+ [0-9a-f]{64}", memos[0].read_text(encoding="ascii").strip()),
           warm.stdout + warm.stderr + str(memos))
    if len(memos) == 1:
        stamp_fields = memos[0].read_text(encoding="ascii").split()
        memos[0].write_bytes((" ".join(stamp_fields[:2] + ["a" * 64]) + "\n").encode("ascii"))
        forged = bind(crux, header, out, env=memo_env)
        expect("cache: memo with matching stamp is trusted (other digest -> key miss)",
               forged.returncode == 0 and "up to date" not in forged.stdout,
               forged.stdout + forged.stderr)
        memos[0].unlink()
        bind(crux, header, out, env=memo_env)  # real digest again: regenerates
        healed = bind(crux, header, out, env=memo_env)
        expect("cache: memo gone -> re-hashed, hit again",
               "is up to date" in healed.stdout, healed.stdout + healed.stderr)
    env = dict(os.environ)
    env["CRUX_LIBCLANG"] = str(cache / "no-such-libclang" / ("libclang.dll" if os.name == "nt"
                                                             else "libclang.so"))
    other = bind(crux, header, out, env=env)
    expect("cache: other libclang (toolchain change) -> miss (tries to load it)",
           other.returncode == 1 and "cannot load libclang" in other.stderr, other.stderr)
    # rf1-c nit: a same-size libclang with other bytes (upgrade) is a miss too (content digest).
    chosen = os.environ.get("CRUX_TEST_LIBCLANG")
    real = Path(chosen) if chosen else None
    if real is not None and real.is_file():
        fake = cache / "same-size" / real.name
        fake.parent.mkdir()
        with fake.open("wb") as f:
            f.truncate(real.stat().st_size)
        env["CRUX_LIBCLANG"] = str(fake)
        same_size = bind(crux, header, out, env=env)
        expect("cache: same-size other libclang -> miss (tries to load it)",
               same_size.returncode == 1 and "up to date" not in same_size.stdout,
               same_size.stdout + same_size.stderr)
    with (cache / "src" / "shapes_types.h").open("a", encoding="utf-8", newline="\n") as f:
        f.write("/* edited */\n")
    edited = bind(crux, header, out)
    expect("cache: included header edit -> miss",
           edited.returncode == 0 and "up to date" not in edited.stdout, edited.stdout)
    again = bind(crux, header, out)
    expect("cache: hit again after regeneration", "is up to date" in again.stdout, again.stdout)
    out.write_text(out.read_text(encoding="utf-8") + "// hand edit\n", encoding="utf-8")
    hand = bind(crux, header, out)
    expect("cache: edited output -> miss, regenerated",
           "up to date" not in hand.stdout and "hand edit" not in out.read_text(encoding="utf-8"),
           hand.stdout)
    other_define = bind(crux, header, out, extra=("--define", "EXTRA=1"))
    expect("cache: flag change -> miss", "up to date" not in other_define.stdout,
           other_define.stdout)
    # RF1.k (Rhift F-019, D-C372): the key hashes header contents, not where they sit: the
    # same headers bound from two other directories give byte-identical manifests.
    manifests = []
    for name in ("moved-a", "moved-b"):
        shutil.copytree(FIXTURE, cache / name / "src")
        moved = bind(crux, cache / name / "src" / "shapes.h", cache / name / "shapes.cx")
        manifests.append((cache / name / "shapes.bind-c.toml").read_text(encoding="utf-8")
                         if moved.returncode == 0 else moved.stderr)
    expect("cache: same headers in another directory -> same key + manifest",
           manifests[0] == manifests[1] and 'key = "' in manifests[0], "\n".join(manifests))


def malformed_manifest_cases(crux, work):
    # R6a.9c trust boundary: the manifest is untrusted input. Each malformed file -> a named
    # reason, treated as a miss (regenerated, valid manifest written), never read past bounds.
    case = work / "malformed"
    case.mkdir()
    out = case / "shapes.cx"
    manifest = case / "shapes.bind-c.toml"
    result = bind(crux, FIXTURE / "shapes.h", out)
    good = manifest.read_text(encoding="utf-8") if result.returncode == 0 else ""
    expect("malformed: baseline manifest written", result.returncode == 0 and good, result.stderr)
    hexa = "a" * 64
    head = f'schema_version = 1\ntarget = "{HOST}"\nmodule = "shapes"\nkey = "{hexa}"\noutput = "{hexa}"\n'
    entry = '\n[[input]]\nroot = {root}\npath = {path}\ndigest = "' + hexa + '"\n'
    cases = {
        "schema_version 2": (good.replace("schema_version = 1", "schema_version = 2"),
                             "unsupported schema_version 2"),
        "schema_version missing": (good.replace("schema_version = 1\n", ""),
                                   "schema_version missing"),
        "schema_version string": (good.replace("schema_version = 1", 'schema_version = "1"'),
                                  "schema_version missing or not an integer"),
        "invalid TOML": ("schema_version = 1\n[[input\n", "invalid TOML at line"),
        "parent path": (head + entry.format(root=0, path='"../secret.h"'), "path must be relative"),
        "absolute path": (head + entry.format(root=0, path='"/etc/passwd"'), "path must be relative"),
        "drive path": (head + entry.format(root=0, path='"C:/x.h"'), "path must be relative"),
        "negative root": (head + entry.format(root=-1, path='"a.h"'), "root must be an integer"),
        "huge root": (head + entry.format(root=10**12, path='"a.h"'), "root must be an integer"),
        "path not string": (head + entry.format(root=0, path="7"), "path must be a non-empty"),
        "bad key": (head.replace(f'key = "{hexa}"', 'key = "XYZ"') + entry.format(root=0, path='"a.h"'),
                    "64 lower-case hex"),
        "bad options": (head + 'options = "XYZ"\n' + entry.format(root=0, path='"a.h"'),
                        "options must be 64 lower-case hex"),
        "options not string": (head + "options = 7\n" + entry.format(root=0, path='"a.h"'),
                               "options"),
        "no inputs": (head, "missing [[input]]"),
        "input not tables": (head + "input = [1, 2]\n", "input must be an array of tables"),
        "escape in skip reason": (head + entry.format(root=0, path='"a.h"')
                                  + '\n[[skipped]]\nkind = "x"\nname = "y"\nreason = "\\u001b[31m"\n',
                                  "printable"),
        "oversize": (head + "# " + "x" * (16 * 1024 * 1024) + "\n", "exceeds 16 MiB"),
    }
    for name, (text, reason) in cases.items():
        manifest.write_text(text, encoding="utf-8", newline="\n")
        result = bind(crux, FIXTURE / "shapes.h", out)
        rewritten = manifest.read_text(encoding="utf-8")
        expect(f"malformed manifest ({name}) -> named reason, regenerated",
               result.returncode == 0
               and "ignoring shapes.bind-c.toml: " in result.stderr and reason in result.stderr
               and "up to date" not in result.stdout
               and rewritten.startswith("# Generated by crux bind-c"),
               result.stdout + result.stderr[:2000])
    # A well-formed manifest whose input escapes the root through a header-dir file name the
    # current roots do not hold is a miss, not a read outside the roots.
    manifest.write_text(head + entry.format(root=5, path='"shapes.h"'), encoding="utf-8")
    result = bind(crux, FIXTURE / "shapes.h", out)
    expect("manifest with an unknown root index -> miss", result.returncode == 0
           and "up to date" not in result.stdout, result.stdout + result.stderr)


def run_case(crux, cruxc, work):
    app = work / "app"
    app.mkdir()
    golden = GOLDENS[HOST].read_text(encoding="utf-8")
    records = golden_records(golden)
    expect("golden record set == layout table keys",
           sorted(name for name, _ in records) == sorted(C_RECORDS), str(records))
    layout_c, layout_checks = layout_sources(records)
    shutil.copy(GOLDENS[HOST], app / "shapes.cx")
    foreign_abi = "sysv64" if HOST == "windows-x64" else "win64"
    main = MAIN_SOURCE.replace("LAYOUT_CHECKS", layout_checks).replace("FOREIGN_ABI", foreign_abi)
    (app / "main.cx").write_text(main, encoding="utf-8")
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "shapes.c").write_text(C_SOURCE + layout_c, encoding="utf-8")
    subprocess.run([clang, "-O2", "-c", "-I", str(FIXTURE), str(work / "shapes.c"), "-o",
                    str(work / "shapes.o")], check=True)
    lib = work / "vendor" / "cshapes"
    lib.mkdir(parents=True)
    subprocess.run([ar, "rcs", str(lib / "cshapes-1.0.a"), str(work / "shapes.o")], check=True)
    (lib / "ARCHIVES").write_text("cshapes-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test fixture\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=cshapes"
    # Not `app`: on Linux (no .exe suffix) that is the source directory above.
    exe = work / f"app-bin{EXE}"
    built = subprocess.run([str(cruxc), "build", str(app / "main.cx"), "-o", str(exe),
                            "--cache-root", str(work / "cache")],
                           capture_output=True, text=True, timeout=300, cwd=app, env=env)
    if expect("golden bindings compile + link against C", built.returncode == 0,
              built.stdout + built.stderr):
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        expect("calls through the bindings return C's results (exit 0, else check index)",
               ran.returncode == 0, f"exit {ran.returncode}")


def refusal_cases(crux, work):
    # D985: a file outside the header's directory / --include / --sysroot is refused.
    inner = work / "trust" / "inner"
    inner.mkdir(parents=True)
    (work / "trust" / "secret.h").write_text("int leaked(void);\n", encoding="utf-8")
    (inner / "escape.h").write_text('#include "../secret.h"\nint ok(void);\n', encoding="utf-8")
    out = work / "trust" / "escape.cx"
    result = bind(crux, inner / "escape.h", out)
    expect("include outside the roots -> exit 1, named error, nothing written",
           result.returncode == 1 and "outside the declared include roots" in result.stderr
           and not out.exists(), result.stderr)
    result = bind(crux, inner / "escape.h", out, extra=("--include", str(work / "trust")))
    expect("same include under a declared --include root -> accepted",
           result.returncode == 0 and "leaked" in out.read_text(encoding="utf-8"), result.stderr)
    out.unlink(missing_ok=True)

    # D985: two C entities on one Crux name (tag vs function, keyword escape) -> E0611.
    clash = work / "clash"
    clash.mkdir()
    (clash / "clash.h").write_text("struct stat { int size; };\nint stat(int fd);\n",
                                   encoding="utf-8")
    result = bind(crux, clash / "clash.h", clash / "clash.cx")
    expect("struct + function of one name -> E0611, nothing written",
           result.returncode == 1 and "E0611" in result.stderr
           and not (clash / "clash.cx").exists(), result.stderr)
    (clash / "escape.h").write_text("int match(void);\nint match_(void);\n", encoding="utf-8")
    result = bind(crux, clash / "escape.h", clash / "escape.cx")
    expect("keyword escape onto a taken name -> E0611",
           result.returncode == 1 and "E0611" in result.stderr, result.stderr)

    (clash / "broken.h").write_text("int broken(;\n", encoding="utf-8")
    result = bind(crux, clash / "broken.h", clash / "broken.cx")
    expect("C syntax error -> exit 1, nothing written",
           result.returncode == 1 and "C errors" in result.stderr
           and not (clash / "broken.cx").exists(), result.stderr)

    result = subprocess.run([str(crux), "bind-c", "--header", str(FIXTURE / "shapes.h")],
                            capture_output=True, text=True, timeout=60)
    expect("missing required options -> usage, exit 2", result.returncode == 2
           and "usage: crux bind-c" in result.stderr, result.stderr)


DT_HEADER = """int dt_add(int a, int b);
double dt_scale(double x, int n);
int type(int match);
void dt_absent(void);
"""

DT_LIBRARY = r"""
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
int _fltused = 0; /* no CRT: the marker MSVC float code references */
#else
#define EXPORT __attribute__((visibility("default")))
#endif
EXPORT int dt_add(int a, int b) { return a + b; }
EXPORT double dt_scale(double x, int n) { return x * n; }
EXPORT int type(int match) { return match + 100; }
#ifndef PARTIAL
EXPORT void dt_absent(void) {}
#endif
"""

DT_MAIN = """module app;
import dt;
import std::dylib::Library;
import std::env;
import std::io;
import std::path::PathView;

fn main() {
    let argv = env::args();
    // SAFETY: the test libraries export the header's functions with its C types and have no
    // initializers.
    unsafe {
        match Library.open(PathView.from_bytes(argv[1].as_bytes())) {
            ok(lib) => {
                match (move lib).load_table<dt::DtApi>() {
                    ok(loaded) => {
                        let t = loaded.fns();
                        t.dt_absent();
                        let v = t.dt_add(40, 2) + t.type_(1) + t.dt_scale(1.5, 2) as i32;
                        discard io::println($"table {v}");
                    },
                    err(e) => {
                        discard io::println($"missing {e.name}");
                    },
                }
            },
            err(_e) => {
                discard io::println("open failed");
            },
        }
    }
}
"""


def dylib_table_cases(crux, cruxc, work):
    # CI.3 (D-CI3-1): --dylib-table adds a std::dylib table of the bound functions.
    root = work / "dylib-table"
    root.mkdir()
    header = root / "dt.h"
    header.write_text(DT_HEADER, encoding="utf-8")
    app = root / "app"
    app.mkdir()
    out = app / "dt.cx"
    result = subprocess.run([str(crux), "bind-c", "--header", str(header), "--module", "dt",
                             "--target", HOST, "--out", str(out), "--dylib-table", "DtApi"],
                            capture_output=True, text=True, timeout=120)
    text = out.read_text(encoding="utf-8") if out.exists() else ""
    table = text[text.find("pub reflect c struct DtApi {"):]
    want = ("pub reflect c struct DtApi {\n"
            "    pub dt_add: extern C fn(c_int, c_int): c_int;\n"
            "    pub dt_scale: extern C fn(f64, c_int): f64;\n"
            "    @link::name(\"type\")\n"
            "    pub type_: extern C fn(c_int): c_int;\n"
            "    pub dt_absent: extern C fn();\n"
            "}\n")
    expect("--dylib-table emits one extern fn-pointer field per function, @link::name kept",
           result.returncode == 0 and table.startswith(want)
           and "pub extern C fn dt_add(a: c_int, b: c_int): c_int;" in text,
           result.stderr + text)
    plain = root / "plain.cx"
    result = bind(crux, header, plain)
    expect("no --dylib-table -> no table (output as before)",
           result.returncode == 0 and "reflect" not in plain.read_text(encoding="utf-8"),
           result.stderr)

    # The table loads from a clang-built library; a symbol it lacks is named.
    clang = vendor_c.find_tool(None, ["clang"])
    (root / "dt.c").write_text(DT_LIBRARY, encoding="utf-8")
    libs = {}
    for variant, extra in (("full", []), ("partial", ["-DPARTIAL"])):
        name = f"dt_{variant}" + (".dll" if os.name == "nt" else ".so")
        lib = root / name
        if os.name == "nt":
            command = [clang, "--target=x86_64-pc-windows-msvc", "-shared", "-nostdlib",
                       "-fuse-ld=lld", "-Wl,-noentry", "-O1", *extra, "-o", str(lib),
                       str(root / "dt.c")]
        else:
            command = [clang, "-shared", "-fPIC", "-nostdlib", "-O1", *extra, "-o", str(lib),
                       str(root / "dt.c")]
        built = subprocess.run(command, capture_output=True, text=True, timeout=120)
        expect(f"dylib table: {variant} library builds", built.returncode == 0,
               built.stdout + built.stderr)
        libs[variant] = lib
    (app / "main.cx").write_text(DT_MAIN, encoding="utf-8")
    exe = root / f"dt-app{EXE}"
    built = subprocess.run([str(cruxc), "build", str(app / "main.cx"), "-o", str(exe),
                            "--cache-root", str(root / "cache")],
                           capture_output=True, text=True, timeout=300, cwd=app)
    if expect("dylib table: app using the generated table builds", built.returncode == 0,
              built.stdout + built.stderr):
        for variant, want_line in (("full", "table 146"), ("partial", "missing dt_absent")):
            ran = subprocess.run([str(exe), str(libs[variant])], capture_output=True, text=True,
                                 timeout=60)
            expect(f"dylib table: {variant} library -> {want_line}",
                   ran.returncode == 0 and ran.stdout.strip() == want_line,
                   f"exit {ran.returncode}\n{ran.stdout}{ran.stderr}")

    # Refusals: a reserved / non-identifier name, twice, a name the header also declares.
    for name in ("u8", "match", "9lives", "a-b", "x" * 256):
        result = bind(crux, header, root / "bad.cx", extra=("--dylib-table", name))
        expect(f"--dylib-table {name[:12]} refused, nothing written",
               result.returncode != 0 and "--dylib-table" in result.stderr
               and not (root / "bad.cx").exists(), result.stderr)
    result = bind(crux, header, root / "bad.cx",
                  extra=("--dylib-table", "A", "--dylib-table", "B"))
    expect("--dylib-table twice refused", result.returncode != 0
           and "at most once" in result.stderr, result.stderr)
    result = bind(crux, header, root / "bad.cx", extra=("--dylib-table", "dt_add"))
    expect("--dylib-table naming a bound function -> E0611, nothing written",
           result.returncode == 1 and "E0611" in result.stderr
           and not (root / "bad.cx").exists(), result.stderr)


def idiom_cases(crux, work):
    idiom = work / "idiom"
    idiom.mkdir()
    # glibc idiom: an enum constant restated by an identity macro is not an E0611 collision.
    (idiom / "restate.h").write_text(
        "enum { P_ONE = 1 };\n#define P_ONE P_ONE\n#define P_TWO 2\n", encoding="utf-8")
    result = bind(crux, idiom / "restate.h", idiom / "restate.cx")
    text = (idiom / "restate.cx").read_text(encoding="utf-8") if result.returncode == 0 else ""
    expect("enum constant restated by `#define P_ONE P_ONE` -> bound once, no E0611",
           result.returncode == 0 and text.count("P_ONE") == 1 and "pub const P_TWO" in text,
           result.stderr + text)
    # A macro reusing an enum constant's name with another value is a real collision.
    (idiom / "restate2.h").write_text(
        "enum { Q_ONE = 1 };\n#define Q_ONE 2\n", encoding="utf-8")
    result = bind(crux, idiom / "restate2.h", idiom / "restate2.cx")
    expect("`enum { Q_ONE = 1 }; #define Q_ONE 2` -> E0611, nothing written",
           result.returncode == 1 and "E0611" in result.stderr
           and not (idiom / "restate2.cx").exists(), result.stderr)
    # A bit-field of enum type binds as the enum's integer type (E0842 otherwise); in a union
    # it is refused with a reason (E0801 otherwise).
    (idiom / "bits.h").write_text(
        "enum Kind { K_A, K_B };\nstruct S { enum Kind k : 4; unsigned n : 3; };\n"
        "union U { unsigned a : 3; int b; };\n", encoding="utf-8")
    result = bind(crux, idiom / "bits.h", idiom / "bits.cx")
    text = (idiom / "bits.cx").read_text(encoding="utf-8") if result.returncode == 0 else ""
    expect("enum bit-field -> integer type; union bit-field -> skipped with a reason",
           result.returncode == 0 and re.search(r"@layout::bits\(4\) pub k: c_u?int;", text)
           and "pub c union U" not in text and "union U: a bit-field in a union is not bound yet" in text,
           result.stderr + text)
    # Untrusted header declaring the generator's own variable names: no throw, no hijack.
    (idiom / "hostile.h").write_text(
        "int crux_bind_c_macro_x;\nstatic const int crux_bind_c_macro_0 = 99;\n"
        "int crux_bind_c_macro_99999999999999999999999;\n#define M 5\n", encoding="utf-8")
    result = bind(crux, idiom / "hostile.h", idiom / "hostile.cx")
    text = (idiom / "hostile.cx").read_text(encoding="utf-8") if result.returncode == 0 else ""
    expect("header declaring crux_bind_c_macro_* names -> exit 0, never supplies a macro value",
           result.returncode == 0 and "= 99" not in text and "terminate" not in result.stderr,
           result.stderr + text)


SDK_HEADER = r"""#include <sdk_system.h>
void f(const float a[4]);
void g(int b[]);
static const unsigned long long K = 1ULL << 40;
static const int crux_x = 1;
typedef int T;
typedef int T;
void h(T t);
struct An { int a; union { int u; float v; }; };
struct Nest { char c; union { struct { short lo; short hi; }; double d; }; char t; struct { char p; char q; }; };
struct Pad { unsigned x : 3; unsigned : 5; };
struct Ind { int type; union { struct { int slot; } vb; struct { int a; short b; } k[2]; }; };
#pragma pack(push, 2)
struct PkU { char c; union { int a; short b; }; };
#pragma pack(pop)
#pragma pack(push, 2)
struct Pk { char c; int i; };
#pragma pack(pop)
struct __attribute__((aligned(16))) Al { int x; };
struct Hid { char c; _Alignas(16) int x; };
void uses(struct SysUse *s);
"""


def sdk_idiom_cases(crux, cruxc, work):
    # R6a.9d generator behaviour, hermetic (the bind-c-sdk test needs a host SDK): one fixture
    # header, both targets, checked by text, by `cruxc check` and by layout parity vs clang.
    case = work / "sdk-idiom"
    # The system root is a sibling of the header's directory: a subdirectory would be bound.
    (case / "src").mkdir(parents=True)
    (case / "system").mkdir()
    (case / "src" / "sdk.h").write_text(SDK_HEADER, encoding="utf-8")
    (case / "system" / "sdk_system.h").write_text(
        "void from_system(int);\nstruct SysUse { int q; };\nstruct SysOnly { int z; };\n",
        encoding="utf-8")
    for target in TARGETS:
        out = case / f"{target}.cx"
        result = bind(crux, case / "src" / "sdk.h", out, target,
                      extra=("--system-include", str(case / "system")))
        if not expect(f"sdk idioms {target}: exit 0", result.returncode == 0, result.stderr):
            continue
        text = out.read_text(encoding="utf-8")
        expect(f"sdk idioms {target}: array parameters decay to a nullable element pointer, const kept",
               "pub extern C fn f(a: (const f32*)?);" in text and "pub extern C fn g(b: c_int*?);" in text,
               text)
        expect(f"sdk idioms {target}: static const global -> pub const; crux_ name skipped",
               "pub const K: u64 = 1099511627776;" in text
               and "crux_x" not in text.split("// Not bound:")[0]
               and "variable crux_x: name reserved by the Crux runtime" in text, text)
        expect(f"sdk idioms {target}: restated typedef bound once, no E0611",
               text.count("pub type T = c_int;") == 1 and "E0611" not in result.stderr
               and "pub extern C fn h(t: T);" in text, result.stderr + text)
        expect(f"sdk idioms {target}: RF1.e anonymous members -> named inner records",
               "pub c struct An {\n    pub a: c_int;\n    pub anonymous: An_0;\n}" in text
               and "pub c union An_0 {\n    pub u: c_int;\n    pub v: f32;\n}" in text
               and "pub c union Nest_0 {\n    pub anonymous: Nest_0_0;\n    pub d: f64;\n}"
               in text and "pub c struct Nest_0_0 {\n    pub lo: c_short;" in text
               and "    pub t: c_char;\n    pub anonymous1: Nest_1;\n}" in text
               and "pub c struct Ind_0_vb {\n    pub slot: c_int;\n}" in text
               and "pub c union Ind_0 {\n    pub vb: Ind_0_vb;\n    pub k: Ind_0_k[2];\n}"
               in text, text)
        expect(f"sdk idioms {target}: unnamed bit-field record still skipped, not bound wrong",
               "pub c struct Pad" not in text
               and "struct Pad: an unnamed (padding) bit-field is not bound yet" in text, text)
        expect(f"sdk idioms {target}: packed anonymous union (no packed c union) -> skipped",
               "pub c struct PkU" not in text and "pub c union PkU_0" not in text
               and "union PkU_0: a packed union is not bound yet" in text
               and "struct PkU: anonymous member PkU_0 is not bound" in text, text)
        expect(f"sdk idioms {target}: #pragma pack -> @layout::packed, aligned -> @layout::align",
               "@layout::packed(2)\npub c struct Pk {" in text
               and "@layout::align(16)\npub c struct Al {" in text, text)
        expect(f"sdk idioms {target}: hidden aligned member -> record skipped (layout replay)",
               "pub c struct Hid" not in text
               and "struct Hid: a field alignment attribute or hidden member is not bound yet" in text,
               text)
        expect(f"sdk idioms {target}: --system-include declarations are not bound, used ones are",
               "from_system" not in text and "SysOnly" not in text
               and "pub c struct SysUse {" in text and "pub extern C fn uses(s: SysUse*?);" in text,
               text)
        # Layout parity: cruxc's size / align / offsets for every bound record == clang's.
        app = case / f"check-{target}"
        app.mkdir()
        shutil.copy(out, app / "shapes.cx")  # bind() names the module `shapes`
        (app / "main.cx").write_text("module app;\nimport shapes;\nfn main(): i32 {\n"
                                     "    return 0;\n}\n", encoding="utf-8")
        layout = case / f"{target}.layout.json"
        checked = subprocess.run([str(cruxc), "check", str(app / "main.cx"), "--target", target,
                                  "--emit-layout", str(layout), "--error-limit", "0"],
                                 capture_output=True, text=True, timeout=300)
        if not expect(f"sdk idioms {target}: generated module passes cruxc check",
                      checked.returncode == 0, checked.stdout + checked.stderr):
            continue
        crux_records = {r["name"].split(".", 1)[1]: r
                        for r in json.loads(layout.read_text(encoding="utf-8"))["records"]
                        if r["name"].startswith("shapes.")}
        manifest = tomllib.loads((case / f"{target}.bind-c.toml").read_text(encoding="utf-8"))
        diffs = []
        records = [i for i in manifest.get("item", []) if i["kind"] in ("struct", "union")]
        for item in records:
            mine = crux_records.get(item["name"])
            if mine is None:
                diffs.append(f"{item['name']}: no Crux layout")
                continue
            if (mine["size"], mine["align"]) != (item["size"], item["align"]):
                diffs.append(f"{item['name']}: size/align {mine['size']}/{mine['align']} != "
                             f"clang {item['size']}/{item['align']}")
            offsets = {f["name"]: f["offset"] for f in mine["fields"]}
            for field in item.get("fields", []):
                if offsets.get(field["name"]) != field["offset_bits"] // 8:
                    diffs.append(f"{item['name']}.{field['name']}: offset "
                                 f"{offsets.get(field['name'])} != clang {field['offset_bits'] // 8}")
        expect(f"sdk idioms {target}: layout parity with clang ({len(records)} records)",
               len(records) >= 3 and not diffs, "\n".join(diffs))
    # A manifest written by an older generator is a cache miss (the text can differ since).
    first = bind(crux, case / "src" / "sdk.h", case / "cached.cx",
                 extra=("--system-include", str(case / "system")))
    manifest = case / "cached.bind-c.toml"
    text = manifest.read_text(encoding="utf-8")
    current = re.search(r"^generator = (\d+)$", text, re.M)
    manifest.write_text(re.sub(r"^generator = \d+$", "generator = 9", text, flags=re.M),
                        encoding="utf-8")
    again = bind(crux, case / "src" / "sdk.h", case / "cached.cx",
                 extra=("--system-include", str(case / "system")))
    expect("cache: manifest with an older generator version -> miss, regenerated",
           first.returncode == 0 and again.returncode == 0 and "up to date" not in again.stdout
           and current and int(current[1]) > 9
           and current[0] in manifest.read_text(encoding="utf-8").splitlines(),
           again.stdout + again.stderr)


def libclang_absent_cases(crux, work):
    env = dict(os.environ)
    env["CRUX_LIBCLANG"] = str(work / "no-such-libclang" / ("libclang.dll" if os.name == "nt"
                                                            else "libclang.so"))
    out = work / "absent.cx"
    result = bind(crux, FIXTURE / "shapes.h", out, env=env)
    expect("libclang absent -> exit 1, 'cannot load libclang', nothing written",
           result.returncode == 1 and "cannot load libclang" in result.stderr
           and not out.exists(), result.stderr)
    project = work / "plain"
    created = subprocess.run([str(crux), "new", str(project)], capture_output=True, text=True,
                             timeout=120, env=env)
    checked = subprocess.run([str(crux), "check", "--manifest-path", str(project / "crux.toml")],
                             capture_output=True, text=True, timeout=300, env=env)
    expect("crux new + check work with libclang absent",
           created.returncode == 0 and checked.returncode == 0,
           created.stderr + checked.stdout + checked.stderr)
    # D984: crux never links libclang (loaded at run time by bind-c only).
    readobj = vendor_c.find_tool(None, ["llvm-readobj"])
    flag = "--coff-imports" if os.name == "nt" else "--needed-libs"
    imports = subprocess.run([readobj, flag, str(crux)], capture_output=True, text=True,
                             timeout=60)
    expect("crux import table has no libclang",
           imports.returncode == 0 and "clang" not in imports.stdout.lower(), imports.stdout)


def tree_state(root):
    return sorted((str(p.relative_to(root)), p.stat().st_size, p.stat().st_mtime_ns)
                  for p in root.rglob("*") if p.is_file())


def hostile_seed_cases(crux, work):
    """R6a.9e slice 3: tests/fuzz/bind_c seeds (headers are untrusted input). Each seed names
    its expected error on line 1 (`// expect: <text>`); bind-c must exit 1 with that text and
    write nothing anywhere (the output, its manifest, or beside the seed)."""
    seeds = sorted((REPO / "tests" / "fuzz" / "bind_c").glob("*.h"))
    result = bind(crux, FIXTURE / "shapes.h", work / "timeout.cx", extra=("--timeout", "0"))
    expect("--timeout 0 -> named error, nothing written",
           result.returncode != 0 and "whole seconds from 1 to 86400" in result.stderr
           and not (work / "timeout.cx").exists(), result.stderr)
    expect("hostile seeds: at least 6", len(seeds) >= 6, str(seeds))
    for seed in seeds:
        box = work / "seeds" / seed.stem
        inner = box / "inner"
        inner.mkdir(parents=True)
        secret = box / "secret.h"
        secret.write_text("int leaked(void);\n", encoding="utf-8")
        text = seed.read_text(encoding="utf-8")
        wanted = text.splitlines()[0].removeprefix("// expect: ").strip()
        (inner / seed.name).write_text(text.replace("@SECRET@", secret.as_posix()),
                                       encoding="utf-8")
        if '"link/' in text:
            if os.name == "nt":
                made = subprocess.run(["cmd", "/c", "mklink", "/J", str(inner / "link"),
                                       str(box)], capture_output=True, text=True)
                if made.returncode != 0:
                    print(f"SKIP seed {seed.name}: no junction")
                    continue
            else:
                (inner / "link").symlink_to(box, target_is_directory=True)
        before = tree_state(box)
        out = work / "seeds" / f"{seed.stem}.cx"
        result = bind(crux, inner / seed.name, out, extra=("--timeout", "5"))
        # `a | b`: either refusal is acceptable (libclang builds differ: see the seed).
        named = any(choice.strip() in result.stderr for choice in wanted.split(" | "))
        expect(f"seed {seed.name}: exit 1, '{wanted}', nothing written",
               result.returncode == 1 and named and not out.exists()
               and not out.with_suffix(".bind-c.toml").exists()
               and tree_state(box) == before, result.stderr[-2000:])


def main():
    crux, cruxc, work = (Path(arg).resolve() for arg in sys.argv[1:4])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    golden_cases(crux, work)
    cache_cases(crux, work)
    malformed_manifest_cases(crux, work)
    run_case(crux, cruxc, work)
    refusal_cases(crux, work)
    dylib_table_cases(crux, cruxc, work)
    hostile_seed_cases(crux, work)
    idiom_cases(crux, work)
    sdk_idiom_cases(crux, cruxc, work)
    libclang_absent_cases(crux, work)
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all bind-c cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
