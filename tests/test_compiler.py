import copy
import hashlib
import json
import locale
import math
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import borrow_shapes as shapes
from host_timing import SCALE  # hang guards x shared-host load (D337)
from schema_check import validate
from legacy_syntax import canonical_source
from work_dir import work_dir

COMPILER = Path(sys.argv[1]).resolve()
WORK = work_dir(sys.argv[2])
ROOT = Path(__file__).resolve().parents[1]
SCHEMA = json.loads((ROOT / "docs/diagnostics.schema.json").read_text())
SEEDS = json.loads((ROOT / "docs/conformance_cases.json").read_text())
C_INTEROP = json.loads((ROOT / "docs/c_interop_cases.json").read_text())
SYNTAX = json.loads((ROOT / "docs/syntax_adjustment_cases.json").read_text())
# D152: the TSan build (CMake CRUX_SANITIZE_THREAD) sets 3; every other build leaves it unset = 1, so no
# bound moves outside the sanitizer build. Absolute CPU bounds scale by it; CPU ratios give way to units.
CPU_FACTOR = float(os.environ.get("CRUX_SANITIZER_CPU_FACTOR", "1"))
if CPU_FACTOR < 1:
    raise SystemExit(f"CRUX_SANITIZER_CPU_FACTOR={CPU_FACTOR}: must be >= 1")


INVOKE_LOCK = threading.Lock()
# sp6k: CRUX_INTERNAL_SPARSE_CROSSCHECK=1 runs the dense D410 oracle beside the shipped sparse engine
# (about 2-3 x the borrow pass on ordinary bodies). Hang guards grow by this factor; scale probes and
# cost bounds run the shipped engine instead (SHIPPED_ENGINE switches the oracle off for that run: the
# dense oracle is superlinear there), never a loosened bound.
ORACLE_FACTOR = 3 if os.environ.get("CRUX_INTERNAL_SPARSE_CROSSCHECK") == "1" else 1
SHIPPED_ENGINE = {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "0"}
# D452: small bodies take the dense engine by default; these tests pin the sparse engine on every
# body (units, scaling, hooks), so the cutoff is off unless a test asks for it
# (test_borrow_harness.py SmallBodyTests covers the default).
os.environ.setdefault("CRUX_INTERNAL_BORROW_SMALL", "0")


def slot_ir(slot):
    """A cache slot's --emit-llvm text: ir/<cgu>.ll concatenated in CGU order (P1c D35)."""
    files = sorted((slot / "ir").glob("*.ll"), key=lambda path: int(path.stem))
    return "".join(path.read_text() for path in files)


def function_body(ir, function):
    """The text of `function`'s definition in `ir`: a bucketed module (D36) can `declare` a function
    in an earlier CGU than the one defining it, so the first mention is not the definition."""
    start = re.search(r"^define [^\n]*@" + re.escape(function) + r"\(", ir, re.M)
    assert start, function
    body = ir[start.start():]
    return body[:body.index("\n}\n")]


def children_cpu_seconds():
    """User + system CPU seconds of all reaped POSIX children so far."""
    import resource
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def process_cpu_seconds(process):
    """User + kernel CPU seconds of a finished Windows child (its handle is still open).

    Uses Popen's private `_handle`: no public API exposes the child's process handle, and
    reopening it by pid after exit could name a recycled process."""
    import ctypes
    from ctypes import wintypes
    times = [wintypes.FILETIME() for _ in range(4)]
    if not ctypes.windll.kernel32.GetProcessTimes(wintypes.HANDLE(int(process._handle)),
                                                  *map(ctypes.byref, times)):
        return float("inf")
    ticks = lambda t: (t.dwHighDateTime << 32) | t.dwLowDateTime
    return (ticks(times[2]) + ticks(times[3])) / 1e7
REPORT_WORK = WORK
RUN = Path(tempfile.mkdtemp(prefix="run-",dir=WORK))
# Keep cache inspection local to this suite; previous runs must not affect its cost or observations.
WORK = RUN
sys.argv[1:] = sys.argv[3:]

def adapt_legacy_source(text):
    """Materialize archived language syntax without changing original artifacts or foreign files."""
    return canonical_source(text)


WIDE_TYPES = {"i128": (-2**127, 2**127 - 1), "u128": (0, 2**128 - 1)}
NARROW_TYPES = {"i8": (-2**7, 2**7 - 1), "i16": (-2**15, 2**15 - 1), "i32": (-2**31, 2**31 - 1),
                "i64": (-2**63, 2**63 - 1), "isize": (-2**63, 2**63 - 1), "u8": (0, 2**8 - 1),
                "u16": (0, 2**16 - 1), "u32": (0, 2**32 - 1), "u64": (0, 2**64 - 1),
                "usize": (0, 2**64 - 1)}
WIDE_OPS = {"add": "+", "sub": "-", "mul": "*", "div": "/", "rem": "%", "shl": "<<", "shr": ">>",
            "and": "&", "or": "|", "xor": "^", "eq": "==", "ne": "!=", "lt": "<", "le": "<=",
            "gt": ">", "ge": ">="}


def wide_values(t):
    """The boundary values of i128 / u128 (min, min+1, -1, 0, 1, 2^63-1, 2^63, 2^64-1, 2^64,
    max-1, max; u128 swaps -1 for 2 and 2^127 since it has no negatives)."""
    low, high = WIDE_TYPES[t]
    extra = [-1] if low < 0 else [2, 2**127]
    return sorted({low, low + 1, 0, 1, 2**63 - 1, 2**63, 2**64 - 1, 2**64, high - 1, high, *extra})


def wide_counts(t):
    """Shift counts of type `t`: in range, the first out of range, a negative, a huge one."""
    return sorted({0, 1, 2, 63, 64, 127, 128, 2**64, WIDE_TYPES[t][1]} | ({-1} if t == "i128" else set()))


def wide_model(op, a, b, t):
    """Exact result of `a op b` as ("ok", value) or ("trap", panic code), from Python integers."""
    low, high = WIDE_TYPES[t]
    if op in ("+", "-", "*"):
        r = a + b if op == "+" else a - b if op == "-" else a * b
        return ("ok", r) if low <= r <= high else ("trap", "P0001")
    if op in ("/", "%"):
        if b == 0:
            return ("trap", "P0002")
        if a == low and b == -1 and low < 0:
            return ("trap", "P0001")
        q = abs(a) // abs(b)
        q = -q if (a < 0) != (b < 0) else q
        return ("ok", q if op == "/" else a - q * b)
    if op in ("<<", ">>"):
        if b < 0 or b >= 128:
            return ("trap", "P0003")
        r = (a << b if op == "<<" else a >> b) & (2**128 - 1)
        return ("ok", r - 2**128 if low < 0 and r > high else r)
    if op in ("&", "|", "^"):
        return ("ok", a & b if op == "&" else a | b if op == "|" else a ^ b)
    return ("ok", {"==": a == b, "!=": a != b, "<": a < b, "<=": a <= b, ">": a > b, ">=": a >= b}[op])


def int_to_f32(n):
    """Round-to-nearest-even of an integer straight to f32 (no double rounding); None = +-inf."""
    magnitude = abs(n)
    if magnitude.bit_length() > 24:
        shift = magnitude.bit_length() - 24
        q, r = divmod(magnitude, 1 << shift)
        q += r > (1 << (shift - 1)) or (r == (1 << (shift - 1)) and q & 1)
        magnitude = q << shift
    return None if magnitude >= 2**128 else float(-magnitude if n < 0 else magnitude)


def wide_literal(v):
    return str(v) if isinstance(v, int) else (repr(v) if v >= 0 else "-" + repr(-v)).replace("e+", "e")


def wide_cast_model(value, source, target):
    """Result of `value as target`: ("ok", int | float | exact-f32-as-float) or ("trap", "P0004")."""
    if target in ("f32", "f64"):
        r = int_to_f32(value) if target == "f32" else float(value)
        return ("trap", "P0004") if r is None else ("ok", r)
    number = int(value)  # float sources truncate toward zero
    low, high = WIDE_TYPES.get(target) or NARROW_TYPES[target]
    return ("ok", number) if low <= number <= high else ("trap", "P0004")


class CompilerTests(unittest.TestCase):
    count = 0

    def fixture(self, text, name=None):
        CompilerTests.count += 1
        folder = RUN / (name or f"case_{self.count}")
        folder.mkdir(exist_ok=True)
        source = folder / "main.cx"
        source.write_bytes(text.encode() if isinstance(text, str) else text)
        return source

    def invoke(self, *args, env=None):
        """Run the compiler; `self.last_cpu` = its user + kernel CPU seconds. Cost bounds assert
        CPU, not wall: CPU stays put when ctest -j and other builds share the host, wall does
        not. The 20 s timeout is only the hang guard."""
        command = [str(COMPILER), *map(str, args)]
        # POSIX: the reaped-children rusage delta around the run is this child's CPU (plus
        # anything it waited for). The lock keeps concurrent invoke() calls from reaping inside
        # each other's window; other children reaped meanwhile could only raise the figure.
        with INVOKE_LOCK, subprocess.Popen(
                command, cwd=WORK, env=dict(os.environ, **env) if env else None,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                encoding="utf-8") as process:
            before = children_cpu_seconds() if os.name != "nt" else 0.0
            try:
                stdout, stderr = process.communicate(timeout=20 * SCALE * ORACLE_FACTOR)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
                raise
            if os.name == "nt":
                self.last_cpu = process_cpu_seconds(process)
            else:
                self.last_cpu = children_cpu_seconds() - before
        return subprocess.CompletedProcess(command, process.returncode, stdout, stderr)

    def envelope(self, result):
        self.assertTrue(0 <= result.returncode < 0x80000000,
                        f"compiler host crashed with exit code {result.returncode}: {result.stderr}")
        self.assertTrue(result.stdout.strip(), f"compiler produced no diagnostic envelope: {result.stderr}")
        data = json.loads(result.stdout)
        validate(data, SCHEMA)
        self.assertEqual(result.returncode == 0, data["status"] == "success", result.stderr)
        if data["status"] == "success":
            self.assertEqual(data["checks"]["ownership"], "passed")
        if data["checks"]["ownership"] != "not_run":
            self.assertEqual(data["checks"]["types"], "passed")
        for diagnostic in data["diagnostics"]:
            span = diagnostic["primary_span"]
            path = Path(span["file"])
            if path.exists():
                self.assertTrue(0 <= span["start_byte"] <= span["end_byte"] <= path.stat().st_size)
        return data

    def reject(self, text, code, status="error", env=None):
        source = self.fixture(text)
        result = self.invoke("check", source, "--format", "json", env=env)
        data = self.envelope(result)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(data["status"], status)
        self.assertIn(code, [d["code"] for d in data["diagnostics"]], data)
        return data

    def accept(self, text, env=None):
        source = self.fixture(text)
        result = self.invoke("check", source, "--format", "json", env=env)
        data = self.envelope(result)
        self.assertEqual(result.returncode, 0, data)
        return data

    def native(self, text, exit_code=None, panic=None, mode="debug"):
        source = self.fixture(text)
        executable = source.parent / ("program.exe" if os.name == "nt" else "program")
        args = ["build", source, "-o", executable, "--format", "json"]
        if mode == "release":
            args.append("--release")
        result = self.invoke(*args)
        data = self.envelope(result)
        self.assertEqual(result.returncode, 0, data)
        self.assertEqual(data["checks"]["code_generation"], "passed")
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
        if panic:
            self.assertNotEqual(run.returncode, 0)
            self.assertIn(panic, run.stderr)
            self.assertIn("main.cx:", run.stderr)
        else:
            self.assertEqual(run.returncode, exit_code, run.stderr)

    def resources(self, body, exit_code=42, frees=None, drops=None, mode="debug"):
        source = self.fixture("module resources; " + body)
        executable = source.parent / ("resources.exe" if os.name == "nt" else "resources")
        args = ["build", source, "-o", executable, "--trace-resources", "--format", "json"]
        if mode == "release":
            args.append("--release")
        result = self.invoke(*args)
        self.assertEqual(result.returncode, 0, self.envelope(result))
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
        self.assertEqual(run.returncode, exit_code, run.stderr)
        allocated, released, destroyed = [], [], []
        for event in run.stderr.splitlines():
            parts = event.split()
            if parts[0] == "crux.alloc":
                allocated.append((int(parts[1]), parts[2]))
            elif parts[0] == "crux.free":
                released.append((int(parts[1]), parts[2]))
            elif parts[0] == "crux.drop":
                destroyed.append(parts[1])
            else:
                self.fail(event)
        self.assertEqual(sorted(allocated), sorted(released), run.stderr)
        self.assertEqual(len(allocated), len(set(allocated)), run.stderr)
        self.assertEqual(len(released), len(set(released)), run.stderr)
        if frees is not None:
            self.assertEqual([i for i, _ in released], frees, run.stderr)
        if drops is not None:
            self.assertEqual(destroyed, ["resources." + name for name in drops], run.stderr)
        return source, executable, run

    def test_owned_transfers_and_returns(self):
        programs = [
            ("struct Item{value:i32;} fn main():i32{let x=new Item{value:42};return x.value;}", [1]),
            ("struct Item{value:i32;} fn create():own Item{let x=new Item{value:42};return move x;} fn consume(x:own Item):i32{return x.value;} fn main():i32{return consume(create());}", [1]),
            ("struct Item{value:i32;} fn Item.read(self:&Item):i32{return self.value;} fn main():i32{return (new Item{value:42}).read();}", [1]),
            ("struct Item{value:i32;} fn Item.consume(self:own Item):i32{return self.value;} fn main():i32{let x=new Item{value:42};return (move x).consume();}", [1]),
            ("struct Empty{} fn main():i32{new Empty{};return 42;}", [1]),
            ("struct Item{value:i32;} fn create():own Item{return new Item{value:42};} fn main():i32{let a=new Item{value:1};create();let b=new Item{value:2};return 42;}", [2,3,1]),
        ]
        for mode in ("debug", "release"):
            for body, order in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, frees=order, mode=mode)

    def test_owned_aggregate_cleanup(self):
        programs = [
            ("struct Item{value:i32;} struct Pair{first:own Item;second:own Item;} fn main():i32{let p:Pair={second:new Item{value:2},first:new Item{value:40}};return p.first.value+p.second.value;}", [1,2], ["Pair"]),
            ("struct Item{value:i32;} struct Pair{first:own Item;second:own Item;} fn make():Pair{return {first:new Item{value:40},second:new Item{value:2}};} fn consume(p:Pair):i32{return p.first.value+p.second.value;} fn main():i32{let p=make();return consume(move p);}", [2,1], ["Pair"]),
            ("struct Item{value:i32;} struct Pair{first:own Item;second:own Item;} fn main():i32{let p=new Pair{first:new Item{value:40},second:new Item{value:2}};return p.first.value+p.second.value;}", [2,1,3], ["Pair"]),
            ("struct Node{value:i32;next:own Node?;} fn main():i32{let root=new Node{value:42,next:new Node{value:1,next:null}};return root.value;}", [1,2], ["Node","Node"]),
        ]
        for mode in ("debug", "release"):
            for body, order, drops in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, frees=order, drops=drops, mode=mode)

    def test_owned_reassignment_and_loops(self):
        programs = [
            ("struct Item{value:i32;} fn consume(x:own Item){} fn main():i32{var a=new Item{value:1};a=new Item{value:2};consume(move a);a=new Item{value:42};return a.value;}", [1,2,3]),
            ("struct Item{value:i32;} struct Pair{item:own Item;} fn main():i32{var pair:Pair={item:new Item{value:1}};pair.item=new Item{value:42};return pair.item.value;}", [1,2]),
            ("struct Item{value:i32;} fn take(x:own Item){} fn work(flag:bool):i32{let a=new Item{value:42};if(flag){take(move a);return 21;}return a.value-21;}fn main():i32{return work(true)+work(false);}", [1,2]),
            ("struct Item{value:i32;} fn main():i32{var total=0;for(var i=0;i<4;i+=1){let a=new Item{value:i};if(i==1){continue;}if(i==3){break;}total+=a.value;}return total+40;}", [1,2,3,4]),
            ("struct Item{value:i32;} fn main():i32{for(var a=new Item{value:0};a.value<3;a.value+=1){let b=new Item{value:a.value};if(b.value==1){continue;}}return 42;}", [2,3,4,1]),
            ("struct Item{value:i32;} fn main():i32{var i=0;while((new Item{value:i}).value<3){let a=new Item{value:i};i+=1;}return 42;}", [1,2,3,4,5,6,7]),
            ("struct Item{value:i32;} fn tick(x:&mut i32):own Item{*x+=1;return new Item{value:*x};} fn main():i32{var i=0;for(;i<3;let step=tick(&mut i)){let body=new Item{value:i};}return 42;}", [1,2,3,4,5,6]),
        ]
        for mode in ("debug", "release"):
            for body, order in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, frees=order, mode=mode)

    def test_owned_optionals(self):
        programs = [
            ("struct Item{value:i32;} fn main():i32{let a:own Item?=new Item{value:42};if let b=move a{return b.value;}return 0;}", [1]),
            ("struct Item{value:i32;} fn main():i32{let a:own Item?=null;let b=(move a)??new Item{value:42};return b.value;}", [1]),
            ("struct Item{value:i32;} fn main():i32{let a:own Item?=new Item{value:42};let b=(move a)??new Item{value:1};return b.value;}", [1]),
            ("struct Item{value:i32;} fn make():own Item?{return new Item{value:1};}fn main():i32{if(make()!=null){return 42;}return 0;}", [1]),
            ("struct Item{value:i32;} fn main():i32{var a:own Item?=new Item{value:1};a=null;if let b=move a{return 0;}return 42;}", [1]),
            ("struct Item{value:i32;} fn main():i32{let a:(own Item?)?=new Item{value:42};if let b=move a{if let c=move b{return c.value;}}return 0;}", [1]),
        ]
        for mode in ("debug", "release"):
            for body, order in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, frees=order, mode=mode)

    def test_owned_borrows(self):
        programs = [
            "struct Item{value:i32;} fn add(x:&mut Item){x.value+=1;} fn main():i32{var x=new Item{value:40};add(&mut x);let y=&*x;return y.value+1;}",
            "struct Item{value:i32;} fn replace(x:&mut (own Item)){*x=new Item{value:42};} fn main():i32{var x=new Item{value:1};replace(&mut x);return x.value;}",
            "struct Item{value:i32;} struct Pair{left:own Item;right:own Item;} fn main():i32{var p:Pair={left:new Item{value:1},right:new Item{value:2}};let a=&mut p.left.value;let b=&mut p.right.value;*a=20;*b=22;return *a+*b;}",
            "struct Item{value:i32;} fn Item.add(self:&mut Item){self.value+=1;} fn main():i32{var x=new Item{value:40};x.add();x.value+=1;return x.value;}",
            "struct Item{value:i32;} fn main():i32{var x=new Item{value:21};x.value=x.value+21;return x.value;}",
            "struct Item{value:i32;} fn add(x:&mut Item):i32{x.value+=1;return x.value;} fn main():i32{var x=new Item{value:1};var y=new Item{value:41};x.value=add(&mut y);return x.value;}",
        ]
        for mode in ("debug", "release"):
            for body in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, mode=mode)

    def test_owned_rejections(self):
        prefix = "module reject_owned; struct Item{value:i32;} "
        cases = [
            ("fn main(){let x=new Item{value:1};let a=move x;let b=move x;}", "E0201", "error"),
            ("fn main(){let x=new Item{value:1};x.value=2;}", "E0104", "error"),
            ("fn main(){var x=new Item{value:1};let a=&*x;x=new Item{value:2};let b=a.value;}", "E0202", "error"),
            ("fn main(){var x=new Item{value:1};let a=&mut *x;let b=move x;let c=a.value;}", "E0202", "error"),
            ("fn main(){let x=new Item{value:1};let a:own Item?=x;}", "E0205", "error"),
            ("fn main(){let x:own Item?=new Item{value:1};if let a=x{}}", "E0205", "error"),
            ("struct Wrap{item:own Item;} fn main(){let p:Wrap={item:new Item{value:1}};let copy=p;}", "E0205", "error"),
            ("struct Wrap{item:own Item;} fn main(){let p=new Wrap{item:new Item{value:1}};let item=move p.item;}", "E0902", "unsupported"),
            ("struct Wrap{item:own Item;} fn main(){let item=(Wrap{item:new Item{value:1}}).item;}", "E0902", "unsupported"),
            ("fn main(){let r=&(new Item{value:1}).value;let x=*r;}", "E0902", "unsupported"),
            ("fn main(){var x=new Item{value:1};x=move x;}", "E0205", "error"),
            ("fn main(){let x=new Item{value:1};let a=&mut *x;}", "E0104", "error"),
            ("fn invalid(x:own (&i32)){} fn main(){}", "E0204", "error"),
            ("struct Wrap{item:own Item;} fn replace(x:&mut (own Wrap)):own Item{*x=new Wrap{item:new Item{value:2}};return new Item{value:3};} fn main(){var p=new Wrap{item:new Item{value:1}};p.item=replace(&mut p);}", "E0202", "error"),
            ("fn free(x:own Item):i32{return x.value;} fn main(){var x=new Item{value:1};x.value=free(move x);}", "E0202", "error"),
        ]
        for body, code, status in cases:
            with self.subTest(body=body):
                self.reject(prefix + body, code, status)

    PARTIAL = ("struct Item{value:i32;} struct Pair{a:own Item;b:own Item;} fn take(x:own Item){} "
               "fn pair(a:i32,b:i32):Pair{return {a:new Item{value:a},b:new Item{value:b}};} ")

    def test_partial_moves_execute(self):
        # D110: a field moves out of an aggregate without a custom destructor; the rest drops at
        # scope end, a reassigned field or whole value is whole again. Before R4a.6 every one
        # of these was E0902 (partial moves of noncopyable places).
        programs = [
            # The other field stays usable and drops at scope end; Pair itself never drops whole.
            ("fn main():i32{let p=pair(1,42);take(move p.a);return p.b.value;}", [1, 2], []),
            # Reinitialising the field makes the value whole again: dropped in field order b, a.
            ("fn main():i32{var p=pair(1,2);take(move p.a);p.a=new Item{value:40};"
             "return p.a.value+p.b.value;}", [1, 2, 3], []),
            # Reassigning the whole value drops only the field that is still there.
            ("fn main():i32{var p=pair(1,2);take(move p.a);p=pair(40,2);"
             "return p.a.value+p.b.value;}", [1, 2, 4, 3], []),
            # `x = f(move x.a)`: the rest of the old value drops at the assignment.
            ("fn wrap(x:own Item):Pair{return {a:move x,b:new Item{value:2}};} fn main():i32{"
             "var p=pair(40,9);p=wrap(move p.a);return p.a.value+p.b.value;}", [2, 3, 1], []),
            # Nested: only inner.b and c drop, in reverse field order.
            ("struct Outer{inner:Pair;c:own Item;} fn main():i32{let o:Outer={inner:pair(1,2),"
             "c:new Item{value:40}};take(move o.inner.a);return o.inner.b.value+o.c.value;}",
             [1, 3, 2], []),
            # A conditional move: the drop flag decides at scope end and on the early return.
            ("fn work(flag:bool):i32{let p=pair(1,21);if(flag){take(move p.a);return 21;}"
             "return p.b.value;} fn main():i32{return work(true)+work(false);}",
             [1, 2, 4, 3], []),
            ("fn work(flag:bool):i32{let p=pair(1,21);if(flag){take(move p.a);}return p.b.value;}"
             " fn main():i32{return work(true)+work(false);}", [1, 2, 4, 3], []),
            # Loops: a body local is whole again on each iteration; a field reinitialised per
            # iteration is moved again.
            ("fn main():i32{for(var i=0;i<3;i+=1){let p=pair(i,i);if(i==1){take(move p.a);"
             "continue;}}return 42;}", [2, 1, 3, 4, 6, 5], []),
            ("fn main():i32{var p=pair(0,42);for(var i=0;i<3;i+=1){take(move p.a);"
             "p.a=new Item{value:i};}return p.b.value;}", [1, 3, 4, 2, 5], []),
            # Partial moves out of a parameter, an `if let` binding and a match arm binding.
            ("fn sum(p:Pair):i32{take(move p.a);return p.b.value;} fn main():i32{"
             "return sum(pair(1,42));}", [1, 2], []),
            ("fn main():i32{let o:Pair?=pair(1,42);if let p=move o{take(move p.a);"
             "return p.b.value;}return 0;}", [1, 2], []),
            ("enum E{one{p:Pair},} fn main():i32{let e=E.one{p:pair(1,42)};"
             "match move e{.one{p}=>{take(move p.a);return p.b.value;},}}", [1, 2], []),
            # An optional field moves out like any other.
            ("struct Slot{o:own Item?;n:own Item;} fn main():i32{let s:Slot={o:new Item{value:40},"
             "n:new Item{value:2}};if let v=move s.o{return v.value+s.n.value;}return 0;}",
             [1, 2], []),
        ]
        for mode in ("debug", "release"):
            for body, frees, drops in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(self.PARTIAL + body, frees=frees, drops=drops, mode=mode)

    def test_partial_move_rejections(self):
        prefix = "module partial; " + self.PARTIAL
        cases = [
            # A whole use, borrow, move or return names the moved field (E0206).
            ("fn main(){let p=pair(1,2);take(move p.a);let q=move p;}", "E0206"),
            ("fn main(){let p=pair(1,2);take(move p.a);let r=&p;}", "E0206"),
            ("fn f():Pair{let p=pair(1,2);take(move p.a);return move p;}", "E0206"),
            ("fn f(c:bool){let p=pair(1,2);if(c){take(move p.a);}let q=move p;}", "E0206"),
            # The moved field itself: moved, maybe moved, moved on a loop's back edge.
            ("fn main(){let p=pair(1,2);take(move p.a);take(move p.a);}", "E0201"),
            ("fn main(){let p=pair(1,2);take(move p.a);let n=p.a.value;}", "E0201"),
            ("fn f(c:bool){let p=pair(1,2);if(c){take(move p.a);}take(move p.a);}", "E0203"),
            ("fn main(){let p=pair(1,2);for(var i=0;i<2;i+=1){take(move p.a);}}", "E0203"),
            # A custom destructor sees the whole value: no partial moves (spec l.340).
            ("struct D{a:own Item;} drop fn D(self:&mut D){} fn main(){"
             "let d:D={a:new Item{value:1}};take(move d.a);}", "E0206"),
            # Through a reference or an owned allocation: not implemented.
            ("fn f(p:&mut Pair){take(move p.a);}", "E0902"),
            ("fn main(){let p=new Pair{a:new Item{value:1},b:new Item{value:2}};take(move p.a);}",
             "E0902"),
            # The target's base is the moved value: overlapping move / reassignment.
            ("struct Outer{inner:Pair;} fn first(p:Pair):own Item{return move p.a;} fn main(){"
             "var o:Outer={inner:pair(1,2)};o.inner.a=first(move o.inner);}", "E0205"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                data = self.reject(prefix + body, code, "unsupported" if code == "E0902" else "error")
                self.assertEqual([d["code"] for d in data["diagnostics"]], [code], data)

    def test_borrowed_if_let(self):
        # Spec l.263: `if let` on a borrowed optional binds `&T` / `&mut T` to the payload in place.
        programs = [
            ("struct Item{value:i32;} fn main():i32{var o:own Item?=new Item{value:42};"
             "if let v=&o{return v.value;}return 0;}", 42),
            ("struct Item{value:i32;} fn main():i32{var o:own Item?=new Item{value:1};"
             "if let v=&mut o{v.value=42;}if let w=&o{return w.value;}return 0;}", 42),
            ("fn main():i32{var x:i32?=3;if let v=&mut x{*v=42;}if let w=x{return w;}return 0;}", 42),
            ("fn main():i32{let x:i32?=null;if let v=&x{return 1;}else{return 42;}}", 42),
            ("struct Item{value:i32;} fn get(o:&(own Item?)):i32{if let v=o{return v.value;}"
             "return 0;} fn main():i32{let o:own Item?=new Item{value:42};return get(&o);}", 42),
        ]
        for mode in ("debug", "release"):
            for body, exit_code in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(body, exit_code=exit_code, mode=mode)
        prefix = "module borrowed_if_let; struct Item{value:i32;} "
        cases = [
            ("fn main(){var o:own Item?=new Item{value:1};if let v=&mut o{o=null;v.value=2;}}", "E0202"),
            ("fn main(){var o:own Item?=new Item{value:1};if let v=&o{let t=move o;let n=v.value;}}",
             "E0202"),
            ("fn main(){let x:i32?=1;if let v=&mut x{}}", "E0104"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                data = self.reject(prefix + body, code)
                self.assertEqual([d["code"] for d in data["diagnostics"]], [code], data)

    def test_resource_trace_cache_mode(self):
        for mode in ("debug", "release"):
            source, executable, _ = self.resources("struct Item{value:i32;} fn main():i32{let item=new Item{value:42};return item.value;}", mode=mode)
            timing=source.parent/"timing.json"
            args=["build",source,"-o",executable,"--format","json","--timings",timing]+(["--release"] if mode=="release" else [])
            for flags,hit,traced in (([],False,False),([],True,False),(["--trace-resources"],False,True),(["--trace-resources"],True,True)):
                result=self.invoke(*args,*flags)
                self.assertEqual(result.returncode,0,self.envelope(result))
                self.assertEqual(json.loads(timing.read_text())["cache_hit"],hit)
                run=subprocess.run([str(executable)],capture_output=True,text=True,timeout=10 * SCALE)
                self.assertEqual(run.returncode,42,run.stderr)
                self.assertEqual("crux.alloc" in run.stderr,traced)
                self.assertEqual("crux.free" in run.stderr,traced)
                if not traced: self.assertEqual(run.stderr,"")

    def test_owned_modules_and_traits(self):
        source=self.module_fixture({
            "main.cx":'module app; import data as d; fn main():i32{let item=d::make();return d::take(move item);}',
            "data.cx":"module data; pub struct Wrap{value:Value;} struct Value{item:own Item;} struct Item{number:i32;} pub fn make():Wrap{return {value:{item:new Item{number:42}}};} pub fn take(x:Wrap):i32{return x.value.item.number;}",
        })
        executable=source.parent/("owned.exe" if os.name=="nt" else "owned")
        for flags in ([],["--release"]):
            result=self.invoke("build",source,"-o",executable,"--format","json",*flags)
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
        for text,code in (('let item=d::make();d::take(item);',"E0205"),('let item=d::make();let number=item.value;',"E0111")):
            source.write_text("module app; import data as d; fn main(){"+text+"}")
            data=self.envelope(self.invoke("check",source,"--format","json"))
            self.assertEqual(data["diagnostics"][0]["code"],code)

    def test_custom_destructor_execution(self):
        prefix="struct D{value:i32;} struct Marker{} drop fn D(self:&mut D){new Marker{};} "
        programs=[
            ("fn main():i32{var d:D={value:1};defer take(move d);d=D{value:42};return d.value;} fn take(d:D){}",[1,2],["D","D"]),
            ("fn main():i32{let d:D={value:42};return d.value;}",[1],["D"]),
            ("fn make():D{return {value:42};} fn take(d:D):i32{return d.value;} fn main():i32{let d=make();return take(move d);}",[1],["D"]),
            ("fn main():i32{let d=new D{value:42};return d.value;}",[2,1],["D"]),
            ("fn main():i32{var d:D={value:1};d=D{value:42};return d.value;}",[1,2],["D","D"]),
            ("fn main():i32{let d:D?={value:42};if let x=move d{return x.value;}return 0;}",[1],["D"]),
            ("fn main():i32{let d:D?=null;return 42;}",[],[]),
            ("fn D.value_of(self:&D):i32{return self.value;} fn main():i32{return D{value:42}.value_of();}",[1],["D"]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in programs:
                with self.subTest(body=body,mode=mode):
                    self.resources(prefix+body,frees=frees,drops=drops,mode=mode)
            self.native("module destructor_panic; struct D{value:i32;} drop fn D(self:&mut D){let zero=self.value-self.value;let impossible=1/zero;} fn main():i32{let d:D={value:42};return 42;}",panic="P0002",mode=mode)

    def test_destructor_field_order_and_helpers(self):
        prefix="struct Child{value:i32;} struct Parent{first:own Child;second:own Child;} struct Marker{} drop fn Child(self:&mut Child){new Marker{};} drop fn Parent(self:&mut Parent){new Marker{};} "
        for mode in ("debug","release"):
            self.resources(prefix+"fn main():i32{let p:Parent={first:new Child{value:40},second:new Child{value:2}};return p.first.value+p.second.value;}",frees=[3,4,2,5,1],drops=["Parent","Child","Child"],mode=mode)
            self.resources("struct D{value:i32;} struct Marker{} fn edit(x:&mut D){x.value+=1;} fn forward(x:&mut D){edit(x);} drop fn D(self:&mut D){forward(self);new Marker{};} fn main():i32{let d:D={value:42};return d.value;}",frees=[1],drops=["D"],mode=mode)

    def test_destructor_rejections(self):
        prefix="module destructor_errors; struct D{value:i32;} "
        cases=[
            ("drop fn D(self:&D){} fn main(){}","E0102"),
            ("drop fn D(var self:&mut D){} fn main(){}","E0102"),
            ("drop fn D(other:&mut D){} fn main(){}","E0102"),
            ("drop fn D(self:&mut D,extra:i32){} fn main(){}","E0102"),
            ("drop fn D(self:&mut D):i32{return 1;} fn main(){}","E0210"),
            ("drop fn D(self:&mut D) fails D{} fn main(){}","E0210"),
            ("drop fn D(self:&mut D){} drop fn D(self:&mut D){} fn main(){}","E0101"),
            ("drop fn Missing(self:&mut D){} fn main(){}","E0111"),
            ("drop fn D(self:&mut D){*self=D{value:1};} fn main(){}","E0210"),
            ("fn replace(x:&mut D){*x=D{value:1};} drop fn D(self:&mut D){replace(self);} fn main(){}","E0210"),
            ("fn replace(x:&mut D){*x=D{value:1};} fn forward(x:&mut D){let alias=move x;replace(alias);} drop fn D(self:&mut D){forward(self);} fn main(){}","E0210"),
            ("fn left(x:&mut D,n:i32){if(n>0){right(x,n-1);}else{*x=D{value:1};}} fn right(x:&mut D,n:i32){left(x,n);} drop fn D(self:&mut D){right(self,1);} fn main(){}","E0210"),
            ("drop fn D(self:&mut D){} fn main(){let d:D={value:1};let copy=d;}","E0205"),
            ("drop fn D(self:&mut D){} fn main(){let d:D={value:1};let moved=move d;let seen=d.value;}","E0201"),
            ("drop fn D(self:&D){} fn main(){}","E0102"),
            ("drop fn D(var self:&mut D){} fn main(){}","E0102"),
            ("drop fn D(self:&mut D,other:i32){} fn main(){}","E0102"),
            ("drop fn D(self:&mut D){} drop fn D(self:&mut D){} fn main(){}","E0101"),
            ("drop fn D(self:&mut D) fails i32{} fn main(){}","E0210"),
        ]
        for body,code in cases:
            with self.subTest(body=body):self.reject(prefix+body,code)

    def test_defer_registration_and_execution(self):
        programs=[
            "fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=0;{defer add(&mut x,42);}return x;}",
            "fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=0;var n=42;{defer add(&mut x,n);n=99;}return x;}",
            "fn inc(x:&mut i32):i32{*x+=1;return *x;} fn add(x:&mut i32,a:i32,b:i32){*x=a*10+b;} fn main():i32{var x=0;var n=2;{defer add(&mut x,inc(&mut n),inc(&mut n));}return x+8;}",
            "fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=41;let r=&mut x;{defer add(r,1);}return x;}",
            "fn add(x:&mut i32,n:i32){*x+=n;} fn work():i32{var x=1;defer add(&mut x,41);return 42;} fn main():i32{return work();}",
            "fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=40;var n=2;{defer add(&mut x,n);n=100;}return x;}",
            "struct Counter{value:i32;} fn Counter.add(self:&mut Counter,n:i32){self.value+=n;} fn main():i32{var c:Counter={value:40};{defer c.add(2);}return c.value;}",
            "struct Pair{left:i32;right:i32;} fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var p:Pair={left:20,right:20};{defer add(&mut p.left,1);p.right+=1;}return p.left+p.right;}",
            "fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=0;for(var i=0;i<3;i+=1){defer add(&mut x,14);}return x;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module deferred; "+body,42,mode=mode)

    def test_defer_owned_cleanup_order(self):
        programs=[
            ("struct Item{value:i32;} fn consume(x:own Item){} fn main():i32{let a=new Item{value:1};defer consume(move a);let b=new Item{value:2};return 42;}",[2,1],[]),
            ("struct Item{value:i32;} fn consume(x:own Item){} fn main():i32{defer consume(new Item{value:1});defer consume(new Item{value:2});return 42;}",[2,1],[]),
            ("struct Item{value:i32;} fn create():own Item{return new Item{value:1};} fn main():i32{let a=new Item{value:1};defer create();let b=new Item{value:2};return 42;}",[2,3,1],[]),
            ("struct Item{value:i32;} fn Item.consume(self:own Item){} fn main():i32{let a=new Item{value:1};defer (move a).consume();return 42;}",[1],[]),
            ("struct Item{value:i32;} struct Marker{} fn inspect(x:&Item){new Marker{};} fn main():i32{let x=new Item{value:42};defer inspect(&x);return x.value;}",[2,1],[]),
            ("struct D{value:i32;} struct Marker{} drop fn D(self:&mut D){defer marker();new Marker{};} fn marker(){new Marker{};} fn main():i32{let d:D={value:42};return d.value;}",[1,2],["D"]),
            ("struct Item{value:i32;} fn consume(x:own Item){} fn main():i32{for(var i=0;i<3;i+=1){defer consume(new Item{value:i});let second=new Item{value:i};if(i==0){continue;}if(i==1){break;}}return 42;}",[2,1,4,3],[]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in programs:
                with self.subTest(body=body,mode=mode):self.resources(body,frees=frees,drops=drops,mode=mode)

    def test_defer_borrow_rejections(self):
        prefix="module deferred_errors; fn inspect(x:&i32){} fn edit(x:&mut i32){*x+=1;} "
        cases=[
            ("fn main(){var x=1;defer inspect(&x);x=2;}","E0202","error"),
            ("fn main(){var x=1;defer edit(&mut x);let y=x;}","E0202","error"),
            # Returning a value a defer still mutably borrows is rejected, so no copy-timing rule
            # for it is needed (docs/architecture/aggregate-memory.md step 3).
            ("struct W{a:i64;b:u8[4];} fn bump(w:&mut W){w.a+=1;} fn f():W{var x=W{a:1,b:[1,2,3,4]};defer bump(&mut x);return x;} fn main(){}","E0202","error"),
            ("fn main(){var x=1;let r=&mut x;defer edit(r);*r=2;}","E0202","error"),
            ("struct Item{value:i32;} fn main(){var x=new Item{value:1};defer inspect(&x.value);let y=move x;}","E0202","error"),
            ("struct Item{value:i32;} fn main(){var x=new Item{value:1};defer inspect(&x.value);x=new Item{value:2};}","E0202","error"),
            ("struct Item{value:i32;} fn main(){defer inspect(&(new Item{value:1}).value);}","E0902","unsupported"),
            ("struct Item{value:i32;} fn consume(x:own Item){} fn main(){let x=new Item{value:1};defer consume(x);}","E0205","error"),
            ("fn main(){defer 42;}","E0106","error"),
            ("struct D{value:i32;} fn replace(x:&mut D){*x=D{value:1};} drop fn D(self:&mut D){defer replace(self);} fn main(){}","E0210","error"),
        ]
        for body,code,status in cases:
            with self.subTest(body=body):self.reject(prefix+body,code,status)

    def test_destructor_modules_and_effect_metadata(self):
        source=self.module_fixture({
            "main.cx":'module app; import data as d; fn main():i32{let v=d::make();return d::get(&v);}',
            "data.cx":"module data; pub struct Value{number:i32;} pub fn make():Value{return {number:42};} pub fn get(v:&Value):i32{return v.number;} drop fn Value(self:&mut Value){new Marker{};} struct Marker{}",
        })
        executable=source.parent/("destructor.exe" if os.name=="nt" else "destructor")
        result=self.invoke("build",source,"-o",executable,"--trace-resources","--format","json")
        self.assertEqual(result.returncode,0,self.envelope(result))
        run=subprocess.run([str(executable)],capture_output=True,text=True,timeout=10 * SCALE)
        self.assertEqual(run.returncode,42,run.stderr)
        self.assertEqual(run.stderr.splitlines(),["crux.drop data.Value","crux.alloc 1 data.Marker","crux.free 1 data.Marker"])
        source.write_text('module app; import data as d; drop fn d.Value(self:&mut d::Value){} fn main(){}')
        result=self.invoke("check",source,"--format","json")
        self.assertEqual(self.envelope(result)["diagnostics"][0]["code"],"E0111")
        source.write_text("module app; import data as d; fn main(){}")
        dependency=source.parent/"data.cx"
        dependency.write_text("module data; pub struct V{n:i32;} pub fn change(v:&mut V){v.n=1;}")
        def build_metadata():
            result=self.invoke("build",source,"-o",executable,"--format","json")
            self.assertEqual(result.returncode,0,self.envelope(result))
            # The earlier --trace-resources build keeps its own cache entry for this output (the
            # trace mode is part of the key but not recorded in metadata.json), so take the
            # newest entry: the build that just ran. Glob order is filesystem order.
            matches=[(path.stat().st_mtime_ns,json.loads(path.read_text()))
                     for path in (WORK/".crux/compiler/cache").glob("*/metadata.json")]
            matches=[(mtime,data) for mtime,data in matches if data["output"]==str(executable)]
            if not matches: self.fail("missing module metadata")
            data=max(matches,key=lambda match:match[0])[1]
            return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"]=="data")
        original=build_metadata()
        dependency.write_text(dependency.read_text().replace("v.n=1;","v.n=2;"))
        self.assertEqual(build_metadata(),original)
        dependency.write_text(dependency.read_text().replace("v.n=2;","*v=V{n:2};"))
        replacement=build_metadata();self.assertNotEqual(replacement,original)
        dependency.write_text(dependency.read_text()+" drop fn V(self:&mut V){}")
        self.assertNotEqual(build_metadata(),replacement)

    def test_cleanup_analysis_bounds(self):
        # No per-function count: 5000 deferred calls (above the old 4096 cap) compile and run.
        self.native("module many_defers; fn done(){} fn main():i32{"+"defer done();"*5000+"return 42;}",42)
        chain="".join(f"fn h{i}(v:&mut D){{h{i+1}(v);}}" for i in range(299))
        self.reject("module bounded_effects; struct D{n:i32;} "+chain+"fn h299(v:&mut D){*v=D{n:0};} drop fn D(self:&mut D){h0(self);} fn main(){}","E0210")

    def test_enum_values_and_expression_matching(self):
        programs=[
            "enum Mode{off,on,} fn main():i32{let m:Mode=.on;return match m{.off=>0,.on=>42,};}",
            "enum Event{quit,resize{width:i32,height:i32},} fn main():i32{let e=Event.resize{height:22,width:20};let copy=e;return match copy{.quit=>0,.resize{width,height}=>width+height,};}",
            "enum Event{a,b{number:i32},c,} fn make(flag:bool):Event{if(flag){return .b{number:42};}return Event.a;} fn main():i32{return match make(true){.b{number:result}=>result,_=>0,};}",
            "enum Choice{a,b,} fn main():i32{let value:Choice?=Choice.a;if let c=value{return match c{.a=>42,.b=>0,};}return 1;}",
            "enum Choice{a,b,} fn main():i32{let c=Choice.a;let value:i32?=match c{.a=>42,.b=>null,};return value??0;}",
            "enum Number{value{n:i32},} fn get(n:Number):i32{return match n{.value{n}=>n,};} fn main():i32{return get(.value{n:42});}",
            "enum Empty{a,} struct Holder{v:Empty;} fn main():i32{var b:Holder={v:Empty.a};b.v=.a;return match b.v{.a=>42,};}",
            "enum Choice{a,b,} fn main():i32{var c=Choice.a;c=Choice.b;return match c{.a=>0,.b=>42,};}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module enum_values; "+body,42,mode=mode)

    def test_enum_owned_matching_cleanup(self):
        programs=[
            ("struct Item{n:i32;} enum Event{none,items{first:own Item,second:own Item},} fn main():i32{let e=Event.items{first:new Item{n:20},second:new Item{n:22}};return match move e{.none=>0,.items{first,second}=>first.n+second.n,};}",[2,1],[]),
            ("struct Item{n:i32;} enum Event{none,items{first:own Item,second:own Item},} fn main():i32{let e=Event.items{first:new Item{n:42},second:new Item{n:0}};return match move e{.none=>0,.items{first}=>first.n,};}",[2,1],[]),
            ("struct Item{n:i32;} enum Event{none,item{value:own Item},} fn main():i32{let e=Event.item{value:new Item{n:42}};match move e{_=>{}}return 42;}",[1],["Event"]),
            ("struct Item{n:i32;} enum Event{none,item{value:own Item},} fn main():i32{let e=Event.item{value:new Item{n:42}};let x=match move e{.none=>new Item{n:1},.item{value}=>move value,};return x.n;}",[1],[]),
            ("struct Item{n:i32;} enum Event{none,item{value:own Item},} fn main():i32{var e=Event.item{value:new Item{n:1}};e=Event.none;return 42;}",[1],["Event","Event"]),
            ("struct Item{n:i32;} enum Event{none,item{value:own Item},} fn main():i32{let e:Event?=Event.item{value:new Item{n:42}};if let value=move e{return match move value{.none=>0,.item{value}=>value.n,};}return 0;}",[1],[]),
            ("struct D{n:i32;} struct Marker{} drop fn D(self:&mut D){new Marker{};} enum Event{d{value:D},} fn main():i32{let e=Event.d{value:D{n:42}};return match move e{.d{value}=>value.n,};}",[1],["D"]),
            ("struct Item{n:i32;} struct Marker{} enum Event{items{first:own Item,second:own Item},} fn main():i32{let e=Event.items{second:new Item{n:22},first:new Item{n:20}};match move e{.items{second}=>{new Marker{};}}return 42;}",[3,1,2],[]),
            ("struct Item{n:i32;} fn take(x:own Item){} enum E{one{item:own Item},} fn main():i32{let e=E.one{item:new Item{n:42}};match move e{.one{item}=>{defer take(move item);return 42;}}}",[1],[]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in programs:
                with self.subTest(body=body,mode=mode):self.resources(body,frees=frees,drops=drops,mode=mode)

    def test_enum_statement_control_flow(self):
        programs=[
            "enum Choice{a,b,} fn read(c:Choice):i32{match c{.a=>{return 42;}.b=>{return 0;}}}fn main():i32{return read(Choice.a);}",
            "enum Choice{a,b,} fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=0;let c=Choice.a;match c{.a=>{defer add(&mut x,42);}.b=>{x=1;}}return x;}",
            "enum Step{skip,stop,add,} fn choose(i:i32):Step{if(i==1){return .skip;}if(i==3){return .stop;}return .add;} fn main():i32{var total=40;for(var i=0;i<4;i+=1){match choose(i){.skip=>{continue;}.stop=>{break;}.add=>{total+=i;}}}return total;}",
            "enum E{a,} fn main():i32{let e=E.a;match e{.a=>41,}+1;return 42;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module enum_flow; "+body,42,mode=mode)

    def test_enum_nested_and_reference_results(self):
        programs=[
            "enum Choice{a,b,} fn use(a:&i32,b:&i32):i32{return *a+*b;} fn main():i32{var x=20;var y=22;let c=Choice.a;return use(&x,match c{.a=>&y,.b=>&x,});}",
            "enum Choice{a,b,} fn main():i32{let x=42;let y=1;let c=Choice.a;let r=match c{.a=>&x,.b=>&y,};return *r;}",
            "enum Choice{a,b,} fn main():i32{let c=Choice.a;return match c{.a=>match c{.a=>42,.b=>1,},.b=>0,};}",
            "enum Tree{leaf{n:i32},branch{child:own Holder},} struct Holder{value:Tree;} fn main():i32{let t=Tree.branch{child:new Holder{value:Tree.leaf{n:42}}};return 42;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module enum_nested; "+body,42,mode=mode)

    def test_v8_enum_statement_temporary_lifetime(self):
        for mode in ("debug","release"):
            self.resources("enum E{a,b,} struct Holder{value:E;} struct Marker{} fn make():own Holder{return new Holder{value:E.a};} fn main():i32{match make().value{.a=>{new Marker{};new Marker{};}.b=>{}}return 42;}",frees=[2,3,1],mode=mode)
            self.resources("enum E{a,b,} struct Holder{value:E;} struct Marker{} fn make():own Holder{return new Holder{value:E.a};} fn main():i32{match make().value{.a=>{new Marker{};new Marker{};return 42;}.b=>{return 0;}}}",frees=[2,3,1],mode=mode)
            self.resources("enum E{a,b,} struct Holder{value:E;} struct Marker{} fn make():own Holder{return new Holder{value:E.a};} fn main():i32{for(var i=0;i<2;i+=1){match make().value{.a=>{new Marker{};if(i==0){continue;}break;}.b=>{}}}return 42;}",frees=[2,1,4,3],mode=mode)

    def test_enum_modules_and_interface(self):
        source=self.module_fixture({
            "main.cx":'module app; import data as d; fn main():i32{let e=d::make();return match e{.number{value}=>value,_=>0,};}',
            "data.cx":"module data; pub enum Event{none,number{pub value:i32},} pub fn make():Event{return .number{value:42};}",
        })
        executable=source.parent/("enum.exe" if os.name=="nt" else "enum")
        def build():
            result=self.invoke("build",source,"-o",executable,"--format","json")
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
            for path in (WORK/".crux/compiler/cache").glob("*/metadata.json"):
                data=json.loads(path.read_text())
                if data["output"]==str(executable):
                    return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"]=="data")
            self.fail("missing enum interface")
        original=build()
        dependency=source.parent/"data.cx"
        dependency.write_text(dependency.read_text().replace("value:42","value:6*7"))
        self.assertEqual(build(),original)
        dependency.write_text(dependency.read_text().replace("none,number","number").replace("pub value:i32},","pub value:i32},none,"))
        reordered=build();self.assertNotEqual(original,reordered)
        dependency.write_text(dependency.read_text().replace("pub value:i32","value:i32"))
        result=self.invoke("check",source,"--format","json")
        self.assertEqual(self.envelope(result)["diagnostics"][0]["code"],"E0111")
        source.write_text('module app; import data as d; fn main():i32{let e:d::Event=d::Event.none;return match e{.none=>42,_=>0,};}')
        self.assertEqual(self.invoke("check",source,"--format","json").returncode,0)
        dependency.write_text(dependency.read_text().replace("pub enum Event","enum Event"))
        result=self.invoke("check",source,"--format","json")
        self.assertEqual(self.envelope(result)["diagnostics"][0]["code"],"E0111")

    def test_enum_analysis_bounds_and_branch_moves(self):
        source=self.fixture("module enum_recovery; const broken:i32=; enum E{one{n i32},} fn main(){let = 1;}")
        result=self.invoke("check",source,"--format","json")
        data=self.envelope(result)
        self.assertGreaterEqual(sum(d["code"]=="E0003" for d in data["diagnostics"]),3)
        self.assertEqual(data["checks"]["types"],"partial")
        # No variant count cap (the old one was 4096): the tag is i32.
        variants=",".join(f"v{i}" for i in range(5000))
        self.native("module enum_bounds; enum Large{"+variants+",} fn pick(e:Large):i32{return match e{.v4999=>42,_=>0,};} fn main():i32{return pick(.v4999);}",42)
        self.reject("module enum_join; enum E{a,b,} struct Item{n:i32;} fn take(x:own Item){} fn run(e:E){let x=new Item{n:1};match e{.a=>{take(move x);}.b=>{}}let n=x.n;} fn main(){}","E0203")

    def test_enum_rejections(self):
        cases=[
            ("enum E{} fn main(){}","E0102","error"),
            ("enum E{a,a,} fn main(){}","E0101","error"),
            ("enum E{a{x:i32,x:i32},} fn main(){}","E0101","error"),
            ("enum E{a{x:&i32},} fn main(){}","E0204","error"),
            ("enum E{a{x:E},} fn main(){}","E0102","error"),
            ("enum E{a{x:i32},} fn main(){let v=E.a{};}","E0103","error"),
            ("enum E{a{x:i32},} fn main(){let v=E.a{x:1,x:2};}","E0101","error"),
            ("enum E{a,b,} fn main(){let c=E.a;let n=match c{.a=>1,};}","E0310","error"),
            ("enum E{a,b,} fn main(){let c=E.a;let n=match c{.a=>1,.a=>2,.b=>3,};}","E0311","error"),
            ("enum E{a,b,} fn main(){let c=E.a;let n=match c{_=>1,.a=>2,};}","E0311","error"),
            ("enum E{a,} fn main(){let c=E.a;let n=match c{.unknown=>1,};}","E0100","error"),
            ("enum E{a,} fn main(){let c=E.a;let n=match c{.a=>true,};let x:i32=n;}","E0102","error"),
            ("enum E{a,b,} fn main(){let c=E.a;let n=match c{.a=>1,.b=>true,};}","E0102","error"),
            ("enum E{a,} fn main(){let c=E.a;let n=match c{.a=>{return;}};}","E0901","unsupported"),
            ("struct Item{n:i32;} enum E{a{item:own Item},} fn main(){let e=E.a{item:new Item{n:1}};let n=match e{.a{item}=>item.n,};}","E0205","error"),
            ("struct Item{n:i32;} enum E{a{item:own Item},} fn main(){let e=E.a{item:new Item{n:1}};let n=match move e{.a{item}=>item.n,};let copy=move e;}","E0201","error"),
            ("struct Item{n:i32;} enum E{a{item:own Item},} fn main(){let e=E.a{item:new Item{n:1}};let r=match move e{.a{item}=>&item.n,};let n=*r;}","E0204","error"),
        ]
        for body,code,status in cases:
            with self.subTest(body=body):self.reject("module enum_bad; "+body,code,status)

    def test_borrowed_enum_matching_execution(self):
        programs = [
            "enum E{none,data{n:i32},}fn read(e:&E):i32{return match e{.none=>0,.data{n}=>*n,};}fn main():i32{let e=E.data{n:21};return read(&e)+read(&e);}",
            "enum E{none,data{n:i32},}fn edit(e:&mut E){match e{.none=>{}.data{n}=>{*n+=1;}}match e{.none=>{}.data{n}=>{*n+=1;}}}fn main():i32{var e=E.data{n:40};edit(&mut e);return match &e{.none=>0,.data{n}=>*n,};}",
            "enum E{pair{a:i32,b:i32},}fn main():i32{var e=E.pair{a:20,b:20};match &mut e{.pair{a,b}=>{*a+=1;*b+=1;}}return match &e{.pair{a,b}=>*a+*b,};}",
            "enum E{data{n:i32},none,}fn main():i32{var e=E.data{n:40};match &mut e{.data{n}=>{*n+=1;e=E.data{n:42};}.none=>{}}return match &e{.data{n}=>*n,.none=>0,};}",
            "enum E{data{n:i32},none,}fn replace(e:&mut E):i32{*e=E.none;return 42;}fn main():i32{var e=E.data{n:1};return match &e{.data{n}=>replace(&mut e),.none=>0,};}",
            "enum E{data{n:i32},none,}fn replace(e:&mut E):i32{*e=E.none;return 42;}fn main():i32{var e=E.data{n:1};match &e{.data{n}=>replace(&mut e),.none=>0,};return 42;}",
            "enum E{data{n:i32},none,}fn add(n:&mut i32){*n+=2;}fn main():i32{var e=E.data{n:40};match &mut e{.data{n}=>{defer add(n);}.none=>{}}return match &e{.data{n:answer}=>*answer,_=>0,};}",
            "enum E{data{n:i32},}fn main():i32{var e=E.data{n:40};for(var i=0;i<3;i+=1){match &mut e{.data{n}=>{if(i==0){continue;}*n+=1;if(i==2){break;}}}}return match &e{.data{n}=>*n,};}",
            "enum E{a,b,}fn main():i32{var e=E.a;return match &mut e{_=>42,};}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module borrowed_match; " + body, 42, mode=mode)
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertIn("borrowed_enum_matching", caps["features"])
        self.assertNotIn("borrowed_enum_matching", caps["unsupported"])

    def test_borrowed_enum_matching_returns(self):
        programs = [
            "enum E{none,data{n:i32},}fn get(e:&E):&i32?{return match e{.none=>null,.data{n}=>n,};}fn main():i32{let e=E.data{n:42};if let n=get(&e){return *n;}return 0;}",
            "enum E{none,data{n:i32},}fn get(e:&mut E):&mut i32?{match e{.none=>{return null;}.data{n}=>{return move n;}}}fn main():i32{var e=E.data{n:40};if let n=get(&mut e){*n+=2;}return match &e{.data{n}=>*n,_=>0,};}",
            "enum E{data{n:i32},}fn get(e:&mut E):&mut i32{return match e{.data{n}=>&mut *n,};}fn main():i32{var e=E.data{n:40};let parent=&mut e;*get(parent)+=1;*get(parent)+=1;return match parent{.data{n}=>*n,};}",
            "struct P{a:i32;b:i32;}enum E{data{p:P},}fn get(e:&mut E):&mut P{return match e{.data{p}=>move p,};}fn main():i32{var e=E.data{p:P{a:20,b:20}};let p=get(&mut e);let a=&mut p.a;let b=&mut p.b;*a+=1;*b+=1;return match &e{.data{p}=>p.a+p.b,};}",
            "enum E{data{n:i32},}fn main():i32{var e=E.data{n:40};let r=match &e{.data{n}=>n,};let previous=*r;e=E.data{n:42};return match &e{.data{n}=>*n,};}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module borrowed_return_match; " + body, 42, mode=mode)

    def test_borrowed_enum_matching_cleanup(self):
        programs = [
            "struct Item{n:i32;}enum E{none,data{item:own Item},}fn read(e:&E):i32{return match e{.data{item}=>item.n,_=>0,};}fn main():i32{let e=E.data{item:new Item{n:21}};return read(&e)+read(&e);}",
            "struct Item{n:i32;}enum E{data{first:own Item,second:own Item},}fn main():i32{let e=E.data{first:new Item{n:40},second:new Item{n:2}};let n=match &e{.data{first}=>first.n,};match &e{_=>{}}return n+2;}",
            "struct Item{n:i32;}enum E{data{item:own Item},}fn main():i32{var e=E.data{item:new Item{n:1}};match &mut e{.data{item}=>{*item=new Item{n:42};}}return match &e{.data{item}=>item.n,};}",
            "struct Item{n:i32;}enum E{data{item:own Item},}fn get(e:&E):&i32{return match e{.data{item}=>&item.n,};}fn consume(e:E){}fn main():i32{let e=E.data{item:new Item{n:42}};let r=get(&e);let n=*r;consume(move e);return n;}",
            "struct Item{n:i32;}enum E{data{item:own Item},}fn read(e:&E):i32{match e{.data{item}=>{return item.n;}}}fn main():i32{let e=E.data{item:new Item{n:42}};return read(&e);}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.resources(body, mode=mode)

    def test_borrowed_enum_matching_rejections(self):
        cases = [
            ("enum E{data{n:i32},}fn main(){let e=E.data{n:1};match &e{.data{n}=>{let value:i32=n;}}}", "E0102"),
            ("enum E{data{n:i32},}fn main(){let e=E.data{n:1};match &e{.data{n}=>{*n=2;}}}", "E0104"),
            ("enum E{data{n:i32},}fn main(){var e=E.data{n:1};match &mut e{.data{n}=>{let copy=n;}}}", "E0205"),
            ("enum E{data{n:i32},}fn main(){var e=E.data{n:1};match &e{.data{n}=>{e=E.data{n:2};let x=*n;}}}", "E0202"),
            ("enum E{data{n:i32},}fn main(){var e=E.data{n:1};let r=match &e{.data{n}=>n,};e=E.data{n:2};let x=*r;}", "E0202"),
            ("enum E{data{n:i32},}fn edit(e:&mut E){match e{.data{n}=>{*e=E.data{n:2};*n=3;}}}fn main(){}", "E0202"),
            ("enum E{data{n:i32},}fn read(n:&i32){}fn main(){var e=E.data{n:1};match &e{.data{n}=>{defer read(n);e=E.data{n:2};}}}", "E0202"),
            ("enum E{data{n:i32},}fn main(){let outer=1;var escaped=&outer;{let e=E.data{n:2};escaped=match &e{.data{n}=>n,};}let x=*escaped;}", "E0204"),
            ("enum E{data{n:i32},}fn get(e:&E):&i32{let local=E.data{n:1};return match &local{.data{n}=>n,};}fn main(){}", "E0204"),
            ("enum E{data{n:i32},}fn get(a:&E,b:&E):&i32 from a{return match b{.data{n}=>n,};}fn main(){}", "E0204"),
            ("enum E{a,b,}fn main(){let e=E.a;match &e{.a=>{}}}", "E0310"),
            ("fn main(){let x=1;match &x{_=>{}}}", "E0102"),
            ("struct Item{n:i32;}enum E{data{item:own Item},}fn main(){let e=E.data{item:new Item{n:1}};let r=match &e{.data{item}=>&item.n,};let moved=move e;let n=*r;}", "E0202"),
            ("struct Item{n:i32;}enum E{data{item:own Item},}fn main(){var e=E.data{item:new Item{n:1}};match &mut e{.data{item}=>{let r=&item.n;*item=new Item{n:2};let n=*r;}}}", "E0202"),
            ("enum E{a,}fn both(a:&mut i32,b:i32){}fn main(){var x=1;let e=E.a;both(&mut x,match &e{.a=>x,});}", "E0202"),
            ("enum E{data{n:i32},}fn edit(e:&mut E){match move e{.data{n}=>{*n=1;}}match e{.data{n}=>{*n=2;}}}fn main(){}", "E0201"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module borrowed_bad; " + body, code)

    def test_borrowed_enum_matching_modules_and_lowering(self):
        source = self.module_fixture({
            "main.cx": "module main;import data;fn main():i32{var e=data::make();*data::selected(&mut e)+=2;return data::read(&e);}",
            "data.cx": "module data;pub enum E{data{n:i32},}pub fn make():E{return .data{n:40};}pub fn selected(e:&mut E):&mut i32{return match e{.data{n}=>move n,};}pub fn read(e:&E):i32{return match e{.data{n}=>*n,};}",
        })
        # The public API borrows private payloads internally; callers use its ordinary contract.
        for mode in ("debug", "release"):
            executable = source.parent / (mode + (".exe" if os.name == "nt" else ""))
            args = ["build", source, "-o", executable, "--format", "json", "--emit-llvm"]
            if mode == "release":
                args.append("--release")
            result = self.invoke(*args)
            self.assertEqual(result.returncode, 0, self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
            records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                       if json.loads(path.read_text())["output"] == str(executable)]
            self.assertTrue(records, "the lowering assertion must inspect a generated artifact")
            for path in records:
                ir = slot_ir(path.parent)
                self.assertNotIn("%match", ir, "borrowed matching must not allocate an enum copy")
        source.write_text("module main;import data;fn main(){let e=data::make();match &e{.data{n}=>{let value=*n;}}}")
        failure = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual(failure["diagnostics"][0]["code"], "E0111")

    def test_borrowed_enum_matching_nested_and_receiver_contracts(self):
        programs = [
            "enum Inner{n{value:i32},}enum Outer{wrapped{inner:Inner},}fn read(e:&Outer):i32{return match e{.wrapped{inner}=>match inner{.n{value}=>*value,},};}fn main():i32{let e=Outer.wrapped{inner:Inner.n{value:42}};return read(&e);}",
            "enum Inner{n{value:i32},}enum Outer{wrapped{inner:Inner},}fn edit(e:&mut Outer){match e{.wrapped{inner}=>{match inner{.n{value}=>{*value+=2;}}}}}fn main():i32{var e=Outer.wrapped{inner:Inner.n{value:40}};edit(&mut e);return match &e{.wrapped{inner}=>match inner{.n{value}=>*value,},};}",
            "enum E{data{n:i32},none,}struct Inventory{event:E;}fn Inventory.selected(self:&Inventory):&i32?{return match &self.event{.data{n}=>n,.none=>null,};}fn main():i32{let i=Inventory{event:E.data{n:42}};if let n=i.selected(){return *n;}return 0;}",
            "enum E{data{n:i32},}struct Inventory{event:E;}fn Inventory.selected(self:&mut Inventory):&mut i32{return match &mut self.event{.data{n}=>move n,};}fn main():i32{var i=Inventory{event:E.data{n:40}};*i.selected()+=2;return match &i.event{.data{n}=>*n,};}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module nested_borrowed_match; " + body, 42, mode=mode)
        self.accept("module borrowed_results;enum Error{bad,}enum E{data{r:Result<i32,Error>},}fn read(e:&E){match e{.data{r}=>{}}}fn main(){}")

    def test_result_borrow_values(self):
        programs = [
            "enum E{bad,}fn find(x:&i32):&i32 fails E{return ok(x);}fn main():i32{let x=42;return match find(&x){ok(n)=>*n,err(_)=>0,};}",
            "enum E{bad,}fn find(x:&mut i32):&mut i32 fails E{return ok(&mut *x);}fn main():i32{var x=40;let parent=&mut x;let result=find(parent);match move result{ok(n)=>{*n+=1;}err(_)=>{}}*parent+=1;return x;}",
            "enum E{bad,}fn find(x:&i32):Result<&i32?,E>{return ok(x);}fn main():i32{let x=42;return match find(&x){ok(value)=>match_value(value),err(_)=>0,};}fn match_value(value:&i32?):i32{if let n=value{return *n;}return 0;}",
            "enum E{bad,}fn find(x:&i32):Result<&i32,E>?{return ok(x);}fn main():i32{let x=42;if let result=find(&x){return match result{ok(n)=>*n,err(_)=>0,};}return 0;}",
            "enum E{bad,}fn find(x:&i32):Result<Result<&i32,E>,E>{return ok(ok(x));}fn main():i32{let x=42;return match find(&x){ok(inner)=>match inner{ok(n)=>*n,err(_)=>0,},err(_)=>0,};}",
            "enum E{bad,}fn get(r:Result<&i32,E>):&i32?{return match r{ok(n)=>n,err(_)=>null,};}fn main():i32{let x=42;let r:Result<&i32,E>=ok(&x);if let n=get(r){return *n;}return 0;}",
            "enum E{bad,}fn forward(r:Result<&mut i32,E>):Result<&mut i32,E>{return move r;}fn main():i32{var x=40;let r:Result<&mut i32,E>=ok(&mut x);match forward(move r){ok(n)=>{*n+=2;}err(_)=>{}}return x;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module result_borrow; " + body, 42, mode=mode)

    def test_result_borrow_try_and_errors(self):
        programs = [
            "enum E{bad,}fn find(x:&i32):&i32 fails E{return ok(x);}fn work(x:&i32):i32 fails E{let n=try find(x);return ok(*n);}fn main():i32{let x=42;return match work(&x){ok(n)=>n,err(_)=>0,};}",
            "enum E{bad,}fn find(x:&i32):&i32 fails E{return ok(x);}fn work(x:&i32):&i32 fails E{return ok(try find(x));}fn main():i32{let x=42;return match work(&x){ok(n)=>*n,err(_)=>0,};}",
            "fn fail(x:&i32):i32 fails &i32{return err(x);}fn work(x:&i32):i32 fails &i32{let n=try fail(x);return ok(n);}fn main():i32{let x=42;return match work(&x){ok(n)=>n,err(n)=>*n,};}",
            "fn fail(x:&mut i32):i32 fails &mut i32{return err(&mut *x);}fn work(x:&mut i32):i32 fails &mut i32{let n=try fail(x);return ok(n);}fn main():i32{var x=40;match work(&mut x){ok(n)=>{}err(n)=>{*n+=2;}}return x;}",
            "fn choose(x:&mut i32,ok_path:bool):Result<&mut i32,&i32>{if(ok_path){return ok(&mut *x);}return err(&*x);}fn main():i32{var x=40;match choose(&mut x,true){ok(n)=>{*n+=2;}err(n)=>{let old=*n;}}return x;}",
            "fn choose(x:&mut i32,ok_path:bool):Result<&mut i32,&i32>{if(ok_path){return ok(&mut *x);}return err(&*x);}fn main():i32{var x=42;return match choose(&mut x,false){ok(n)=>*n,err(n)=>*n,};}",
            "enum E{bad,}fn find(x:&i32):Result<Result<&i32,E>,E>{return ok(ok(x));}fn work(x:&i32):&i32 fails E{return ok(try try find(x));}fn main():i32{let x=42;return match work(&x){ok(n)=>*n,err(_)=>0,};}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module result_borrow_try; " + body, 42, mode=mode)

    def test_result_borrow_known_variants(self):
        programs = [
            "enum E{bad,}fn main():i32{let r:Result<&i32,E>=err(.bad);return match r{ok(n)=>*n,err(_)=>42,};}",
            "enum E{bad,}fn work():i32 fails E{let r:Result<&i32,E>=err(.bad);let n=try r;return ok(*n);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn work():i32 fails E{let pending:Result<i32,E>=ok(1);let r:Result<&i32,E>=err(.bad);discard pending;let n=try r;return ok(*n);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn work(x:&i32):i32 fails E{let pending:Result<i32,E>=ok(1);let r:Result<&i32,E>=ok(x);let n=try r;discard pending;return ok(*n);}fn main():i32{let x=42;return match work(&x){ok(n)=>n,err(_)=>0,};}",
            "enum E{bad,}fn optional(x:&i32?):&i32?{return x;}fn main():i32{let r=optional(null);if let n=r{return *n;}return 42;}",
            "enum E{bad,}fn get(x:&i32?):Result<&i32,E>{if let n=x{return ok(n);}return err(.bad);}fn main():i32{return match get(null){ok(n)=>*n,err(_)=>42,};}",
            "fn get(r:Result<&mut i32,&i32>):Result<&mut i32,i32>{return match move r{ok(n)=>ok(move n),err(n)=>err(*n),};}fn main():i32{let x=42;let r:Result<&mut i32,&i32>=err(&x);return match get(move r){ok(n)=>*n,err(n)=>n,};}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module result_borrow_known; " + body, 42, mode=mode)

    def test_result_borrow_origin_rejections(self):
        cases = [
            "enum E{bad,}fn f(x:&i32):&i32 fails E{let local=1;return ok(&local);}",
            "enum E{bad,}fn f(a:&i32,b:&i32):&i32 fails E from a{return ok(b);}",
            "fn other(x:&i32):i32 fails &i32{return err(x);}fn f(a:&i32,b:&i32):i32 fails &i32 from a{let n=try other(b);return ok(n);}",
            "fn other(x:&i32):i32 fails &i32{return err(x);}fn f(a:&i32):i32 fails &i32{let local=1;let n=try other(&local);return ok(n);}",
            "enum E{bad,}fn f(x:&i32):Result<i32,Result<&i32,E>>{let local=1;return err(ok(&local));}",
            "enum E{bad,}fn f(a:&i32,b:&i32):Result<&i32,E>{return ok(a);}",
            "enum E{bad,}fn f(x:&i32):Result<&mut i32,E>{return err(.bad);}",
            "enum E{bad,}struct View{value:Result<&i32,E>;}",
            "enum E{bad,}fn get(x:&i32):&i32 fails E{return ok(x);}fn main(){let outer=1;var r:Result<&i32,E>=ok(&outer);discard r;{let inner=2;r=get(&inner);}discard r;}",
        ]
        for body in cases:
            with self.subTest(body=body):
                complete = body if "fn main" in body else body + "fn main(){}"
                self.reject("module result_borrow_bad; " + complete, "E0204")
        self.reject("module result_borrow_effect;struct D{n:i32;}enum E{bad,}fn replace(r:Result<&mut D,E>){match move r{ok(d)=>{*d=D{n:1};}err(_)=>{}}}drop fn D(self:&mut D){replace(ok(&mut *self));}fn main(){}", "E0210")

    def test_result_borrow_conflicts(self):
        # A loan through a fails-returning call is a may-conflict (live on the ok path): E0202
        # since D109 (the old binary said E0902 "merged/conditional loans").
        cases = [
            ("enum E{bad,}fn main(){var x=1;let r:Result<&i32,E>=ok(&x);x=2;discard r;}", "E0202"),
            ("enum E{bad,}fn get(x:&i32):&i32 fails E{return ok(x);}fn main(){var x=1;let r=get(&x);x=2;discard r;}", "E0202"),
            ("enum E{bad,}fn main(){var x=1;let r:Result<&i32,E>=ok(&x);let alias=r;discard r;x=2;discard alias;}", "E0202"),
            ("enum E{bad,}fn main(){var x=1;let r:Result<&mut i32,E>=ok(&mut x);let copy=r;discard move copy;}", "E0205"),
            ("enum E{bad,}fn main(){var x=1;let r:Result<&mut i32,E>=ok(&mut x);let next=move r;discard move r;discard move next;}", "E0201"),
            ("enum E{bad,}fn get(x:&mut i32):&mut i32 fails E{return ok(&mut *x);}fn main(){var x=1;let parent=&mut x;let r=get(parent);*parent=2;discard move r;}", "E0202"),
            ("enum E{bad,}fn inspect(r:Result<&i32,E>){match r{ok(n)=>{let value=*n;}err(_)=>{}}}fn main(){var x=1;{let r:Result<&i32,E>=ok(&x);defer inspect(r);x=2;}}", "E0202"),
            ("enum E{bad,}fn main(){var x=1;let r:Result<&mut i32,E>=ok(&mut x);let other=&mut x;*other=2;discard move r;}", "E0202"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module result_borrow_conflicts; " + body, code,
                            "unsupported" if code == "E0902" else "error")

    def test_result_borrow_cleanup_and_effects(self):
        programs = [
            "struct Item{n:i32;}enum E{bad,}fn get(x:&Item):&Item fails E{return ok(x);}fn main():i32{let x=new Item{n:42};return match get(&x){ok(n)=>n.n,err(_)=>0,};}",
            "struct Item{n:i32;}enum E{bad,}fn get(x:&mut Item):&mut i32 fails E{return ok(&mut x.n);}fn main():i32{var x=new Item{n:40};match get(&mut x){ok(n)=>{*n+=2;}err(_)=>{}}return x.n;}",
            "struct Item{n:i32;}fn get(x:&Item):i32 fails &Item{return err(x);}fn main():i32{let x=new Item{n:42};return match get(&x){ok(n)=>n,err(n)=>n.n,};}",
            "struct Item{n:i32;}struct Problem{code:i32;}fn get(x:&Item):&Item fails own Problem{return err(new Problem{code:42});}fn main():i32{let x=new Item{n:1};return match get(&x){ok(n)=>n.n,err(e)=>e.code,};}",
            "struct Item{n:i32;}enum E{bad,}fn work():i32 fails E{let x=new Item{n:1};let r:Result<&i32,E>=err(.bad);let n=try r;return ok(*n);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "struct D{n:i32;}fn inspect(r:Result<&mut D,&D>){match move r{ok(d)=>{*d=D{n:1};}err(d)=>{let n=d.n;}}}drop fn D(self:&mut D){inspect(err(&*self));}fn main():i32{let d=D{n:42};return d.n;}",
            "struct Item{n:i32;}enum E{bad,}fn inspect(r:Result<&Item,E>){match r{ok(n)=>{let value=n.n;}err(_)=>{}}}fn main():i32{let x=new Item{n:42};{defer inspect(ok(&*x));}return x.n;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.resources(body, mode=mode)

    def test_v22_result_borrow_terminated_paths(self):
        programs = [
            "enum E{bad,}fn work():i32 fails E{for(var i=0;i<1;i=try err(.bad)){}return ok(0);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn work():i32 fails E{while(try err(.bad)){}return ok(0);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn work():i32 fails E{var x=1;let r=&x;x=try err(.bad);return ok(*r);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn both(a:&mut i32,b:i32){}fn work():i32 fails E{var x=1;both(&mut x,try err(.bad));return ok(0);}fn main():i32{return match work(){ok(n)=>n,err(_)=>42,};}",
            "enum E{bad,}fn work(flag:bool):bool fails E{return ok(flag && try err(.bad));}fn main():i32{let first=match work(false){ok(value)=>!value,err(_)=>false,};let second=match work(true){ok(_)=>false,err(_)=>true,};if(first&&second){return 42;}return 0;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module terminated_result_paths; " + body, 42, mode=mode)
        self.reject("module pending_error;enum E{bad,}fn work():i32 fails E{let pending:Result<i32,E>=ok(1);let r:Result<&i32,E>=err(.bad);let n=try r;discard pending;return ok(*n);}fn main(){}", "E0301")

    def test_result_borrow_modules_and_contracts(self):
        source = self.module_fixture({
            "main.cx": "module main;import api;fn main():i32{let a=40;var b=1;let r=api::choose(&a,&b);b=2;return match r{ok(n)=>*n+b,err(_)=>0,};}",
            "api.cx": "module api;pub enum Error{bad,}pub fn choose(a:&i32,b:&i32):&i32 fails Error from a{return ok(a);}",
        })
        output = source.parent / ("borrowed-result.exe" if os.name == "nt" else "borrowed-result")
        def build():
            result = self.invoke("build", source, "-o", output, "--format", "json")
            self.assertEqual(result.returncode, 0, self.envelope(result))
            self.assertEqual(subprocess.run([str(output)]).returncode, 42)
            for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json"):
                data = json.loads(path.read_text())
                if data["output"] == str(output):
                    return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"] == "api")
            self.fail("missing result contract interface")
        original = build()
        dependency = source.parent / "api.cx"
        dependency.write_text("module api;pub enum Error{bad,}pub fn choose(renamed:&i32,b:&i32):&i32 fails Error from renamed{return ok(renamed);}")
        self.assertEqual(build(), original)
        source.write_text("module main;import api;fn main():i32{let a=1;let b=42;return match api::choose(&a,&b){ok(n)=>*n,err(_)=>0,};}")
        dependency.write_text("module api;pub enum Error{bad,}pub fn choose(a:&i32,b:&i32):&i32 fails Error from b{return ok(b);}")
        self.assertNotEqual(build(), original)
        dependency.write_text("module api;fn fail(x:&i32):i32 fails &i32{return err(x);}pub fn choose(a:&i32,b:&i32):i32 fails &i32 from a{let n=try fail(b);return ok(n);}")
        source.write_text("module main;import api;fn main():i32{let a=1;let b=42;return match api::choose(&a,&b){ok(n)=>n,err(n)=>*n,};}")
        failure = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual(failure["diagnostics"][0]["code"], "E0204")
        self.assertEqual(Path(failure["diagnostics"][0]["primary_span"]["file"]), dependency)
        capabilities = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertIn("borrowed_result_payloads", capabilities["features"])
        self.assertNotIn("borrowed_result_payloads", capabilities["unsupported"])
        self.assertIn("&Result", capabilities["unsupported_details"]["borrowed_result_handling"])

    def test_result_values_and_try(self):
        programs=[
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn main():i32{return match read(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read():i32 fails E{return err(.bad);} fn main():i32{return match read(){ok(n)=>0,err(e)=>42,};}",
            "enum E{bad,} fn read():i32 fails E{return ok(40);} fn next():i32 fails E{let n=try read();return ok(n+2);} fn main():i32{return match next(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read():i32 fails E{return err(.bad);} fn next():i32 fails E{let n=try read();return ok(n);} fn main():i32{return match next(){ok(n)=>0,err(e)=>42,};}",
            "enum E{bad,} fn read() fails E{return ok();} fn next():i32 fails E{try read();return ok(42);} fn main():i32{return match next(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read() fails E{return err(.bad);} fn next():i32 fails E{try read();return ok(0);} fn main():i32{return match next(){ok(n)=>0,err(e)=>42,};}",
            "fn read():bool fails i32{return err(42);} fn main():i32{return match read(){ok(n)=>0,err(e)=>e,};}",
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn next():Result<i32,E>{return read();} fn main():i32{let r:Result<i32,E>=next();return match r{ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read():i32? fails E{return ok(null);} fn next():i32 fails E{let n=try read();return ok(n??42);} fn main():i32{return match next(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read():i32? fails E{return ok(42);} fn next():i32 fails E{if let n=try read(){return ok(n);}return ok(0);} fn main():i32{return match next(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn main():i32{let r:Result<i32,E>=ok(42);let n=match r{ok(n)=>n,err(_)=>0,};return n;}",
            "enum E{bad,} fn read(n:&mut i32):i32 fails E{*n+=1;return ok(41);} fn work():i32 fails E{var calls=0;let value=try read(&mut calls);return ok(value+calls);} fn main():i32{return match work(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} enum Other{bad,} fn read():i32 fails E{return err(.bad);} fn map(e:E):Other{return match e{.bad=>.bad,};} fn work():i32 fails Other{match read(){ok(n)=>{return ok(n);}err(e)=>{return err(map(e));}}} fn main():i32{return match work(){ok(n)=>0,err(e)=>42,};}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module result_values; "+body,42,mode=mode)

    def test_result_owned_payloads(self):
        programs=[
            ("struct Item{n:i32;} enum E{bad,} fn make():own Item fails E{return ok(new Item{n:42});} fn main():i32{return match make(){ok(item)=>item.n,err(e)=>0,};}",[1],[]),
            ("struct Item{n:i32;} enum E{bad,} fn make():own Item fails E{return ok(new Item{n:42});} fn forward():own Item fails E{let x=try make();return ok(move x);} fn main():i32{return match forward(){ok(item)=>item.n,err(e)=>0,};}",[1],[]),
            ("struct Error{n:i32;} fn fail():i32 fails own Error{return err(new Error{n:42});} fn main():i32{return match fail(){ok(n)=>0,err(e)=>e.n,};}",[1],[]),
            ("struct Item{} struct Error{n:i32;} fn fail():i32 fails own Error{return err(new Error{n:42});} fn forward():i32 fails own Error{let item=new Item{};let n=try fail();return ok(n);} fn main():i32{return match forward(){ok(n)=>0,err(e)=>e.n,};}",[1,2],[]),
            ("struct Item{} enum E{bad,} fn make():own Item fails E{return ok(new Item{});} fn main():i32{discard make();return 42;}",[1],[]),
            ("struct Item{n:i32;} enum E{bad,} fn make():own Item fails E{return ok(new Item{n:42});} fn main():i32{let r=make();let x=match move r{ok(item)=>move item,err(e)=>new Item{n:0},};return x.n;}",[1],[]),
            ("struct Item{n:i32;} enum E{bad,} fn make():own Item fails E{return ok(new Item{n:42});} fn handle(r:Result<own Item,E>):i32{return match move r{ok(item)=>item.n,err(e)=>0,};} fn main():i32{let r=make();return handle(move r);}",[1],[]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in programs:
                with self.subTest(body=body,mode=mode):self.resources(body,frees=frees,drops=drops,mode=mode)

    def test_try_partial_initialization_cleanup(self):
        prefix="enum E{bad,} struct Item{} struct Marker{} fn fail():i32 fails E{return err(.bad);} "
        programs=[
            ("struct Outer{first:own Item;second:own Item;n:i32;} drop fn Outer(self:&mut Outer){new Marker{};} fn work():Outer fails E{let prior=new Item{};let value:Outer={second:new Item{},first:new Item{},n:try fail()};return ok(move value);} fn main():i32{return match work(){ok(value)=>0,err(e)=>42,};}",[3,2,1],[]),
            ("fn consume(item:own Item,n:i32){new Marker{};} fn work() fails E{consume(new Item{},try fail());return ok();} fn main():i32{return match work(){ok()=>0,err(e)=>42,};}",[1],[]),
            ("fn consume(item:own Item,n:i32){new Marker{};} fn work() fails E{defer consume(new Item{},try fail());return ok();} fn main():i32{return match work(){ok()=>0,err(e)=>42,};}",[1],[]),
            ("fn marker(){new Marker{};} fn work() fails E{let first=new Item{};defer marker();let second=new Item{};let n=try fail();return ok();} fn main():i32{return match work(){ok()=>0,err(e)=>42,};}",[2,3,1],[]),
            ("fn marker(){new Marker{};} fn read(i:i32):i32 fails E{if(i==0){return ok(i);}return err(.bad);} fn work() fails E{for(var i=0;i<3;i+=1){let item=new Item{};defer marker();let n=try read(i);}return ok();} fn main():i32{return match work(){ok()=>0,err(e)=>42,};}",[2,1,4,3],[]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in programs:
                with self.subTest(body=body,mode=mode):self.resources(prefix+body,frees=frees,drops=drops,mode=mode)

    def test_try_lazy_paths(self):
        programs=[
            "enum E{bad,} fn fail():i32 fails E{return err(.bad);} fn work():i32 fails E{let v:i32?=42;return ok(v??try fail());} fn main():i32{return match work(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn fail():bool fails E{return err(.bad);} fn work():i32 fails E{if(false && try fail()){return ok(0);}return ok(42);} fn main():i32{return match work(){ok(n)=>n,err(e)=>0,};}",
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn work():i32 fails E{let n=try read();return ok(n);} fn main():i32{return match work(){ok(n)=>n,err(e)=>0,};}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module result_lazy; "+body,42,mode=mode)

    def test_result_obligation_transfers(self):
        programs=[
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn use(r:Result<i32,E>):i32{return match r{ok(n)=>n,err(e)=>0,};} fn main():i32{let r=read();let copy=r;return use(copy);}",
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn use(r:Result<i32,E>){discard r;} fn main():i32{let r=read();defer use(r);return 42;}",
            "enum E{bad,} fn read():i32 fails E{return ok(42);} fn use(flag:bool){let r=read();if(flag){discard r;}else{discard r;}} fn main():i32{use(true);use(false);return 42;}",
            "enum E{bad,} fn read():i32 fails E{return ok(1);} fn main():i32{var r=read();discard r;r=read();discard r;return 42;}",
            "enum E{bad,} fn read():i32 fails E{return ok(1);} fn main():i32{for(var i=0;i<2;i+=1){let r=read();discard r;}return 42;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module result_transfers; "+body,42,mode=mode)

    def test_result_obligation_rejections(self):
        prefix="module result_obligations; enum E{bad,} fn read():i32 fails E{return ok(1);} "
        cases=[
            "fn main(){read();}",
            "fn main(){let r=read();}",
            "fn ignore(r:Result<i32,E>){} fn main(){}",
            "fn main(){var r=read();r=read();discard r;}",
            "fn run(flag:bool){let r=read();if(flag){discard r;}} fn main(){}",
            "fn main(){let r=read();let copy=r;}",
            "fn main(){let r=read();return;}",
            "fn work():i32 fails E{let r=read();let n=try read();discard r;return ok(n);} fn main(){}",
            "fn main(){for(var i=0;i<2;i+=1){let r=read();}}",
            "fn take(r:Result<i32,E>,n:i32){discard r;} fn work() fails E{take(read(),try read());return ok();} fn main(){}",
            "fn take(r:Result<i32,E>,n:i32){discard r;} fn work() fails E{defer take(read(),try read());return ok();} fn main(){}",
        ]
        for body in cases:
            with self.subTest(body=body):self.reject(prefix+body,"E0301")

    def test_result_type_and_escape_rejections(self):
        cases=[
            ("enum E{bad,} fn read():i32 fails E{return ok(1);} fn main(){let n=try read();}","E0302","error"),
            ("enum E{bad,} enum Other{bad,} fn read():i32 fails E{return ok(1);} fn next():i32 fails Other{let n=try read();return ok(n);} fn main(){}","E0302","error"),
            ("enum E{bad,} fn main(){let r=ok(42);}","E0102","error"),
            ("enum E{bad,} fn f():i32 fails E{return ok();} fn main(){}","E0102","error"),
            ("enum E{bad,} fn f() fails E{return ok(1);} fn main(){}","E0102","error"),
            ("enum E{bad,} fn f():i32 fails E{} fn main(){}","E0108","error"),
            ("enum E{bad,} fn f():i32 fails E{return ok(1);} fn main(){defer f();}","E0303","error"),
            ("enum E{bad,} fn f():Result<&i32,E>{} fn main(){}","E0204","error"),
            ("fn f():Result<i32,void>{} fn main(){}","E0102","error"),
            ("enum E{bad,} fn main(){let r:Result<i32,E>=.ok{payload:1};discard r;}","E0102","error"),
        ]
        for body,code,status in cases:
            with self.subTest(body=body):self.reject("module result_types; "+body,code,status)

    def test_v10_move_dependencies_across_match_and_try(self):
        self.reject("module move_match; struct Item{} enum E{value{item:own Item},} fn main(){var e=E.value{item:new Item{}};e=match move e{.value{item}=>E.value{item:move item},};}","E0205")
        self.reject("module move_try; struct Item{} enum E{bad,} fn take(x:own Item):own Item fails E{return ok(move x);} fn work() fails E{var x=new Item{};x=try take(move x);return ok();} fn main(){}","E0205")
        self.reject("module move_member; struct Item{} struct Wrapper{n:i32;} fn take(x:own Item):Wrapper{return {n:42};} fn make(n:i32):own Item{return new Item{};} fn main(){var x=new Item{};x=make(take(move x).n);}","E0205")
        self.reject("module move_result_member; struct Item{} enum E{bad,} struct Wrapper{r:Result<i32,E>;} fn take(x:own Item):Wrapper{return {r:ok(42)};} fn make(r:Result<i32,E>):own Item{discard r;return new Item{};} fn main(){var x=new Item{};x=make(take(move x).r);}","E0205")

    def test_result_modules_and_interface(self):
        source=self.module_fixture({
            "main.cx":'module app; import data as d; fn forward():i32 fails d::Error{let n=try d::read();return ok(n);} fn main():i32{return match forward(){ok(n)=>n,err(e)=>0,};}',
            "data.cx":"module data; pub enum Error{bad,} pub fn read():i32 fails Error{return ok(42);}",
        })
        executable=source.parent/("result.exe" if os.name=="nt" else "result")
        def build():
            result=self.invoke("build",source,"-o",executable,"--format","json")
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
            for path in (WORK/".crux/compiler/cache").glob("*/metadata.json"):
                data=json.loads(path.read_text())
                if data["output"]==str(executable):
                    return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"]=="data")
            self.fail("missing result interface")
        original=build()
        dependency=source.parent/"data.cx"
        dependency.write_text(dependency.read_text().replace("ok(42)","ok(6*7)"))
        self.assertEqual(build(),original)
        dependency.write_text(dependency.read_text().replace("i32 fails","u32 fails"))
        source.write_text(source.read_text().replace('let n=try d::read();return ok(n);','let n=try d::read();return ok(n as i32);'))
        self.assertNotEqual(build(),original)

    def test_nested_result_values(self):
        programs=[
            "fn make():Result<i32,E> fails E{return ok(ok(42));} fn main():i32{return match make(){ok(r)=>match r{ok(n)=>n,err(_)=>0,},err(_)=>0,};}",
            "fn make():Result<i32,E> fails E{return ok(err(.bad));} fn main():i32{return match make(){ok(r)=>match r{ok(_)=>0,err(_)=>42,},err(_)=>0,};}",
            "fn make():Result<i32,E> fails E{return err(.bad);} fn main():i32{return match make(){ok(r)=>match r{ok(_)=>0,err(_)=>0,},err(_)=>42,};}",
            "fn make():Result<i32,E> fails E{return ok(ok(42));} fn flat():i32 fails E{let n=try try make();return ok(n);} fn main():i32{return match flat(){ok(n)=>n,err(_)=>0,};}",
            "fn make():Result<i32,E> fails E{return ok(err(.bad));} fn flat():i32 fails E{let n=try try make();return ok(n);} fn main():i32{return match flat(){ok(_)=>0,err(_)=>42,};}",
            "fn make():Result<i32,E> fails E{return err(.bad);} fn flat():i32 fails E{let n=try try make();return ok(n);} fn main():i32{return match flat(){ok(_)=>0,err(_)=>42,};}",
            "fn make():i32 fails Result<i32,E>{return err(ok(42));} fn main():i32{return match make(){ok(_)=>0,err(r)=>match r{ok(n)=>n,err(_)=>0,},};}",
            "fn make():i32 fails Result<i32,E>{return err(ok(42));} fn next():bool fails Result<i32,E>{let n=try make();return ok(false);} fn main():i32{return match next(){ok(_)=>0,err(r)=>match r{ok(n)=>n,err(_)=>0,},};}",
            "fn make():Result<void,E> fails E{return ok(ok());} fn main():i32{return match make(){ok(r)=>match r{ok()=>42,err(_)=>0,},err(_)=>0,};}",
            "fn make():Result<i32,E> fails E{return ok(ok(42));} fn flat():i32 fails E{let r=try make();return r;} fn main():i32{return match flat(){ok(n)=>n,err(_)=>0,};}",
            "fn make():Result<i32,E> fails E{return err(.bad);} fn main():i32{match make(){ok(r)=>{discard r;return 0;}_=>{return 42;}}}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module nested_results; enum E{bad,} "+body,42,mode=mode)

    def test_optional_result_values(self):
        programs=[
            "fn make(flag:bool):Result<i32,E>?{if(flag){return ok(42);}return null;} fn main():i32{if let r=make(true){return match r{ok(n)=>n,err(_)=>0,};}return 0;}",
            "fn make():Result<i32,E>?{return null;} fn main():i32{if let r=make(){discard r;return 0;}return 42;}",
            "fn main():i32{let r:Result<i32,E>?=null;return 42;}",
            "fn main():i32{let inner:Result<i32,E>?=null;let outer:(Result<i32,E>?)?=inner;return 42;}",
            "fn make():Result<i32,E>?{return null;} fn main():i32{let r=make()??ok(42);return match r{ok(n)=>n,err(_)=>0,};}",
            "fn maybe():Result<i32,E>?{return null;} fn fallback():Result<i32,E> fails E{return ok(ok(42));} fn work():i32 fails E{let r=maybe()??try fallback();let n=try r;return ok(n);} fn main():i32{return match work(){ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{var r:Result<i32,E>?=ok(1);discard r;r=null;return 42;}",
            "fn use(r:Result<i32,E>?){if let inner=r{discard inner;}} fn main():i32{let r:Result<i32,E>?=ok(1);defer use(r);return 42;}",
            "fn make():Result<i32,E>? fails E{return ok(null);} fn use(r:Result<i32,E>?):i32{if let inner=r{discard inner;return 0;}return 42;} fn main():i32{return match make(){ok(r)=>use(r),err(_)=>0,};}",
            "fn make(flag:bool):Result<i32,E>?{if(flag){return ok(1);}return null;} fn main():i32{let r=make(false);if let inner=r{discard inner;}return 42;}",
            "fn fallback():Result<i32,E> fails E{return ok(ok(42));} fn maybe():Result<i32,E>?{return null;} fn work():i32 fails E{let r=maybe()??try fallback();return ok(try r);} fn main():i32{return match work(){ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{var r:Result<i32,E>?=ok(1);discard r;r=null;return 42;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native("module optional_results; enum E{bad,} "+body,42,mode=mode)

    def test_nested_result_owned_cleanup(self):
        programs=[
            ("fn make():Result<own Item,E> fails E{return ok(ok(new Item{n:42}));} fn use(r:Result<own Item,E>):i32{return match move r{ok(x)=>x.n,err(_)=>0,};} fn main():i32{return match make(){ok(r)=>use(move r),err(_)=>0,};}",[1]),
            ("fn make():Result<own Item,E> fails E{return ok(ok(new Item{n:42}));} fn main():i32{discard make();return 42;}",[1]),
            ("fn make():i32 fails Result<own Item,E>{return err(ok(new Item{n:42}));} fn main():i32{return match make(){ok(_)=>0,err(r)=>match move r{ok(x)=>x.n,err(_)=>0,},};}",[1]),
            ("fn make():Result<own Item,E>?{return ok(new Item{n:42});} fn main():i32{if let r=make(){return match move r{ok(x)=>x.n,err(_)=>0,};}return 0;}",[1]),
            ("fn make():Result<own Item,E> fails E{return ok(ok(new Item{n:42}));} fn flat():own Item fails E{let x=try try make();return ok(move x);} fn main():i32{return match flat(){ok(x)=>x.n,err(_)=>0,};}",[1]),
            ("fn main():i32{let r:Result<own Item,E>?=null;return 42;}",[]),
            ("fn main():i32{let inner:Result<own Item,E>?=null;let outer:(Result<own Item,E>?)?=move inner;return 42;}",[]),
        ]
        for mode in ("debug","release"):
            for body,frees in programs:
                with self.subTest(body=body,mode=mode):self.resources("enum E{bad,} struct Item{n:i32;} "+body,frees=frees,drops=[],mode=mode)

    def test_nested_result_obligation_rejections(self):
        prefix="module nested_bad; enum E{bad,} fn make():Result<i32,E> fails E{return ok(ok(42));} "
        cases=[
            "fn main(){match make(){ok(_)=>0,err(_)=>0,};}",
            "fn main(){match make(){_=>0,};}",
            "fn main(){match make(){ok(r)=>0,err(_)=>0,};}",
            "fn work() fails E{try make();return ok();} fn main(){}",
            "fn main(){let r:Result<i32,E>?=ok(1);}",
            "fn main(){let r:Result<i32,E>?=ok(1);if let inner=r{}}",
            "fn take(r:Result<i32,E>?):i32{return 0;} fn main(){}",
            "fn read():i32 fails E{return err(.bad);} fn take(r:Result<i32,E>?,n:i32){discard r;} fn work() fails E{take(ok(1),try read());return ok();} fn main(){}",
        ]
        for body in cases:
            with self.subTest(body=body):self.reject(prefix+body,"E0301")
        self.reject(prefix+"fn optional():Result<i32,E>?{return null;} fn main(){defer optional();}","E0303")
        # Result nesting is bounded by the stack-derived type depth, not a fixed 64: 300 levels
        # pass; the same source on the smallest (8 MiB) frontend stack gets E0002, not a crash.
        nested="i32"
        for _ in range(300):nested="Result<"+nested+",E>"
        deep="module result_depth; enum E{bad,} fn f(r:"+nested+"){discard r;} fn main(){}"
        self.accept(deep)
        self.reject(deep,"E0002",env={"CRUX_INTERNAL_STACK_SIZE":str(8<<20)})
        self.reject("module result_borrow; enum E{bad,} fn f():Result<i32,Result<&i32,E>>{} fn main(){}","E0204")

    def test_nested_result_partial_arguments(self):
        body="module absent_argument; enum E{bad,} fn read():i32 fails E{return err(.bad);} fn take(r:Result<i32,E>?,n:i32){discard r;} fn work() fails E{take(null,try read());return ok();} fn main():i32{return match work(){ok()=>0,err(_)=>42,};}"
        for mode in ("debug","release"):
            with self.subTest(mode=mode):self.native(body,42,mode=mode)

    def test_result_aggregate_fields(self):
        prefix="module aggregate_results; enum E{bad,} struct Pair{a:Result<i32,E>;b:Result<i32,E>;} fn read(n:i32):i32 fails E{return ok(n);} fn use(r:Result<i32,E>):i32{return match r{ok(n)=>n,err(_)=>0,};} "
        programs=[
            "fn main():i32{let p=Pair{a:read(20),b:read(22)};return use(p.a)+use(p.b);}",
            "fn main():i32{let p=Pair{b:read(22),a:read(20)};let a=p.a;let b=p.b;return use(a)+use(b);}",
            "struct Outer{pair:Pair;} fn main():i32{let p=Outer{pair:Pair{a:read(20),b:read(22)}};return use(p.pair.a)+use(p.pair.b);}",
            "fn make():Pair{return {a:read(20),b:read(22)};} fn take(p:Pair):i32{return use(p.a)+use(p.b);} fn main():i32{let p=make();let q=p;return take(q);}",
            "fn main():i32{var p=Pair{a:read(1),b:read(22)};discard p.a;p.a=read(20);return use(p.a)+use(p.b);}",
            "fn main():i32{var p=Pair{a:read(1),b:read(2)};discard p;p=Pair{a:read(20),b:read(22)};return use(p.a)+use(p.b);}",
            "struct Single{r:Result<i32,E>;} fn make():Single{return {r:read(42)};} fn main():i32{return use(make().r);}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native(prefix+body,42,mode=mode)

    def test_v14_result_aggregate_flow_obligations(self):
        prefix="module aggregate_bad; enum E{bad,} struct Pair{a:Result<i32,E>;b:Result<i32,E>;} fn read(n:i32):i32 fails E{return ok(n);} fn use(r:Result<i32,E>):i32{return match r{ok(n)=>n,err(_)=>0,};} "
        cases=[
            "fn main(){let p=Pair{a:read(1),b:read(2)};}",
            "fn main(){let p=Pair{a:read(1),b:read(2)};discard p.a;}",
            "fn main(){let p=Pair{a:read(1),b:read(2)};let a=use(p.a);}",
            "fn main(){var p=Pair{a:read(1),b:read(2)};p.a=read(3);discard p;}",
            "fn main(){var p=Pair{a:read(1),b:read(2)};p=Pair{a:read(3),b:read(4)};discard p;}",
            "fn main(){let p=Pair{a:read(1),b:read(2)};if(true){discard p.a;}else{discard p.b;}}",
            "fn f(flag:bool){let p=Pair{a:read(1),b:read(2)};discard p.a;if(flag){return;}discard p.b;} fn main(){}",
            "fn main(){for(var i=0;i<2;i+=1){let p=Pair{a:read(1),b:read(2)};discard p.a;continue;}}",
            "fn main(){while(true){let p=Pair{a:read(1),b:read(2)};discard p.a;break;}}",
            "fn make():Pair{return {a:read(1),b:read(2)};} fn main(){discard make().a;}",
            "struct WithScalar{r:Result<i32,E>;n:i32;} fn make():WithScalar{return {r:read(1),n:42};} fn main():i32{return make().n;}",
            "fn work():i32 fails E{let p=Pair{a:read(20),b:read(22)};let a=try p.a;discard p.b;return ok(a);} fn main(){}",
            "fn take(p:Pair):i32{return use(p.a);} fn main(){}",
            "fn take(p:Pair,n:i32){discard p;} fn work() fails E{take(Pair{a:read(1),b:read(2)},try read(3));return ok();} fn main(){}",
        ]
        for body in cases:
            with self.subTest(body=body):self.reject(prefix+body,"E0301")
        accepted="fn take(p:Pair):i32{let a=use(p.a);let b=use(p.b);return a+b;} fn main():i32{let p=Pair{a:read(20),b:read(22)};return take(p);}"
        for mode in ("debug","release"):self.native(prefix+accepted,42,mode=mode)

    def test_result_aggregate_optional_enum(self):
        prefix="module aggregate_tags; enum E{bad,} struct Holder{r:Result<i32,E>?;} enum Message{empty,data{box:Holder,other:Result<i32,E>?},} fn use(r:Result<i32,E>):i32{return match r{ok(n)=>n,err(_)=>0,};} "
        programs=[
            "fn main():i32{let b=Holder{r:null};return 42;}",
            "fn main():i32{let b=Holder{r:ok(42)};return use(b.r??err(.bad));}",
            "fn main():i32{let b=Holder{r:ok(42)};if let r=b.r{return use(r);}return 0;}",
            "fn main():i32{let b:Holder?=Holder{r:ok(42)};if let value=b{if let r=value.r{return use(r);}}return 0;}",
            "fn main():i32{let m=Message.empty;match m{.empty=>{return 42;}.data{box,other}=>{discard box;discard other;return 0;}}}",
            "fn main():i32{let m=Message.data{box:Holder{r:null},other:null};match m{.empty=>{return 0;}.data{box,other}=>{return 42;}}}",
            "fn main():i32{let m=Message.data{box:Holder{r:ok(20)},other:ok(22)};match m{.empty=>{return 0;}.data{box,other}=>{return use(box.r??err(.bad))+use(other??err(.bad));}}}",
            "fn main():i32{var b=Holder{r:null};b.r=ok(42);if let r=b.r{return use(r);}return 0;}",
            "fn main():i32{var b=Holder{r:ok(1)};discard b.r;b.r=null;return 42;}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native(prefix+body,42,mode=mode)
        for body in (
            "fn main(){let m=Message.data{box:Holder{r:ok(1)},other:null};match m{.empty=>0,.data{box,other}=>0,};}",
            "fn main(){let m=Message.data{box:Holder{r:ok(1)},other:null};match m{.empty=>0,.data{box:_,other}=>0,};}",
            "fn main(){let m=Message.empty;match m{_=>0,};}",
        ):self.reject(prefix+body,"E0301")

    def test_v14_omitted_result_payloads(self):
        prefix="module omitted_results; enum E{bad,} struct Holder{r:Result<i32,E>;} enum Message{data{box:Holder,n:i32},} "
        for pattern in (".data", ".data{}", ".data{n}"):
            body="fn main():i32{let m=Message.data{box:Holder{r:ok(1)},n:42};return match m{"+pattern+"=>42,};}"
            with self.subTest(pattern=pattern):self.reject(prefix+body,"E0301")

    def test_result_aggregate_wrapper_facts(self):
        prefix="module wrapper_facts; enum E{bad,} struct Holder{r:Result<i32,E>?;} "
        programs=[
            "fn main():i32{let r:Result<Holder,E>=ok(Holder{r:null});match r{ok(b)=>{return 42;}err(_)=>{return 0;}}}",
            "fn main():i32{let r:Result<i32,Holder>=err(Holder{r:null});match r{ok(_)=>{return 0;}err(b)=>{return 42;}}}",
            "fn main():i32{let r:Result<Result<i32,E>?,E>=ok(null);match r{ok(inner)=>{return 42;}err(_)=>{return 0;}}}",
            "fn work() fails E{let r:Result<Holder,E>=ok(Holder{r:null});let b=try r;return ok();} fn main():i32{return match work(){ok()=>42,err(_)=>0,};}",
            "enum Message{empty,data{r:Result<i32,E>},} fn main():i32{let r:Result<Message,E>=ok(Message.empty);match r{ok(m)=>{return 42;}err(_)=>{return 0;}}}",
            "fn work():i32 fails E{let outer:Result<Result<i32,E>,E>=err(.bad);return match outer{ok(inner)=>ok(try inner),err(_)=>ok(42),};} fn main():i32{return match work(){ok(n)=>n,err(_)=>0,};}",
        ]
        for mode in ("debug","release"):
            for body in programs:
                with self.subTest(body=body,mode=mode):self.native(prefix+body,42,mode=mode)
        self.reject(prefix+"fn main(){let r:Result<Holder,E>=ok(Holder{r:ok(1)});match r{ok(b)=>{}err(_)=>{}}}","E0301")
        self.reject(prefix+"fn make():Holder fails E{return ok(Holder{r:null});} fn main(){match make(){ok(b)=>{}err(_)=>{}}}","E0301")

    RESULTS = "enum E{bad,} struct B{r:Result<i32,E>;} struct Item{v:i32;} "

    def test_results_through_owners(self):
        # R4a.7 (D148): the obligation follows the owner path; a match or a deref-move discharges it.
        programs = [
            "fn main():i32{let p=new B{r:ok(42)};return match p.r{ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{let p=new B{r:ok(42)};discard move p;return 42;}",
            "fn take(b:own B):i32{return match b.r{ok(n)=>n,err(_)=>0,};} fn main():i32{return take(new B{r:ok(42)});}",
            "fn main():i32{let p=new B{r:ok(42)};let q=move p;return match q.r{ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{let p=new B{r:ok(42)};let b=move *p;return match b.r{ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{var p=new B{r:ok(1)};let a=match p.r{ok(n)=>n,err(_)=>0,};p.r=ok(42);"
            "return match p.r{ok(n)=>n,err(_)=>0,};}",
            "struct Node{next:own Node?;r:Result<i32,E>;} fn f(n:own Node):i32{let v=match n.r{ok(v)=>v,err(_)=>0,};"
            "discard move n;return v;} fn main():i32{return f(new Node{next:new Node{next:null,r:ok(1)},r:ok(42)});}",
            "struct W{r:Result<own Item,E>;} fn main():i32{let p=new W{r:ok(new Item{v:42})};"
            "return match &p.r{ok(i)=>(*i).v,err(_)=>0,};}",
            "drop fn B(self:&mut B){} fn main():i32{let b=new B{r:ok(42)};return match b.r{ok(n)=>n,err(_)=>0,};}",
        ]
        for mode in ("debug", "release"):
            for body in programs:
                with self.subTest(body=body, mode=mode):
                    self.resources(self.RESULTS + body, mode=mode)
        for body in (
            "fn take(p:own Result<i32,E>):i32{return match *p{ok(n)=>n,err(_)=>0,};} fn main(){}",
            "struct Outer{box:B;} fn inspect(value:own Outer){discard move value;} fn main(){}",
            "struct Node{next:own Node?;r:Result<i32,E>;} fn main(){}",
        ):
            with self.subTest(body=body):
                self.accept("module owner_results; " + self.RESULTS + body)

    def test_results_through_references(self):
        # R4a.7 (D148): a reference carries no obligation; a match through a single-target local
        # reference discharges the owner's top position, nested results stay with the owner.
        programs = [
            "fn main():i32{let r:Result<i32,E>=ok(42);return match &r{ok(n)=>*n,err(_)=>0,};}",
            "fn main():i32{let r:Result<i32,E>=ok(42);let q=&r;return match q{ok(n)=>*n,err(_)=>0,};}",
            "fn main():i32{let r:Result<i32,E>=ok(42);let n=match *(&r){ok(n)=>n,err(_)=>0,};return n;}",
            "fn check(p:&Result<i32,E>):i32{return match p{ok(n)=>*n,err(_)=>0,};} "
            "fn main():i32{let r:Result<i32,E>=ok(42);let n=check(&r);discard r;return n;}",
            "fn fill(out:&mut Result<i32,E>){*out=ok(42);} fn main():i32{var r:Result<i32,E>=err(.bad);"
            "let a=match r{ok(n)=>n,err(_)=>0,};fill(&mut r);return match r{ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{var r:Result<i32,E>=ok(40);match &mut r{ok(n)=>{*n=*n+2;}err(_)=>{}} "
            "return match r{ok(n)=>n,err(_)=>0,};}",
            "fn main():i32{let r:Result<Result<i32,E>,E>=ok(ok(42));"
            "return match &r{ok(inner)=>match inner{ok(n)=>*n,err(_)=>0,},err(_)=>0,};}",
            "enum Ev{a{r:Result<i32,E>},b,} fn main():i32{let e=Ev.a{r:ok(42)};"
            "let n=match &e{.a{r}=>match r{ok(n)=>*n,err(_)=>0,},.b=>0,};discard e;return n;}",
            "fn main():i32{let r:Result<i32,E>=ok(42);let q=&r;let s=*q;return match s{ok(n)=>n,err(_)=>0,};}",
            "fn B.peek(self:&B):i32{return match self.r{ok(n)=>n,err(_)=>0,};} "
            "fn main():i32{let b=B{r:ok(42)};let n=b.peek();discard b;return n;}",
        ]
        for mode in ("debug", "release"):
            for body in programs:
                with self.subTest(body=body, mode=mode):
                    self.native("module reference_results; " + self.RESULTS + body, 42, mode=mode)
        for body in (
            "struct Outer{box:B;} fn inspect(value:&Outer){} fn main(){}",
            "struct Outer{box:B;} fn inspect(value:&mut Outer){} fn main(){}",
            "fn f(r:&Result<i32,E>){} fn main(){}",
            "fn main(){let r:Result<i32,E>=ok(42);let o:(&Result<i32,E>)?=&r;discard r;}",
        ):
            with self.subTest(body=body):
                self.accept("module reference_results; " + self.RESULTS + body)

    def test_result_indirection_rejections(self):
        cases = [
            # The owner keeps the obligation (E0301 on exit / on overwrite).
            ("fn main():i32{let p=new B{r:ok(42)};return 0;}", "E0301"),
            ("fn take(b:own B):i32{return 1;} fn main():i32{return take(new B{r:ok(42)});}", "E0301"),
            ("fn main():i32{let p=new B{r:ok(42)};let b=move *p;return 0;}", "E0301"),
            ("fn main():i32{var p=new B{r:ok(1)};p.r=ok(42);return match p.r{ok(n)=>n,err(_)=>0,};}", "E0301"),
            ("struct Node{next:own Node?;r:Result<i32,E>;} fn f(n:own Node):i32{"
             "return match n.r{ok(v)=>v,err(_)=>0,};} fn main(){}", "E0301"),
            ("fn take(p:own Result<i32,E>):i32{return 0;} fn main(){}", "E0301"),
            ("struct Outer{box:B;} fn main(){let value=Outer{box:B{r:ok(1)}};let borrow=&value;}", "E0301"),
            # A reference does not discharge the referent unless matched.
            ("fn main():i32{let r:Result<i32,E>=ok(42);let q=&r;return 0;}", "E0301"),
            ("fn check(p:&Result<i32,E>):i32{return match p{ok(n)=>*n,err(_)=>0,};} "
             "fn main():i32{let r:Result<i32,E>=ok(42);return check(&r);}", "E0301"),
            ("fn main():i32{let r:Result<Result<i32,E>,E>=ok(ok(42));return match &r{ok(inner)=>1,err(_)=>0,};}",
             "E0301"),
            ("enum Ev{a{r:Result<i32,E>},b,} fn main():i32{let e=Ev.a{r:ok(42)};"
             "return match &e{.a{r:_}=>1,_=>0,};}", "E0301"),
            # Writes through '&mut' reinstate the obligation (D149).
            ("fn fill(out:&mut Result<i32,E>){*out=ok(42);} fn main():i32{var r:Result<i32,E>=err(.bad);"
             "let a=match r{ok(n)=>n,err(_)=>0,};fill(&mut r);return a;}", "E0301"),
            ("fn main():i32{var r:Result<i32,E>=ok(40);match &mut r{ok(n)=>{*n=*n+2;}err(_)=>{}} return 0;}", "E0301"),
            ("fn main():i32{var r:Result<i32,E>=ok(1);let q=&mut r;*q=ok(42);return match r{ok(n)=>n,err(_)=>0,};}",
             "E0301"),
            ("fn pick(p:&mut Result<i32,E>):&mut Result<i32,E> from p{return move p;} fn main():i32{"
             "var r:Result<i32,E>=ok(1);let a=match r{ok(n)=>n,err(_)=>0,};*pick(&mut r)=ok(42);return a;}", "E0301"),
            # Reads through a returned borrow do not discharge the referent: its owner keeps the
            # obligation (over-strict like a reference parameter, D148).
            ("fn pick(p:&Result<i32,E>):&Result<i32,E> from p{return move p;} fn main():i32{"
             "let r:Result<i32,E>=ok(42);return match *pick(&r){ok(n)=>n,err(_)=>0,};}", "E0301"),
            ("fn pick(p:&Result<i32,E>):&Result<i32,E> from p{return move p;} fn main(){"
             "let r:Result<i32,E>=ok(42);let s=*pick(&r);discard s;}", "E0301"),
            ("fn getr(b:&B):&Result<i32,E> from b{return &b.r;} fn main():i32{"
             "let b=B{r:ok(42)};return match *getr(&b){ok(n)=>n,err(_)=>0,};}", "E0301"),
            # Over-strict: a '&mut self' call reinstates the whole receiver (D149).
            ("fn B.touch(self:&mut B){} fn main():i32{var b=B{r:ok(1)};"
             "let a=match b.r{ok(n)=>n,err(_)=>0,};b.touch();return a;}", "E0301"),
            # A `&mut` argument to a pending result: the callee may overwrite it (D149).
            ("fn fill(out:&mut Result<i32,E>){*out=ok(42);} fn main():i32{var r:Result<i32,E>=err(.bad);"
             "fill(&mut r);return match r{ok(n)=>n,err(_)=>0,};}", "E0301"),
            ("fn fill(out:&mut Result<i32,E>){*out=ok(42);} fn main():i32{var r:Result<i32,E>=err(.bad);"
             "let q=&mut r;fill(q);return match r{ok(n)=>n,err(_)=>0,};}", "E0301"),
            # The referent cannot be identified, or the write cannot be ordered (E0902).
            # A read through a reference with two possible referents clears neither.
            ("fn f(c:bool):i32{let r1:Result<i32,E>=ok(1);let r2:Result<i32,E>=ok(2);var q=&r1;if(c){q=&r2;}"
             "return match *q{ok(n)=>n,err(_)=>0,};} fn main(){}", "E0902"),
            ("fn f(c:bool){let r1:Result<i32,E>=ok(1);let r2:Result<i32,E>=ok(2);var q=&r1;if(c){q=&r2;}"
             "let s=*q;discard s;} fn main(){}", "E0902"),
            ("fn f(c:bool):i32{let b1=B{r:ok(1)};let b2=B{r:ok(2)};var q=&b1;if(c){q=&b2;}"
             "return match q.r{ok(n)=>n,err(_)=>0,};} fn main(){}", "E0902"),
            ("fn f(c:bool):i32{let r1:Result<i32,E>=ok(1);let r2:Result<i32,E>=ok(2);var q=&r1;if(c){q=&r2;}"
             "let n=match q{ok(n)=>*n,err(_)=>0,};discard r1;discard r2;return n;} fn main(){}", "E0902"),
            ("fn pick(p:&Result<i32,E>):&Result<i32,E> from p{return move p;} fn main():i32{"
             "let r:Result<i32,E>=ok(42);let n=match pick(&r){ok(n)=>*n,err(_)=>0,};discard r;return n;}", "E0902"),
            ("fn set(out:&mut Result<i32,E>){*out=ok(1);} fn main(){var r:Result<i32,E>=ok(1);discard r;"
             "defer set(&mut r);}", "E0902"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                data = self.reject("module indirect_results; " + self.RESULTS + body, code,
                                   "unsupported" if code == "E0902" else "error")
                self.assertEqual([d["code"] for d in data["diagnostics"]], [code], data)
                if code == "E0902":
                    self.assertRegex(data["diagnostics"][0]["message"],
                                     "could not be identified|deferred call cannot take", data)
        # The same reads are accepted once the owner handles its result.
        for body in (
            "fn pick(p:&Result<i32,E>):&Result<i32,E> from p{return move p;} fn main():i32{"
            "let r:Result<i32,E>=ok(42);let n=match *pick(&r){ok(n)=>n,err(_)=>0,};discard r;return n;}",
            "fn pick(p:&Result<i32,E>):&Result<i32,E> from p{return move p;} fn main(){"
            "let r:Result<i32,E>=ok(42);let s=*pick(&r);discard s;discard r;}",
            "fn getr(b:&B):&Result<i32,E> from b{return &b.r;} fn main():i32{"
            "let b=B{r:ok(42)};let n=match *getr(&b){ok(n)=>n,err(_)=>0,};discard b;return n;}",
        ):
            with self.subTest(body=body):
                self.accept("module returned_reads; " + self.RESULTS + body)
        # Forward declarations must not hide the result-bearing trait behind an owner.
        self.reject("module forward_results; fn f(value:own Outer){} struct Outer{box:Holder;} "
                    "struct Holder{r:Result<i32,E>;} enum E{bad,} fn main(){}", "E0301")

    def test_result_projection_budget(self):
        def layers(count):
            return "enum E{bad,} struct Layer0{r:Result<i32,E>;}"+"".join(f"struct Layer{i}{{a:Layer{i-1};b:Layer{i-1};}}" for i in range(1,count+1))
        # 8192 result positions (the old projection cap was 4096) are tracked; doubling stops at
        # the value storage bound, not at a projection count.
        self.accept("module projection_limit;"+layers(13)+"fn take(value:Layer13){discard value;} fn main(){}")
        self.reject("module projection_storage;"+layers(17)+"fn take(value:Layer17){discard value;} fn main(){}","E0002")

    def test_result_aggregate_cleanup(self):
        prefix="enum E{bad,} struct Item{n:i32;} struct Pack{held:own Item;r:Result<i32,E>;} struct Wrap{r:Result<own Item,E>;} "
        cases=[
            ("fn main():i32{let p=Pack{held:new Item{n:1},r:ok(42)};return match p.r{ok(n)=>n,err(_)=>0,};}",[1],["Pack"]),
            ("fn main():i32{let p=Wrap{r:ok(new Item{n:42})};discard move p;return 42;}",[1],["Wrap"]),
            ("enum Message{data{box:Wrap},} fn main():i32{let m=Message.data{box:Wrap{r:ok(new Item{n:42})}};match move m{.data{box}=>{discard move box;return 42;}}}",[1],["Wrap"]),
            ("fn finish(p:Pack){discard move p;} fn main():i32{let p=Pack{held:new Item{n:1},r:ok(42)};defer finish(move p);return 42;}",[1],["Pack"]),
            ("struct Bundle{a:Wrap;b:Wrap;} fn main():i32{let p=Bundle{a:Wrap{r:ok(new Item{n:1})},b:Wrap{r:ok(new Item{n:2})}};discard move p;return 42;}",[2,1],["Bundle","Wrap","Wrap"]),
        ]
        for mode in ("debug","release"):
            for body,frees,drops in cases:
                with self.subTest(body=body,mode=mode):self.resources(prefix+body,frees=frees,drops=drops,mode=mode)

    def test_result_aggregate_partial_initialization(self):
        prefix="enum E{bad,} struct Item{} struct Pack{held:own Item;r:Result<i32,E>?;} fn fail():i32 fails E{return err(.bad);} "
        cases=[
            ("struct Pending{item:own Item;r:Result<i32,E>?;n:i32;} fn work() fails E{let p=Pending{item:new Item{},r:null,n:try fail()};discard move p;return ok();}",[]),
            ("fn work() fails E{let p=Pack{held:new Item{},r:null};let n=try fail();return ok();}",["Pack"]),
            ("fn take(p:Pack,n:i32){discard move p;} fn work() fails E{take(Pack{held:new Item{},r:null},try fail());return ok();}",["Pack"]),
            ("fn take(p:Pack,n:i32){discard move p;} fn work() fails E{defer take(Pack{held:new Item{},r:null},try fail());return ok();}",["Pack"]),
        ]
        ending="fn main():i32{return match work(){ok()=>0,err(_)=>42,};}"
        for mode in ("debug","release"):
            for body,drops in cases:
                with self.subTest(body=body,mode=mode):self.resources(prefix+body+ending,frees=[1],drops=drops,mode=mode)
        self.reject("module unfinished_result_field; enum E{bad,} struct P{r:Result<i32,E>;n:i32;} fn read():i32 fails E{return err(.bad);} fn f() fails E{let p=P{r:read(),n:try read()};discard p;return ok();} fn main(){}","E0301")

    def test_result_aggregate_modules(self):
        source=self.module_fixture({
            "main.cx":'module app; import data as d; fn main():i32{let b=d::make();return match b.r{ok(n)=>n,err(_)=>0,};}',
            "data.cx":"module data; pub enum E{bad,} pub struct Holder{pub r:Result<i32,E>;} pub fn make():Holder{return {r:ok(42)};}",
        })
        output=source.parent/("aggregate.exe" if os.name=="nt" else "aggregate")
        def build():
            run=self.invoke("build",source,"-o",output,"--format","json")
            self.assertEqual(run.returncode,0,self.envelope(run))
            self.assertEqual(subprocess.run([str(output)]).returncode,42)
            metadata=next(json.loads(p.read_text()) for p in (WORK/".crux/compiler/cache").glob("*/metadata.json") if json.loads(p.read_text())["output"]==str(output))
            return next(m["public_interface_fingerprint"] for m in metadata["modules"] if m["name"]=="data")
        original=build()
        dependency=source.parent/"data.cx"
        dependency.write_text(dependency.read_text().replace("ok(42)","ok(6*7)"))
        self.assertEqual(build(),original)
        dependency.write_text(dependency.read_text().replace("pub r:Result<i32,E>;","pub r:Result<i32,E>;pub extra:i32;").replace("r:ok(6*7)","r:ok(6*7),extra:0"))
        self.assertNotEqual(build(),original)
        dependency.write_text(dependency.read_text().replace("pub r:","r:"))
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0111")
        # The result-bearing trait crosses modules even through a private field: an owner of
        # an imported Holder keeps its obligation (R4a.7), a reference carries none.
        source.write_text('module app; import data as d; fn inspect(x:&d::Holder){} fn keep(x:own d::Holder){} fn main(){}')
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]],["E0301"])

    def test_v10_lazy_operand_move_dependencies(self):
        prefix="module lazy_moves; struct Item{} fn take(x:own Item):bool{return false;} fn make(value:bool):own Item{return new Item{};} "
        for expression in ("take(move x)&&false","take(move x)||true","false||take(move x)","true&&take(move x)"):
            with self.subTest(expression=expression):self.reject(prefix+"fn main(){var x=new Item{};x=make("+expression+");}","E0205")
        for mode in ("debug","release"):
            for expression in ("true||take(move x)","false&&take(move x)"):
                with self.subTest(expression=expression,mode=mode):self.resources("struct Item{} fn take(x:own Item):bool{return false;} fn make(value:bool):own Item{return new Item{};} fn main():i32{var x=new Item{};x=make("+expression+");return 42;}",frees=[1,2],drops=[],mode=mode)

    def test_v15_explicit_source_plan_contract(self):
        source=self.fixture("module main; fn main():i32{return 42;}")
        plan=source.parent/"inputs.toml"
        original=('schema_version=1\nentry_package="p_main"\n[[packages]]\n'
                  'id="p_main"\nroot='+json.dumps(source.parent.as_posix())+
                  '\nsource_root="."\nentry="main.cx"\n')
        plan.write_text(original)
        self.envelope(self.invoke("check",source,"--source-plan",plan,"--format","json"))
        before=source.read_bytes()
        for option in ("-o","--timings"):
            result=self.envelope(self.invoke("build",source,"--source-plan",plan,option,plan,"--format","json"))
            self.assertEqual(result["diagnostics"][0]["code"],"E0005")
            self.assertEqual(plan.read_text(),original)
            self.assertEqual(source.read_bytes(),before)
        for invalid in (original.replace("schema_version=1","schema_version=99"),
                        original.replace('source_root="."','source_root=".."'),
                        original+'\nunknown_field=true\n',
                        original+'\n[packages.dependencies]\nmissing="unknown"\n',
                        original+original[original.index("[[packages]]"):]):
            plan.write_text(invalid)
            result=self.envelope(self.invoke("check",source,"--source-plan",plan,"--format","json"))
            self.assertEqual(result["diagnostics"][0]["code"],"E0005")
        plan.write_text(original)
        result=self.envelope(self.invoke("check",source,"--source-plan",plan,"--module-root",source.parent,"--format","json"))
        self.assertEqual(result["diagnostics"][0]["code"],"E0005")

    def test_check_rejects_debug_level(self):
        # D505: check emits no code, so `cruxc check --debug=lines|full` is E0005; none is accepted.
        source = WORK / "check_debug.cx"
        source.write_text("module check_debug;\nfn main(): i32 { return 0; }\n")
        self.assertEqual(self.envelope(self.invoke("check", source, "--debug=none", "--format", "json"))["diagnostics"], [])
        # H1.7: cruxc capabilities list the --debug= levels (crux side: test_project).
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertEqual(caps["debug_info"], ["none", "lines", "full"])
        for level in ("lines", "full"):
            with self.subTest(level=level):
                result = self.envelope(self.invoke("check", source, f"--debug={level}", "--format", "json"))
                self.assertEqual([d["code"] for d in result["diagnostics"]], ["E0005"], result)

    def test_supplied_seed_cases(self):
        capabilities = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        supported = set(capabilities["supported_seed_cases"])
        passed, unsupported = [], []
        for case in SEEDS["cases"]:
            with self.subTest(case=case["id"]):
                # The supplied design fixture is archived byte-for-byte under its original name.
                text = adapt_legacy_source(case["files"]["main.crn"])
                if case["id"] not in supported:
                    self.reject(text, "E0901", "unsupported")
                    unsupported.append({"id": case["id"], "status": "unsupported", "reason": "outside advertised subset"})
                    continue
                expected = case["expected"]
                if expected["status"] == "compile_error":
                    self.reject(text, expected["diagnostic_code"])
                else:
                    for mode in ("debug", "release"):
                        self.native(text, expected.get("exit_code"), expected.get("diagnostic_code"), mode)
                passed.append({"id": case["id"], "status": "passed"})
        (REPORT_WORK / "seed-results.json").write_text(json.dumps({"cases": passed + unsupported}, indent=2))

    def test_scalar_programs(self):
        programs = [
            ("fn main(): i32 { return 42; }", 42),
            ("fn main() { }", 0),
            ("fn fib(n: i32): i32 { if (n < 2) { return n; } return fib(n-1)+fib(n-2); } fn main(): i32 { return fib(8); }", 21),
            ("fn main(): i32 { var x=0; for(var i=0;i<10;i+=1) { if(i==3){continue;} if(i==7){break;} x+=i; } return x; }", 18),
            ("fn main(): i32 { var i=0; var sum=0; while(i<5) { i+=1; sum+=i; } return sum; }", 15),
            ("fn main(): i32 { let x=3; {let x=7; let y=x;} return x; }", 3),
            ("fn main(): i32 { let a:u8=7; let b:u16=a; return b as i32; }", 7),
            ("fn main(): i32 { let a:i8=-128; let b:i16=a; return (b+255) as i32; }", 127),
            ("fn main(): i32 { let a:u64=18446744073709551615; return (a >> 63) as i32; }", 1),
            ("fn main(): i32 { let a:i32=-8; return (a >> 2)+10; }", 8),
            ("fn main(): i32 { let a:i8=64; return ((a << 1) as i32)+128; }", 0),
            ("fn main(): i32 { return 0xff & 0b0011_1111; }", 63),
            ("fn main(): i32 { return 2 + 3 * 4; }", 14),
            ("fn main(): i32 { let a:u8=5; return (~a) as i32; }", 250),
            ("fn step(var n:i32): i32 { n+=1; return n; } fn main(): i32 { return step(5); }", 6),
            ("const answer:i32=6*7; fn main():i32 {return answer;}", 42),
            ("fn bad():bool { let z=0; return 1/z==0; } fn main():i32 { if(false && bad()){return 1;} if(true || bad()){return 7;} return 9; }", 7),
            ("fn main():i32 {var x=0; for(;;){x+=1; if(x==4){break;}} return x;}", 4),
            ("fn main():i32 {var x=0; for(var i=0;i<3;i+=1){for(var j=0;j<3;j+=1){if(j==1){continue;} x+=1;}} return x;}", 6),
        ]
        for body, expected in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native('module tests::scalars;\n' + body, expected, mode=mode)

    def test_value_structs(self):
        programs = [
            ("struct Pair { x:i32; y:i32; } fn make(n:i32):Pair{return {y:n+1,x:n};} fn main():i32{return make(20).x+make(20).y+1;}",42),
            ("struct Pair { x:i32; y:i32; } fn main():i32{var a=Pair{x:1,y:2}; let b=a; a.x+=10; a.y=b.x; return a.x+b.y+a.y;}",14),
            ("struct Outer { pair:Pair; ok:bool; } struct Pair { x:i16; y:f64; } fn main():i32{var p:Outer={ok:true,pair:{y:1.5,x:20}}; p.pair.x+=2; if(p.ok){return p.pair.x as i32+(p.pair.y as i32)+19;} return 0;}",42),
            ("struct Holder { n:i32; } fn change(var value:Holder):Holder{value.n+=1; return value;} fn main():i32{let a=Holder{n:20}; let b=change(a); return a.n+b.n+1;}",42),
            ("struct Empty {} struct Envelope { empty:Empty; n:u8; } fn keep(e:Empty):Empty{return e;} fn main():i32{let a:Envelope={empty:keep({}),n:42}; return a.n as i32;}",42),
            ("struct Pair{x:i32;y:i32;} fn select(a:Pair,b:Pair,flag:bool):Pair{if(flag){return a;}return b;} fn main():i32{var p=Pair{x:0,y:0}; for(var i=0;i<6;i+=1){p.x+=i;p.y=p.x;} p=select(p,{x:42,y:9},false); return p.x;}",42),
            ("struct Inner{x:i32;} struct Outer{inner:Inner;} fn make():Outer{return {inner:{x:42}};} fn main():i32{return make().inner.x;}",42),
        ]
        for body,expected in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode):
                    self.native('module tests::values; '+body,expected,mode=mode)

    # Emission arms the suite did not reach (llvm-cov region report over src/lowering, R1b step
    # 9): they freeze the IR the typed builder must reproduce byte for byte.
    def test_lowering_coverage_scalar_ops(self):
        programs = [
            ("fn sub(a:f64,b:f64):f64{return a-b;} fn main():i32{return sub(50.5,8.5) as i32;}", 42),
            ("fn le(a:f64,b:f64):bool{return a<=b;} fn ge(a:f64,b:f64):bool{return a>=b;} fn main():i32{var n=0; if(le(1.0,2.0)){n+=20;} if(ge(3.0,2.0)){n+=22;} if(le(3.0,2.0)){n+=1;} return n;}", 42),
            ("fn bits(a:i32,b:i32):i32{return (a&b)|(a^b);} fn ubits(a:u32,b:u32):u32{return (a&b)|(a^b);} fn main():i32{return bits(40,2)+(ubits(0,0) as i32);}", 42),
            ("fn le(a:i32,b:i32):bool{return a<=b;} fn ge(a:i32,b:i32):bool{return a>=b;} fn ule(a:u64,b:u64):bool{return a<=b;} fn uge(a:u64,b:u64):bool{return a>=b;} fn main():i32{var n=0; if(le(1,2)){n+=10;} if(ge(3,2)){n+=10;} if(ule(1,2)){n+=10;} if(uge(3,2)){n+=12;} if(uge(2,3)){n+=1;} return n;}", 42),
            ("fn pos(a:i32):i32{return +a;} fn neg(a:f64):f64{return -a;} fn main():i32{return pos(40)+(neg(-2.0) as i32);}", 42),
        ]
        for body, expected in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module tests::coverage; " + body, expected, mode=mode)

    def test_lowering_coverage_memory_and_returns(self):
        programs = [
            ("struct Inner{x:i32;} struct Outer{inner:Inner;} fn make():Outer{return {inner:{x:42}};} fn main():i32{let i=make().inner; return i.x;}", 42),
            ("fn nothing(){return;} fn also(){return nothing();} fn early(n:i32){if(n>0){return;}} fn main():i32{nothing(); also(); early(1); early(0); return 42;}", 42),
            ("fn main():i32{let a:i32[0][2]=[[],[]]; let b:i32[0][2]=a; var c:i32[1][2]=[[1],[0]]; c[1][0]=41; return c[0][0]+c[1][0];}", 42),
        ]
        for body, expected in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module tests::coverage; " + body, expected, mode=mode)

    # Copy, pass, return, load, store and field access over each IR type kind: the typed builder
    # compares types by exact spelling, so every kind's spelling must meet every operation.
    def test_lowering_coverage_type_matrix(self):
        programs = [
            "struct P{a:i32;b:i64;} fn id(p:P):P{return p;} fn main():i32{var p=P{a:1,b:2}; let q=id(p); p=q; p.a=40; return p.a+(q.b as i32);}",
            "enum E{none,some{v:i32,w:i64},} fn id(e:E):E{return e;} fn main():i32{var e=E.some{v:40,w:2}; let f=id(e); e=f; return match e{.none=>0,.some{v,w}=>v+(w as i32),};}",
            "struct P{a:i32;} fn get(f:bool):P?{if(f){return P{a:42};} return null;} fn main():i32{var o=get(false); o=get(true); let c=o; let p=c ?? P{a:0}; return p.a;}",
            "enum E{bad,} fn check(n:i32) fails E{if(n<0){return err(.bad);} return ok();} fn run():i32 fails E{let a=check(1); let b=a; try b; try check(2); return ok(42);} fn main():i32{let r=run(); let s=r; return match s{ok(n)=>n,err(e)=>0,};}",
            "struct Z{a:i32[0]; n:i32;} fn id(z:Z):Z{return z;} fn main():i32{let z=Z{a:[],n:42}; let y=id(z); var w=y; w=z; return w.n;}",
            "fn sum(s:Slice<i32>):i32{var t=0; var i:usize=0; while(i<2){t+=s[i]; i+=1;} return t;} fn pass(s:Slice<i32>):Slice<i32>{return s;} fn main():i32{let a:i32[2]=[40,2]; let s=pass(&a); let t=s; return sum(t);}",
            "struct Item{v:i32;} fn make():own Item{return new Item{v:42};} fn main():i32{let a=make(); let b=move a; return b.v;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module tests::coverage; " + body, 42, mode=mode)

    # IR that clang rejects is a compiler bug (E9000), reported with a bounded excerpt and the
    # module saved under the cache root; the next clean build of that slot removes the dump.
    def test_rejected_ir_is_internal_error(self):
        source = self.fixture("module main; fn main():i32{return 42;}", "rejected ir")
        output = source.parent / ("program.exe" if os.name == "nt" else "program")
        cache_root = source.parent / "cache"
        def build(fault=None, *extra):
            env = {k: v for k, v in os.environ.items() if k != "CRUX_INTERNAL_IR_FAULT"}
            if fault:
                env["CRUX_INTERNAL_IR_FAULT"] = fault
            return subprocess.run([str(COMPILER), "build", str(source), "-o", str(output), "--cache-root",
                                   str(cache_root), "--format", "json", *extra], cwd=WORK, env=env,
                                  capture_output=True, text=True, timeout=60 * SCALE)
        def dumps():
            return sorted(cache_root.rglob("failed-module.ll"))
        # A cached success must not hide the fault: the hook forces a rebuild.
        self.assertEqual(build().returncode, 0)
        for fault, line, reason in (("ir-text", "crux_internal_ir_fault ir-text", "expected top-level entity"),
                                    ("ir-verify", "define internal void @crux.fault()", "does not have terminator")):
            with self.subTest(fault=fault):
                for attempt in range(2):
                    result = build(fault)
                    self.assertEqual(result.returncode, 1, result.stdout)
                    diagnostic = json.loads(result.stdout)["diagnostics"][0]
                    self.assertEqual(diagnostic["code"], "E9000", diagnostic)
                    message = diagnostic["message"]
                    self.assertTrue(message.startswith("internal compiler error: LLVM rejected the generated IR: "), message)
                    self.assertTrue(message.endswith("; please report"), message)
                    excerpt = message.split("generated IR: ", 1)[1].rsplit("; IR saved to ", 1)[0]
                    self.assertLessEqual(len(excerpt.encode()), 512)
                    self.assertIn("error:", excerpt)
                    self.assertIn(reason, excerpt)
                    dump = Path(message.rsplit("; IR saved to ", 1)[1].rsplit("; please report", 1)[0])
                    self.assertTrue(dump.is_file(), dump)
                    self.assertTrue(dump.resolve().is_relative_to(cache_root.resolve()), dump)
                    self.assertIn(line, dump.read_text())
                    # One dump per cache slot: a second failure replaces the first.
                    self.assertEqual([d.resolve() for d in dumps()], [dump.resolve()])
        # The verifier runs before codegen at -O2 too (P1b 11c): no build mode emits an
        # unverified module.
        result = build("ir-verify", "--release")
        self.assertEqual(result.returncode, 1, result.stdout)
        diagnostic = json.loads(result.stdout)["diagnostics"][0]
        self.assertEqual(diagnostic["code"], "E9000", diagnostic)
        self.assertIn("does not have terminator", diagnostic["message"])
        # -O2 has its own slot: its good build retires that slot's dump.
        self.assertEqual(build(None, "--release").returncode, 0)
        result = build()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(dumps(), [])
        self.assertEqual(subprocess.run([str(output)]).returncode, 42)

    def test_builder_type_mismatch_is_internal_error(self):
        source = self.fixture("module main; fn main():i32{return 42;}", "builder mismatch")
        output = source.parent / ("program.exe" if os.name == "nt" else "program")
        cache_root = source.parent / "cache"
        def build(fault=None):
            env = {k: v for k, v in os.environ.items() if k != "CRUX_INTERNAL_IR_FAULT"}
            if fault:
                env["CRUX_INTERNAL_IR_FAULT"] = fault
            return subprocess.run([str(COMPILER), "build", str(source), "-o", str(output), "--cache-root",
                                   str(cache_root), "--format", "json"], cwd=WORK, env=env,
                                  capture_output=True, text=True, timeout=60 * SCALE)
        # A cached success must not hide the fault.
        self.assertEqual(build().returncode, 0)
        result = build("ir-type")
        self.assertEqual(result.returncode, 1, result.stdout)
        diagnostic = json.loads(result.stdout)["diagnostics"][0]
        self.assertEqual(diagnostic["code"], "E9000", diagnostic)
        self.assertEqual(diagnostic["message"],
                         "internal error: IR type mismatch: store: expected i32, got i64 in @crux_fn_main$main", diagnostic)
        # The builder stops lowering before any IR is written: nothing reaches clang, nothing is dumped.
        self.assertEqual(sorted(cache_root.rglob("failed-module.ll")), [])
        # A producer that returns the wrong width (`42` as i64) is caught where it is produced.
        result = build("ir-width")
        self.assertEqual(result.returncode, 1, result.stdout)
        diagnostic = json.loads(result.stdout)["diagnostics"][0]
        self.assertEqual(diagnostic["code"], "E9000", diagnostic)
        self.assertEqual(diagnostic["message"],
                         "internal error: IR type mismatch: expression: expected i32, got i64 in @crux_fn_main$main", diagnostic)
        self.assertEqual(sorted(cache_root.rglob("failed-module.ll")), [])
        result = build()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(subprocess.run([str(output)]).returncode, 42)

    # D24: an LLVM fatal error or a crash during code generation ends cruxc with an E9001 report
    # and an ordinary exit status (never a host crash), and leaves no lock behind.
    def test_llvm_fatal_and_crash_are_internal_errors(self):
        source = self.fixture("module main; fn main():i32{return 42;}", "llvm fatal crash")
        output = source.parent / ("program.exe" if os.name == "nt" else "program")
        cache_root = source.parent / "cache"
        def build(fault=None, json_format=True):
            env = {k: v for k, v in os.environ.items() if k != "CRUX_INTERNAL_IR_FAULT"}
            if fault:
                env["CRUX_INTERNAL_IR_FAULT"] = fault
            command = [str(COMPILER), "build", str(source), "-o", str(output), "--cache-root", str(cache_root)]
            if json_format:
                command += ["--format", "json"]
            return subprocess.run(command, cwd=WORK, env=env, capture_output=True, text=True, timeout=60 * SCALE)
        # A cached success must not hide the fault.
        self.assertEqual(build().returncode, 0)
        for fault, status, message in (
                ("llvm-fatal", 1, "internal compiler error: LLVM failed: Cannot select: intrinsic %llvm.aarch64.irg; please report"),
                ("llvm-crash", 70, "internal compiler error: compiler crashed during code generation; please report"),
                # abort() (std::terminate, a CRT check): Windows SIGABRT handler + no fast-fail
                # report inside the guard, POSIX SIGABRT.
                ("llvm-abort", 70, "internal compiler error: compiler crashed during code generation; please report")):
            with self.subTest(fault=fault):
                result = build(fault)
                # An ordinary exit: no Windows exception status (>= 0x80000000), no POSIX signal (< 0).
                self.assertEqual(result.returncode, status, (result.returncode, result.stdout, result.stderr))
                report = json.loads(result.stdout)
                self.assertEqual(report["status"], "error", report)
                self.assertEqual(report["checks"]["code_generation"], "failed", report)
                self.assertEqual([d["code"] for d in report["diagnostics"]], ["E9001"], report)
                self.assertEqual(report["diagnostics"][0]["message"], message, report)
                result = build(fault, json_format=False)
                self.assertEqual(result.returncode, status, (result.returncode, result.stdout, result.stderr))
                self.assertIn("error E9001: " + message, result.stderr)
                # The output lock and cache slot are free again: the next build succeeds.
                result = build()
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual(subprocess.run([str(output)]).returncode, 42)
        # A fault while the fatal report is written (the report itself crashed) ends the process
        # with the crash status, the report as far as it got; it never parks the reporting
        # thread waiting for itself (old: hung until the 60 s timeout).
        for json_format in (True, False):
            with self.subTest(fault="llvm-fatal-refault", json_format=json_format):
                result = build("llvm-fatal-refault", json_format)
                self.assertEqual(result.returncode, 70, (result.returncode, result.stdout, result.stderr))
                self.assertIn("cruxc: internal compiler error: crashed while reporting", result.stderr)
                self.assertEqual(build().returncode, 0)

    # P1c 13 (D37): a program of several CGUs, each module calling the next.
    PARALLEL_MODULES = {"main.cx": "module app; import m1; fn main():i32{return m1::f(0);}"}
    for index in range(1, 8):
        PARALLEL_MODULES["m%d.cx" % index] = (
            "module m%d; %s pub fn f(x:i32):i32{ let s: i32[3] = [x, 1, 2]; return %s; }"
            % (index, "import m%d;" % (index + 1) if index < 7 else "",
               "m%d::f(x + s[1] + %d)" % (index + 1, index) if index < 7 else "x + s[2] + 7"))
    PARALLEL_EXIT = sum(range(1, 7)) + 6 + 2 + 7

    def parallel_build(self, source, label, *extra, env=None):
        output = source.parent / (label + (".exe" if os.name == "nt" else ""))
        timing = source.parent / (label + ".json")
        command = [str(COMPILER), "build", str(source), "-o", str(output), "--cache-root",
                   str(source.parent / ("cache-" + label)), "--timings", str(timing), "--format", "json", *extra]
        result = subprocess.run(command, cwd=WORK, env=env, capture_output=True, text=True, timeout=120)
        return result, output, timing

    def test_parallel_codegen_matches_serial(self):
        """P1c 13 (D37): -j1 and -j8 write byte-identical objects and executables; stage times sum
        per CGU, cgu_codegen is the pool's wall time, counters do not depend on -j."""
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertIn("parallel_codegen", caps["features"])
        source = self.module_fixture(self.PARALLEL_MODULES)
        digests, counters = {}, {}
        for jobs in ("1", "8", "3"):
            result, output, timing = self.parallel_build(source, "j" + jobs, "-j", jobs)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(subprocess.run([str(output)], timeout=10 * SCALE).returncode, self.PARALLEL_EXIT)
            data = json.loads(timing.read_text())
            self.assertEqual(data["schema_version"], "0.2")
            self.assertIn("cgu_codegen", data["milliseconds"])
            counters[jobs] = data["counters"]
            objects = sorted((source.parent / ("cache-j" + jobs) / "objects").glob("*.o"))
            self.assertEqual(len(objects), 8)
            digests[jobs] = {**{p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in objects},
                             "exe": hashlib.sha256(output.read_bytes()).hexdigest()}
        self.assertEqual(counters["1"]["cgus_built"], 8)
        self.assertEqual(counters["8"], counters["1"])
        self.assertEqual(counters["3"], counters["1"])
        self.assertEqual(digests["8"], digests["1"])
        self.assertEqual(digests["3"], digests["1"])
        # No thread can start: the calling thread builds every CGU, same objects.
        env = dict(os.environ, CRUX_INTERNAL_STACK_THREAD="fail")
        result, output, _ = self.parallel_build(source, "nothreads", "-j", "8", env=env)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        objects = sorted((source.parent / "cache-nothreads" / "objects").glob("*.o"))
        self.assertEqual({p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in objects},
                         {k: v for k, v in digests["1"].items() if k != "exe"})
        for bad in ("0", "x", "-1"):
            result, _, _ = self.parallel_build(source, "bad", "-j", bad)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertEqual([d["code"] for d in json.loads(result.stdout)["diagnostics"]], ["E0005"])

    def test_parallel_codegen_contains_worker_faults(self):
        """P1c 13: an LLVM fatal error, crash or abort in CGU k on a worker thread (-j4) ends the
        build with one E9001 report and an ordinary exit (fatal 1, crash 70), never a signal or
        exception status; the next build succeeds. RED: a worker without
        CrashGuard::ThreadScope takes the signal / exception default instead."""
        source = self.module_fixture(self.PARALLEL_MODULES)
        crash = "internal compiler error: compiler crashed during code generation; please report"
        for cgu in ("3", "6"):
            for fault, status, message in (
                    ("llvm-fatal", 1, "internal compiler error: LLVM failed: Cannot select: intrinsic %llvm.aarch64.irg; please report"),
                    ("llvm-crash", 70, crash), ("llvm-abort", 70, crash)):
                with self.subTest(fault=fault, cgu=cgu):
                    env = dict(os.environ, CRUX_INTERNAL_IR_FAULT=fault, CRUX_INTERNAL_IR_FAULT_CGU=cgu)
                    result, output, _ = self.parallel_build(source, "fault", "-j", "4", env=env)
                    self.assertEqual(result.returncode, status, (result.returncode, result.stdout, result.stderr))
                    report = json.loads(result.stdout)
                    self.assertEqual(report["checks"]["code_generation"], "failed", report)
                    self.assertEqual([(d["code"], d["message"]) for d in report["diagnostics"]],
                                     [("E9001", message)], report)
                    clean = {k: v for k, v in os.environ.items() if not k.startswith("CRUX_INTERNAL_IR_FAULT")}
                    result, output, _ = self.parallel_build(source, "fault", "-j", "4", env=clean)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertEqual(subprocess.run([str(output)], timeout=10 * SCALE).returncode, self.PARALLEL_EXIT)
        # An index past the last CGU injects nothing.
        env = dict(os.environ, CRUX_INTERNAL_IR_FAULT="llvm-crash", CRUX_INTERNAL_IR_FAULT_CGU="8")
        result, _, _ = self.parallel_build(source, "fault", "-j", "4", env=env)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    # P1b 11c: LLVM's IR parser is reachable only through the ir-text fault hook; normal builds
    # hand LLVM the module the builder made, never text another process could have written.
    def test_ir_parser_only_under_fault_hook(self):
        calls = []
        for path in sorted((ROOT / "src").rglob("*.cpp")):
            lines = path.read_text(encoding="utf-8").splitlines()
            for number, line in enumerate(lines):
                if "LLVMParseIRInContext2(" in line:
                    calls.append((path.relative_to(ROOT).as_posix(), number, lines))
        self.assertEqual([(path, ) for path, _, _ in calls], [("src/main.cpp", )], calls)
        _, number, lines = calls[0]
        guards = [line.strip() for line in lines[max(0, number - 12):number] if line.strip().startswith("if (")]
        # P1c 12a: the ir-text fault replaces the first CGU only.
        self.assertEqual(guards, ["if (fault == IrFault::Text && cgu == 0) {"], guards)
        # The hook value comes from the internal variable only; every other spelling is no fault
        # (tests/ir_failure.cpp fault_kinds).
        self.assertIn('ir_fault(environment_value("CRUX_INTERNAL_IR_FAULT"))',
                      (ROOT / "src/main.cpp").read_text(encoding="utf-8"))

    # P1b 11c: ir/<cgu>.ll (--emit-llvm, P1c D35) and failed-module.ll are published by rename at
    # fixed names inside the checked cache slot: a link planted at either name is replaced as an
    # entry, never written through.
    def test_ir_outputs_replace_planted_links(self):
        source = self.fixture("module main; fn main():i32{return 42;}", "ir output links")
        output = source.parent / ("program.exe" if os.name == "nt" else "program")
        cache_root = source.parent / "cache"
        victim = source.parent / "victim.txt"
        def build(fault=None, *extra):
            env = {k: v for k, v in os.environ.items() if k != "CRUX_INTERNAL_IR_FAULT"}
            if fault:
                env["CRUX_INTERNAL_IR_FAULT"] = fault
            return subprocess.run([str(COMPILER), "build", str(source), "-o", str(output), "--cache-root",
                                   str(cache_root), "--format", "json", *extra], cwd=WORK, env=env,
                                  capture_output=True, text=True, timeout=60 * SCALE)
        self.assertEqual(build(None, "--emit-llvm").returncode, 0)
        slots = [ir.parent.parent for ir in cache_root.rglob("ir/0.ll")]
        self.assertEqual(len(slots), 1, slots)
        slot = slots[0]
        kinds = ["hardlink"]
        try:
            os.symlink(source.parent / "probe", source.parent / "probe-link")
            os.unlink(source.parent / "probe-link")
            kinds.append("symlink")
        except OSError:
            if os.name != "nt":
                raise
        for name, fault, extra in (("ir/0.ll", None, ("--emit-llvm",)), ("failed-module.ll", "ir-verify", ())):
            for kind in kinds:
                with self.subTest(name=name, kind=kind):
                    victim.write_bytes(b"victim")
                    link = slot / name
                    if link.exists() or link.is_symlink():
                        link.unlink()
                    os.link(victim, link) if kind == "hardlink" else os.symlink(victim, link)
                    # --emit-llvm and fault builds never reuse the store (P1c D59): the IR is
                    # written again on every such build.
                    result = build(fault, *extra)
                    self.assertEqual(result.returncode, 1 if fault else 0, result.stdout)
                    self.assertEqual(victim.read_bytes(), b"victim")
                    self.assertFalse(link.is_symlink())
                    self.assertTrue(link.is_file())
                    self.assertFalse(os.path.samefile(link, victim))
                    self.assertIn("define", link.read_text())

    def test_struct_rejections(self):
        cases = [
            ("struct Pair{x:i32;y:i32;} fn main(){let p:Pair={x:1};}","E0103"),
            ("struct Pair{x:i32;} fn main(){let p:Pair={x:1,x:2};}","E0101"),
            ("struct Pair{x:i32;} fn main(){let p:Pair={other:1};}","E0100"),
            ("struct Pair{x:i32;} fn main(){let p={x:1};}","E0102"),
            ("struct Pair{x:i32;} fn main(){let p:i32={x:1};}","E0102"),
            ("struct A{x:i32;} struct B{x:i32;} fn main(){let a=A{x:1};let b:B=a;}","E0102"),
            ("struct A{x:i32;} fn main(){let a=A{x:1};a.x=2;}","E0104"),
            ("struct A{x:i32;} fn f(a:A){a.x=2;} fn main(){}","E0104"),
            ("struct A{x:i32;} fn main(){var a=A{x:1};a.x=true;}","E0102"),
            ("struct A{x:i32;} fn main(){let a=A{x:1};let x=a.missing;}","E0100"),
            ("struct A{x:i32;} fn main(){let a=A{x:1};let x=a.x.y;}","E0102"),
            ("struct A{x:i32;} fn main(){let a=A{x:1};let x=a+a;}","E0102"),
            ("struct A{x:i32;} fn main(){let a=A{x:1};let x=a==a;}","E0102"),
            ("struct A{x:i32;x:u32;} fn main(){}","E0101"),
            ("struct A{x:void;} fn main(){}","E0102"),
            ("struct i32{} fn main(){}","E0101"),
            ("struct A{} fn A(){} fn main(){}","E0101"),
            ("struct A{} struct A{} fn main(){}","E0101"),
            ("struct A{b:B;} struct B{a:A;} fn main(){}","E0102"),
            ("struct A{a:A;} fn main(){}","E0102"),
            ("struct A{x:Missing;} fn main(){}","E0100"),
            ("fn helper():Missing{} fn main(){}","E0100"),
            ("fn helper(x:void){} fn main(){}","E0102"),
            ("struct A{x:i32;} fn make():A{return {x:1};} fn main(){make().x=3;}","E0106"),
            ("struct A{x:i32;} fn main(){var a=A{x:1}; let b=a as i32;}","E0102"),
        ]
        for body,code in cases:
            with self.subTest(body=body): self.reject('module tests::bad_values; '+body,code)
        # Aggregate nesting is stack-derived (the old cap was 64): 2000 levels pass, and the same
        # chain on the smallest (8 MiB) frontend stack gets E0002 instead of overflowing it.
        chain="".join(f"struct T{i} {{next:T{i+1};}}" for i in range(2000))+"struct T2000{x:i32;} fn main(){}"
        self.accept("module limits; "+chain)
        self.reject("module limits; "+chain,"E0002",env={"CRUX_INTERNAL_STACK_SIZE":str(8<<20)})
        # Review finding: failing to start the big frontend thread was fatal. It now falls back to
        # the calling thread under the main-thread budget: ordinary programs still compile and the
        # deep chain gets the 8 MiB guard's E0002 (the old binary ignored the hook and accepted).
        no_thread={"CRUX_INTERNAL_STACK_THREAD":"fail"}
        self.accept("module limits; struct T{x:i32;} fn main(){}",env=no_thread)
        self.reject("module limits; "+chain,"E0002",env=no_thread)
        # P1a security review: the fallback assumed an 8 MiB main stack, but POSIX starts the main
        # thread with RLIMIT_STACK (`ulimit -s`). Under a 512 KiB limit a 400-level chain passed the
        # 8 MiB guard and overflowed the real stack (SIGSEGV, Debug); the budget now follows the limit.
        if os.name!="nt":
            # The limit is set by a shell that then execs the compiler: preexec_fn can deadlock
            # in the forked child when the test process runs threads.
            small_stack=["sh","-c",'ulimit -s 512 && exec "$0" "$@"']
            short_chain="".join(f"struct T{i} {{next:T{i+1};}}" for i in range(400))+"struct T400{x:i32;} fn main(){}"
            for text,code in (("module limits; struct T{x:i32;} fn main(){}",0),("module limits; "+short_chain,1)):
                with self.subTest(rlimit=len(text)):
                    result=subprocess.run([*small_stack,str(COMPILER),"check",str(self.fixture(text)),"--format","json"],capture_output=True,text=True,cwd=WORK,
                                          env={**os.environ,**no_thread},timeout=120)
                    self.assertEqual(result.returncode,code,(result.returncode,result.stderr[-2000:]))
                    if code: self.assertIn("E0002",result.stdout)
        expanding="struct T0{x:i64;}"+"".join(f"struct T{i} {{a:T{i-1};b:T{i-1};}}" for i in range(1,20))+" fn main(){}"
        self.reject("module limits; "+expanding,"E0002")

    def test_struct_evaluation_and_checks(self):
        prefix="module checked_values; struct Pair{first:u8;second:i32;} fn overflow(x:u8):u8{return x+1;} fn zero(x:i32):i32{return 1/x;} "
        for mode in ("debug","release"):
            self.native(prefix+"fn main(){let a=Pair{second:zero(0),first:overflow(255)};}",panic="P0002",mode=mode)
            self.native(prefix+"fn main(){let a=Pair{first:overflow(255),second:zero(0)};}",panic="P0001",mode=mode)
            self.native("module checked_field; struct Holder{n:u8;} fn main(){var p=Holder{n:255};p.n+=1;}",panic="P0001",mode=mode)

    def test_diagnostics_spell_item_paths_with_colons(self):
        # D266: diagnostics name items the way source does (`data::Value`, `app::Mine`), text + JSON;
        # field accesses (`v.secret`) and module-free dotted text keep their dots.
        dependency="module data; pub struct Value{pub n:i32; secret:i32;} pub fn make(n:i32):Value{return {n:n,secret:20};} struct Hidden{x:i32;}"
        source=self.module_fixture({"main.cx":"module app; fn main(){}","data.cx":dependency})
        for body,message in [
            ('fn main(){let v:i32=d::make(1);}',"expected i32, found data::Value"),
            ('struct Mine{m:i32;} fn main(){let q:Mine=1;}',"expected app::Mine, found i32"),
            ('fn main(){let v=d::Hidden{x:1};}',"type 'd::Hidden' is private to module data"),
            # Never the internal `std.string.StringView` identity.
            ('fn main(){let v:i32="a";}',"expected i32, found StringView"),
            ('import std::string::StringView; fn main(){let v:StringView=1;}',"expected StringView, found i32"),
        ]:
            with self.subTest(body=body):
                source.write_text("module app; import data as d; "+body)
                data=self.envelope(self.invoke("check",source,"--format","json"))
                self.assertEqual(data["diagnostics"][0]["message"],message)
                text=self.invoke("check",source)
                self.assertIn(": "+message+"\n",text.stderr)

    def test_diagnostics_d277_loader_spells_colons_and_alias_named_locals_keep_dots(self):
        # D277 probe pins (C batch 16): the loader's E0110 spells a missing nested import with `::`
        # (import_spelling); a local named like the import alias (`d.n` with alias `d`) is never
        # respelled to `d::n`: E0102 / E0202 messages echo no places.
        source=self.module_fixture({"main.cx":"module app; fn main(){}","data.cx":"module data; pub fn make():i32{return 1;}"})
        source.write_text("module app; import nothere::inner; fn main(){}")
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0110")
        self.assertIn("'nothere::inner'",data["diagnostics"][0]["message"])
        prefix="module app; import data as d; struct P{n:i32;} fn main(){var d:P=P{n:1}; "
        for body,code,message in [
            ("let b:bool=d.n;}","E0102",r"expected bool, found i32"),
            ("let r=&d.n; d.n=2; let z:i32=*r;}","E0202",r"access conflicts with shared loan at 1:\d+"),
        ]:
            with self.subTest(code=code):
                source.write_text(prefix+body)
                data=self.envelope(self.invoke("check",source,"--format","json"))
                self.assertEqual(data["diagnostics"][0]["code"],code)
                self.assertRegex(data["diagnostics"][0]["message"],"^"+message)
                self.assertNotIn("d::",self.invoke("check",source).stderr)

    def test_struct_modules_and_privacy(self):
        dependency="module data; pub struct Value{pub n:i32; secret:i32;} pub fn make(n:i32):Value{return {n:n,secret:20};} pub fn sum(v:Value):i32{return v.n+v.secret;} struct Hidden{x:i32;}"
        source=self.module_fixture({"main.cx":'module app; import data as d; fn main():i32{var v:d::Value=d::make(20); v.n+=2; return d::sum(v);}',"data.cx":dependency})
        for mode in ([],["--release"]):
            executable=source.parent/("values.exe" if os.name=="nt" else "values")
            result=self.invoke("build",source,"-o",executable,"--format","json",*mode)
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
        for body,code in [
            ('fn main(){let v=d::make(1);let secret=v.secret;}',"E0111"),
            ('fn main(){var v=d::make(1);v.secret=2;}',"E0111"),
            ('fn main(){let v:d::Value={n:1,secret:2};}',"E0111"),
            ('fn main(){let v=d::Hidden{x:1};}',"E0111"),
            ('fn helper(v:d::Hidden){} fn main(){}',"E0111"),
            ('struct Value{n:i32;} fn main(){let v:Value=d::make(1);}',"E0102"),
        ]:
            with self.subTest(body=body):
                source.write_text("module app; import data as d; "+body)
                data=self.envelope(self.invoke("check",source,"--format","json"))
                self.assertEqual(data["diagnostics"][0]["code"],code)
        source.write_text("module app; import data as d; fn main(){}")
        (source.parent/"data.cx").write_text("module data; pub struct Value{n:Unknown;}")
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0100")
        self.assertEqual(Path(data["diagnostics"][0]["primary_span"]["file"]).name,"data.cx")

    def test_struct_interface_and_cache(self):
        source=self.module_fixture({"main.cx":'module app; import data; fn main():i32{return data::make().value;}',"data.cx":"module data; pub struct Value{pub value:i32; padding:u8;} pub fn make():Value{return {value:42,padding:1};}"})
        dependency=source.parent/"data.cx"
        executable=source.parent/("layout.exe" if os.name=="nt" else "layout")
        timing=source.parent/"timing.json"
        def build():
            result=self.invoke("build",source,"-o",executable,"--timings",timing,"--format","json")
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
            metadata=next(json.loads(p.read_text()) for p in (WORK/".crux/compiler/cache").glob("*/metadata.json") if json.loads(p.read_text())["output"]==str(executable))
            interface=next(m["public_interface_fingerprint"] for m in metadata["modules"] if m["name"]=="data")
            return json.loads(timing.read_text())["cache_hit"],interface
        hit,original=build(); self.assertFalse(hit); self.assertEqual(build(),(True,original))
        dependency.write_text(dependency.read_text().replace("value:42","value:6*7"))
        self.assertEqual(build(),(False,original))
        dependency.write_text(dependency.read_text().replace("padding:u8","padding:u64"))
        hit,resized=build(); self.assertFalse(hit); self.assertNotEqual(resized,original)
        dependency.write_text(dependency.read_text().replace("pub value:i32; padding:u64;","padding:u64; pub value:i32;"))
        hit,reordered=build(); self.assertFalse(hit); self.assertNotEqual(reordered,resized)

    def test_optional_values(self):
        programs = [
            ("fn main():i32{let v:i32?=null;return v??42;}",42),
            ("fn main():i32{let v:i32?=42;return v??99;}",42),
            ("fn main():i32{var v:i32?=null;let absent=v;v=42;if(absent==null && null!=v){return v??0;}return 1;}",42),
            ("fn main():i32{let v:u8?=0;if let n=v{return n as i32+42;}else{return 1;}}",42),
            ("fn choose(flag:bool):i32?{if(flag){return 42;}return null;} fn main():i32{if let n=choose(false){return 1;}else if let m=choose(true){return m;}else{return 2;}}",42),
            ("fn choose(v:((i32)?)):i32{return v??42;} fn main():i32{return choose(null);}",42),
            ("fn choose(v:f32?):i32{if let n=v{return n as i32;}return 0;} fn main():i32{return choose(42.5);}",42),
            ("struct Point{x:i32;y:i32;} fn make():Point?{return {x:20,y:22};} fn main():i32{let p=make();if let n=p{return n.x+n.y;}return 0;}",42),
            ("struct Holder{value:i32?;} fn main():i32{var box=Holder{value:null};box.value=42;return box.value??0;}",42),
            ("struct Point{x:i32;} fn keep(value:Point?):Point?{return value;} fn main():i32{let original:Point?=Point{x:42};let copy=keep(original);if let p=copy{return p.x;}return 0;}",42),
            ("fn main():i32{let a:i32?=null;let b:i32?=42;return a??b??99;}",42),
            ("fn main():i32{let a:bool?=false;if let value=a{if(!value){return 42;}}return 0;}",42),
            ("fn main():i32{let a:bool?=null;if(a??false||true){return 42;}return 0;}",42),
            ("struct Empty{} fn main():i32{let a:Empty?={};let b=a??Empty{};let c:Empty?=null;if let d=a{return 42;}return 1;}",42),
            ("fn main():i32{let value=null??42;return value;}",42),
            ("struct P{x:i32;} fn main():i32{let a:P?=null;return (a??P{x:42}).x;}",42),
            ("struct P{x:i32;} fn main():i32{var a:P?={x:42};if let p=a{a=null;return p.x;}return 0;}",42),
            ("fn main():i32{let a:bool?=false;if(a??true){return 1;}return 42;}",42),
            ("fn main():i32{let a:f64?=0.0/0.0;if(a==null){return 1;}if let n=a{if(n!=n){return 42;}}return 0;}",42),
            ("fn main():i32{let a:u64?=18446744073709551615;return ((a??0)>>63) as i32+41;}",42),
            ("struct P{x:i32;} fn maybe(p:P):P?{return p;} fn main():i32{if let value=maybe(P{x:42}){return value.x;}return 1;}",42),
            ("fn main():i32{let outer:(i32?)?=null;if let inner=outer{return 1;}return 42;}",42),
            ("fn main():i32{let inner:i32?=null;let outer:(i32?)?=inner;if let value=outer{if(value==null){return 42;}}return 1;}",42),
            ("fn main():i32{let outer:(i32?)?=42;if let inner=outer{if let value=inner{return value;}}return 1;}",42),
            ("fn main():i32{let outer:(i32?)?=null;let inner:i32?=42;return (outer??inner)??0;}",42),
            ("fn main():i32{let inner:i32?=42;let value=null??inner;return value??0;}",42),
        ]
        for body,expected in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native('module tests::optionals; '+body,expected,mode=mode)

    def test_optional_short_circuit_and_safety(self):
        prefix="module optional_checks; fn bad(x:i32):i32{return 1/x;} fn overflow(x:u8):u8{return x+1;} "
        for mode in ("debug","release"):
            self.native(prefix+"fn main():i32{let v:i32?=42;return v??bad(0);}",42,mode=mode)
            self.native(prefix+"fn main(){let v:i32?=null;let n=v??bad(0);}",panic="P0002",mode=mode)
            self.native(prefix+"fn main(){let v:u8?=null;let n=v??overflow(255);}",panic="P0001",mode=mode)
            self.native(prefix+"fn make(x:i32):i32?{return bad(x);} fn main(){let n=make(0)??overflow(255) as i32;}",panic="P0002",mode=mode)
            self.native(prefix+"fn main():i32{let v:i32?=null;if let n=v{let bad=bad(0);}return 42;}",42,mode=mode)

    def test_optional_rejections(self):
        cases=[
            ("fn main(){let v=null;}","E0102"),
            ("fn main(){let v:i32=null;}","E0102"),
            ("fn main(){let v:void?=null;}","E0102"),
            ("fn main(){let v:i32??=null;}","E0003"),
            ("fn main(){let v:(i32?)??=null;}","E0003"),
            ("fn main(){let v:i32?=1;let n:i32=v;}","E0102"),
            ("fn main(){let v:i32?=1;let n=v+1;}","E0102"),
            ("fn main(){let v:i32?=1;if(v){}}","E0102"),
            ("fn main(){let v:i32?=1;let n=v as i32;}","E0102"),
            ("fn main(){let v:i32?=1;v=null;}","E0104"),
            ("fn main(){let v:i32?=1;if let n=v{n=2;}}","E0104"),
            ("fn main(){let v:i32?=1;if let n=v{let n=2;}}","E0101"),
            ("fn main(){let v:i32?=1;if let n=v{}let x=n;}","E0100"),
            ("fn main(){let v:i32?=1;if let n=v{}else{let x=n;}}","E0100"),
            ("fn main(){if let n=1{}}","E0102"),
            ("fn main(){if let n=null{}}","E0102"),
            ("fn main(){let n=1??2;}","E0102"),
            ("fn main(){let v:u8?=1;let n=v??256;}","E0501"),
            ("fn main(){let v:i32?=1;let n=v??true;}","E0102"),
            ("struct A{x:i32;} fn main(){let v:A?=null;let n=v.x;}","E0102"),
            ("struct A{x:i32;} fn main(){let v:A?={};}","E0103"),
            ("fn main(){let v:u8?=1;let w:u16?=v;}","E0102"),
            ("struct A{x:i32;} struct B{x:i32;} fn main(){let v:A?=null;let w:B?=v;}","E0102"),
            ("fn f():i32{let v:i32?=1;if let n=v{return n;}} fn main(){}","E0108"),
            ("struct A{next:A?;} fn main(){}","E0102"),
            ("fn main(){let n=1==null;}","E0102"),
            ("fn main(){let v:i32?=1;let n=v==v;}","E0102"),
        ]
        for body,code in cases:
            with self.subTest(body=body): self.reject('module tests::bad_optional; '+body,code)

    def test_optional_modules(self):
        source=self.module_fixture({"main.cx":'module app; import data; fn main():i32{let value:data::Value?=data::make(true);if let v=value{return v.n;}return 1;}',"data.cx":"module data;pub struct Value{pub n:i32;} pub fn make(flag:bool):Value?{if(flag){return {n:42};}return null;}"})
        for mode in ([],["--release"]):
            executable=source.parent/("optional.exe" if os.name=="nt" else "optional")
            result=self.invoke("build",source,"-o",executable,"--format","json",*mode)
            self.envelope(result);self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)

    def test_reference_execution(self):
        programs=[
            ("fn read(x:&i32):i32{return *x;} fn main():i32{let x=42;return read(&x);}",42),
            ("fn add(x:&mut i32,n:i32){*x+=n;} fn main():i32{var x=40;add(&mut x,2);return x;}",42),
            ("fn add(x:&mut i32){*x+=1;} fn main():i32{var x=40;let r=&mut x;add(r);add(r);return x;}",42),
            ("fn read(x:&i32):i32{return *x;} fn main():i32{var x=40;let r=&x;let seen=read(r);x+=2;return x;}",42),
            ("struct Pair{a:i32;b:i32;} fn main():i32{var p=Pair{a:20,b:21};let a=&mut p.a;let b=&mut p.b;*a+=1;*b+=0;return p.a+p.b;}",42),
            ("struct Pair{a:i32;b:i32;} fn read(p:&Pair):i32{return p.a+p.b;} fn main():i32{let p=Pair{a:20,b:22};return read(&p);}",42),
            ("fn main():i32{var x=41;let first=&mut x;let second=move first;*second+=1;return x;}",42),
            ("fn main():i32{var x=41;var r=&mut x;let next=move r;*next+=1;r=&mut x;return *r;}",42),
            ("fn read(r:&i32):i32{return *r;} fn main():i32{var x=40;let m=&mut x;{let r=&*m;let a=read(r);}*m+=2;return x;}",42),
            ("fn add(r:&mut i32){*r+=1;} fn main():i32{var x=39;let r=&mut x;for(var i=0;i<3;i+=1){add(r);}return x;}",42),
            ("fn consume(r:&mut i32){*r+=1;} fn main():i32{var x=39;for(var i=0;i<3;i+=1){let r=&mut x;consume(move r);}return x;}",42),
            ("fn main():i32{let x=42;let r:&i32?=&x;if let value=r{return *value;}return 0;}",42),
            ("fn main():i32{var x=41;let r:&mut i32?=&mut x;if let value=move r{*value+=1;}return x;}",42),
            ("fn get(r:&(i32?)):i32{return *r??42;} fn main():i32{let x:i32?=null;return get(&x);}",42),
            ("const answer:i32=42;fn read(r:&i32):i32{return *r;}fn main():i32{return read(&answer);}",42),
            ("fn main():i32{var x=40;let r=&x;let alias=r;let old=*alias;x=42;return x;}",42),
            ("fn main():i32{var x=41;let m=&mut x;let child=&mut *m;*child+=1;return *m;}",42),
            ("const answer:i32=42;fn main():i32{let x=42;var r:&i32=&answer;{let alias=&x;r=alias;}return *r;}",42),
        ]
        for body,expected in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native("module refs; "+body,expected,mode=mode)

    def test_reference_rejections(self):
        cases=[
            ("fn main(){var x=1;let r=&x;let w=&mut x;*w=2;let seen=*r;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;x=2;let seen=*r;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;let seen=x;*r=2;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;let a=&mut *r;*r=2;*a=3;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;let a=&*r;*r=2;let seen=*a;}","E0202"),
            ("fn use(r:&mut i32){*r=2;}fn main(){var x=1;let r=&mut x;let child=&*r;use(move r);let seen=*child;}","E0202"),
            ("fn use(r:&mut i32){*r=2;}fn main(){var x=1;let r=&mut x;let child=&mut *r;use(move r);*child=3;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;let child=&*r;let next=move r;*next=2;let seen=*child;}","E0202"),
            ("fn main(){var x=1;let r=&x;let alias=r;x=2;let seen=*alias;}","E0202"),
            ("fn both(a:&mut i32,b:&mut i32){} fn main(){var x=1;both(&mut x,&mut x);}","E0202"),
            ("fn both(a:&mut i32,b:&mut i32){} fn main(){var x=1;let r=&mut x;both(r,r);}","E0202"),
            ("fn both(a:&mut i32,b:i32){} fn main(){var x=1;both(&mut x,x);}","E0202"),
            ("struct P{x:i32;y:i32;}fn main(){var p=P{x:1,y:2};let r=&mut p.x;p=P{x:2,y:3};*r=4;}","E0202"),
            ("fn main(){var x=1;let r=&mut x;let copy=r;}","E0205"),
            ("fn main(){var x=1;let r=&mut x;let next=move r;*r=2;}","E0201"),
            ("fn f(flag:bool){var x=1;let r=&mut x;if(flag){let next=move r;}*r=2;}fn main(){}","E0203"),
            ("fn f(flag:bool){var x=1;let r=&mut x;while(flag){let next=move r;}}fn main(){}","E0203"),
            ("fn main(){var x=1;var r=&mut x;r=move r;}","E0205"),
            ("fn main(){let x=1;let r=&mut x;}","E0104"),
            ("fn main(){var x=1;let r=&x;*r=2;}","E0104"),
            ("fn main(){let r=&42;}","E0106"),
            ("fn main(){let x=*42;}","E0102"),
            ("struct Borrowed{value:&i32?;}fn main(){}","E0204"),
            ("fn main(){var escaped:&i32?=null;{let x=1;escaped=&x;}if let r=escaped{let seen=*r;}}","E0204"),
            ("fn main(){var x=1;let r:&mut i32?=&mut x;if let value=r{*value=2;}}","E0205"),
            ("fn set(v:&mut(i32?)){*v=1;}fn main(){var tag:i32?=null;set(&mut tag);if let n=tag{var x=1;let a=&mut x;let b=&mut x;*a=2;*b=3;}}","E0202"),
        ]
        for body,code in cases:
            with self.subTest(body=body): self.reject("module bad_refs; "+body,code)
        self.reject("module deep_refs;fn inspect(x:&(&i32)){}fn main(){}","E0902","unsupported")

    def test_native_methods(self):
        prefix="module methods;struct Counter{value:i32;}fn Counter.create(n:i32):Counter{return {value:n};}fn Counter.add(self:&mut Counter,n:i32){self.value+=n;}fn Counter.get(self:&Counter):i32{return self.value;}"
        programs=[
            ("fn main():i32{var c=Counter.create(40);c.add(2);return c.get();}",42),
            ("fn main():i32{return Counter.create(42).get();}",42),
            ("fn main():i32{var c=Counter.create(40);Counter.add(&mut c,2);return Counter.get(&c);}",42),
            ("fn main():i32{var c=Counter.create(41);let r=&mut c;r.add(1);return r.get();}",42),
            ("fn Counter.increment(self:&mut Counter):i32{self.add(1);return self.get();}fn main():i32{return Counter.create(41).increment();}",42),
        ]
        for body,expected in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native(prefix+body,expected,mode=mode)

    def test_method_rejections(self):
        cases=[
            ("struct P{x:i32;}fn P.x(self:&P):i32{return self.x;}fn main(){}","E0101"),
            ("struct P{x:i32;}fn P.get(self:&i32){}fn main(){}","E0102"),
            ("struct P{x:i32;}fn P.touch(self:&mut P){self.x=2;}fn main(){let p=P{x:1};p.touch();}","E0104"),
            ("struct P{x:i32;}fn P.touch(self:&mut P){self.x=2;}fn main(){var p=P{x:1};let r=&p;r.touch();}","E0102"),
            ("struct P{x:i32;}fn P.create():P{return {x:1};}fn main(){let p=P{x:1};p.create();}","E0102"),
            ("struct P{x:i32;}fn main(){let p=P{x:1};p.x();}","E0102"),
            ("fn Missing.method(){}fn main(){}","E0111"),
        ]
        for body,code in cases:
            with self.subTest(body=body): self.reject("module bad_methods; "+body,code)

    def test_imported_methods_and_reference_privacy(self):
        dependency="module model; pub struct Counter{value:i32;}pub fn Counter.create(n:i32):Counter{return {value:n};}pub fn Counter.add(self:&mut Counter,n:i32){self.value+=n;}pub fn Counter.get(self:&Counter):i32{return self.value;}fn Counter.hidden(self:&Counter):i32{return self.value;}"
        source=self.module_fixture({"main.cx":'module app;import model as data;fn main():i32{var c=data::Counter.create(40);c.add(2);return c.get();}',"model.cx":dependency})
        for mode in ([],["--release"]):
            executable=source.parent/("methods.exe" if os.name=="nt" else "methods")
            result=self.invoke("build",source,"-o",executable,"--format","json",*mode)
            self.envelope(result);self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)
        for body,code in [
            ('fn main(){let c=data::Counter.create(1);let x=c.hidden();}',"E0111"),
            ('fn main(){let c=data::Counter.create(1);let x=data::Counter.hidden(&c);}',"E0111"),
            ('fn main(){let c=data::Counter.create(1);let p=&c;let x=p.value;}',"E0111"),
            ("fn data::Counter.extra(){}fn main(){}","E0003"),
        ]:
            with self.subTest(body=body):
                source.write_text("module app;import model as data;"+body)
                data=self.envelope(self.invoke("check",source,"--format","json"))
                self.assertEqual(data["diagnostics"][0]["code"],code)

    def test_reference_alias_matrix(self):
        places=["pair","pair.a","pair.b"]
        for left in places:
            for right in places:
                for left_mut in (False,True):
                    for right_mut in (False,True):
                        overlap=left==right or left=="pair" or right=="pair"
                        conflict=overlap and (left_mut or right_mut)
                        text="module aliases;struct Pair{a:i32;b:i32;}fn main(){var pair=Pair{a:20,b:22};let left="+("&mut " if left_mut else "&")+left+";let right="+("&mut " if right_mut else "&")+right+";let seen_left=*left;let seen_right=*right;}"
                        with self.subTest(left=left,right=right,left_mut=left_mut,right_mut=right_mut):
                            source=self.fixture(text)
                            result=self.invoke("check",source,"--format","json")
                            data=self.envelope(result)
                            if conflict:
                                self.assertEqual(data["diagnostics"][0]["code"],"E0202",data)
                                self.assertEqual(data["checks"]["ownership"],"failed")
                            else:
                                self.assertEqual(result.returncode,0,data)

    def test_method_interface_metadata(self):
        source=self.fixture("module method_metadata;pub struct Value{n:i32;}pub fn Value.get(self:&Value):i32{return self.n;}fn main():i32{return 42;}")
        executable=source.parent/("metadata.exe" if os.name=="nt" else "metadata")
        def fingerprint():
            result=self.invoke("build",source,"-o",executable,"--format","json")
            self.envelope(result);self.assertEqual(result.returncode,0,result.stderr)
            return next(json.loads(path.read_text())["public_interface_fingerprint"] for path in (WORK/".crux/compiler/cache").glob("*/metadata.json") if json.loads(path.read_text())["output"]==str(executable))
        receiver=fingerprint()
        source.write_text(source.read_text().replace("self:&Value","value:&Value").replace("self.n","value.n"))
        self.assertNotEqual(fingerprint(),receiver,"receiver role is part of the published method interface")

    def test_reference_analysis_limits(self):
        parameters=",".join(f"r{i}:&i32" for i in range(4097))
        arguments=",".join(f"r{i}" for i in range(4097))
        # No per-function reference count (the old liveness cap was 4096). A 4097-argument call
        # of reference parameters was quadratic for the dense stopgap (5200271 units, lifted,
        # D54); sp7g (D446): the sparse engine meters 208965, so it runs at the default budget.
        source=self.fixture("module ref_limits;fn target("+parameters+"){}fn forward("+parameters+"){target("+arguments+");}fn main(){}")
        # sp6k: scale limits of the shipped engine (SHIPPED_ENGINE: under CROSSCHECK the dense
        # oracle took > 60 s on many_returns alone).
        result=self.invoke("check",source,"--format","json",env=SHIPPED_ENGINE)
        self.assertEqual(result.returncode,0,self.envelope(result))
        # No loan count (the old cap was 16384 per function): 17000 borrow sites, scoped and as
        # returned reborrows.
        self.accept("module many_loans; fn main(): i32 { var x: i32 = 0;"+"{ let r: &i32 = &x; discard r; }"*17000+"return 0; }",
                    env=SHIPPED_ENGINE)
        returns="".join(f"if (c == {i}) {{ return &*a; }}" for i in range(17000))
        self.accept("module many_returns; fn f(a: &i32, c: i32): &i32 {"+returns+"return a; } fn main() {}",
                    env=SHIPPED_ENGINE)
        # No analysis step budget (the old one was 1e6, hit at 16 levels): nested loops restart
        # from their previous head, so 64 levels stay polynomial.
        nested="var x: i32 = 0; var y: i32 = 0; var r: &i32 = &x;"+"while (x > 1) { discard r; r = &y;"*64+"discard r;"+"}"*64
        self.accept("module nested_loops; fn main(): i32 {"+nested+"return 0; }",env=SHIPPED_ENGINE)

    @unittest.skipUnless(os.environ.get("CRUX_SLOW_TESTS"),"slow: its own ctest (loop-rounds)")
    def test_loop_rounds_above_old_cap(self):
        # Review finding: the loop-round cap (256) had no test. 260 links take 261+ rounds (the
        # old binary stopped with "did not converge within 256 iterations"). Cubic in N (N rounds
        # of N statements over N references): about a minute per compile in Debug, hence its own
        # ctest that runs beside conformance. 85.8M work units: over the default borrow work
        # budget (borrow-stopgap.md D54; still over after R4a.5: 90.6M units), so it runs with the
        # budget lifted. A write to y once the loan reached rN is a may-conflict: E0202 (D109).
        # sp7g (D446): the sparse engine accepts the chain in 41131 units, at the default budget;
        # the rejecting tail stays lifted (its D182 dense replay is the cubic run).
        def check(text,*lifted):
            return subprocess.run([str(COMPILER),"check",str(self.fixture(text)),"--format","json",*lifted],
                                  cwd=WORK,capture_output=True,text=True,encoding="utf-8",timeout=900)
        accepted=check(shapes.loan_chain(260))
        self.assertEqual(accepted.returncode,0,accepted.stdout[:2000])
        rejected=self.envelope(check(shapes.loan_chain(260,"y = 1;"),"--borrow-work-scale","0"))
        self.assertIn("E0202",[d["code"] for d in rejected["diagnostics"]],rejected)

    def test_nested_loop_verdicts(self):
        # Review finding: re-analysis from the previous head must not change a loop's verdict.
        # The same loop alone and nested inside 1 and 3 enclosing loops gets the same result.
        # Verdicts at the default budget: the largest (the 40-link chain in 3 loops) spends ~0.42M
        # units under the a4 engine, inside the floor (R4a.5 re-sorted D54: no longer lifted, D107).
        chain=shapes.loan_chain
        def verdict(text):
            result=self.invoke("check",self.fixture(text),"--format","json")
            return result.returncode,sorted(d["code"] for d in self.envelope(result)["diagnostics"])
        def wrapped(prefix,loop,tail,wrap):
            for _ in range(wrap):
                loop="while (flag) {"+loop+"}"
            return ("module loop_verdicts; fn use(r:&mut i32){} fn step(r:&mut i32){*r+=1;}"
                    "fn f(flag: bool) {"+prefix+loop+tail+"} fn main() {}")
        families=[[chain(40,tail,wrap) for wrap in (0,1,3)] for tail in ("","y = 1;","x = 1;")]
        for prefix,loop,tail in [
            ("var x=1;var r=&mut x;","while(flag){use(move r);if(flag){continue;}r=&mut x;}",""),
            ("var x=40;var r=&mut x;","for(var i=0;i<2;i+=1){step(move r);r=&mut x;}","*r=1;"),
            ("var x=40;var y=42;var r=&mut x;","for(var i=0;i<2;i+=1){r=&mut y;let n=*r;}","y=1;"),
            ("var x=40;var y=42;var r=&x;","while(flag){let n=*r;r=&y;}","y=1;"),
            ("var x=40;var y=42;var r=&x;","while(flag){let n=*r;r=&y;}","y=1;let m=*r;"),
            ("var x=40;var y=42;var r=&x;","while(flag){let n=*r;r=&y;}","x=1;let m=*r;"),
        ]:
            families.append([wrapped(prefix,loop,tail,wrap) for wrap in (0,1,3)])
        for alone,*nested in families:
            expected=verdict(alone)
            for text in nested:
                with self.subTest(text=text[:120]): self.assertEqual(verdict(text),expected)

    def test_liveness_work_linear(self):
        # borrow-sparse.md sp3 (D155): liveness is a backward search per symbol from its uses to
        # its defs; a loop head reached live with no def inside makes the whole loop one interval
        # without visiting it. Its block transfers stay linear in the body from loop depth 15 to
        # 60 (the old recursive walk re-walked every inner loop on each outer round: audit #4).
        # CRUX_INTERNAL_LIVENESS_WORK=1 prints the work per function before the forward pass,
        # so the line is there even when the forward pass stops at its own budget.
        def work(text,name):
            result=subprocess.run([str(COMPILER),"check",str(self.fixture(text,name)),"--format","json"],
                                  cwd=WORK,capture_output=True,text=True,encoding="utf-8",timeout=300,
                                  env=dict(os.environ,CRUX_INTERNAL_LIVENESS_WORK="1"))
            line=next((l for l in result.stderr.splitlines() if l.startswith("liveness-work f ")),None)
            self.assertIsNotNone(line,result.stderr[:2000])
            fields=dict(item.split("=") for item in line.split()[2:])
            return int(fields["instructions"]),int(fields["transfers"])
        cases={depth:shapes.liveness_depth_cases(depth) for depth in (15,60)}
        (size15,work15),(size60,work60)=(work(cases[d]["nested"],f"lw_nested_{d}") for d in (15,60))
        self.assertLessEqual(work60,3*size60)
        self.assertLessEqual(work60/work15,4.4)
        # The chain's live sets grow with depth (head k holds k links) and one link crosses one
        # back edge per pass: the a3 worklist's transfers were depth + 2 passes (21174 at 60, 23
        # x the body). Per symbol, each link's search stops at the loop it is live through.
        for depth in (15,60):
            size,transfers=work(cases[depth]["chain"],f"lw_chain_{depth}")
            with self.subTest(depth=depth): self.assertLessEqual(transfers,3*size)

    def test_forward_join_scans_linear(self):
        # The forward join reads each incoming edge's output slot directly, so the edges it scans
        # equal the graph's edge count. The scans are not on the work meter (the budget cannot
        # see a quadratic join), so this counter gates them: a wide `match` statement (one block,
        # n successors) scans O(n) edges, 4x the arms -> 4x the scans (an edge scan over the
        # predecessor's successors made it n^2: 8000 arms 265 ms -> 32000 arms 5.2 s).
        def scans(n):
            return self.forward_work(shapes.wide_match(n),f"wide_scans_{n}")["scans"]
        small,large=scans(250),scans(1000)
        self.assertLessEqual(large,5*1000)
        self.assertLessEqual(large/small,4.4)

    def forward_work(self,text,name,env=None):
        """The `forward-work g` counters (CRUX_INTERNAL_LIVENESS_WORK test hook) of body `g` in
        `text`, budget lifted: runs, steps, scans, prune_scans, end_locals, units, tables, exit_hits,
        exit_misses, revives, addressed_misses."""
        source=self.fixture("module probe; "+text+" fn main() {}",name)
        result=subprocess.run([str(COMPILER),"check",str(source),"--format","json","--borrow-work-scale","0"],
                              cwd=WORK,capture_output=True,text=True,encoding="utf-8",timeout=300,
                              env=dict(os.environ,CRUX_INTERNAL_LIVENESS_WORK="1",**(env or {})))
        self.assertEqual(result.returncode,0,result.stdout[:2000])
        line=next((l for l in result.stderr.splitlines() if l.startswith("forward-work g ")),None)
        self.assertIsNotNone(line,result.stderr[:2000])
        return {key:int(value) for key,value in (item.split("=") for item in line.split()[2:])}

    def sparse_pools(self,text,name):
        """`tables`, `regions` + `pools` (forward-work) of body `g` from one sparse (default) +
        CROSSCHECK run, budget lifted."""
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"}
        source=self.fixture("module probe; "+text+" fn main() {}",name)
        result=subprocess.run([str(COMPILER),"check",str(source),"--format","json","--borrow-work-scale","0"],
                              cwd=WORK,capture_output=True,text=True,encoding="utf-8",timeout=300,
                              env=dict(os.environ,CRUX_INTERNAL_LIVENESS_WORK="1",**env))
        self.assertEqual(result.returncode,0,result.stdout[:2000])
        line=next(l for l in result.stderr.splitlines() if l.startswith("forward-work g "))
        fields={k:int(v) for k,v in (f.split("=") for f in line.split()[2:])}
        return {key:fields[key] for key in ("tables","regions","pools")}

    def test_borrower_scans_linear(self):
        # prune visits the point's death list and the locals read or stored since the last prune
        # (borrow-sparse.md sp3), not every holder: n unused `let b_i = &a;` then n branches. A
        # set that kept every borrower scanned n x n of them (5.1 s Debug at n = 2000, 130 s at
        # 8000; units stayed linear, so the budget accepted it). The scans are on the work meter
        # and the counter gates them. live_borrowers keeps all n live through the n branches: a
        # scan of every holder at each prune was n x n there too (sp1 base: 437500 at 250).
        # sp3 at 1000: 999 / 3999 (live_borrowers: each b_i is read once, so touched adds n).
        # D425 (sp6j): the constants are the dense prune's (DENSE=1, the oracle); the sparse default
        # (index-only prune, sp6d4) scans live_borrowers 1998 / 7998 (8 per n), so it gets the
        # linear ratio + 2 x the dense constant until sp6k / sp7 measure it.
        for shape,per in ((shapes.borrowers,3),(shapes.live_borrowers,5)):
            for engine,bound in (("dense",per),("sparse",2*per)):
                env={"CRUX_INTERNAL_BORROW_DENSE":"1" if engine=="dense" else ""}
                def scans(n):
                    return self.forward_work(shape(n),f"prune_scans_{shape.__name__}_{engine}_{n}",env)["prune_scans"]
                small,large=scans(250),scans(1000)
                with self.subTest(shape=shape.__name__,engine=engine,scans=(small,large)):
                    self.assertLessEqual(large,bound*1000)
                    self.assertLessEqual(large/small,4.4)

    def test_forward_work_site_split(self):
        # sp7 per-site meter: the forward-work line splits `units` by charging site; the split
        # sums to the total (the budget and perf-gate counter are unchanged) and a loop with a
        # borrow per level charges every site class, region included (nloops2: 424..3145 at
        # 15..120); chain's loop makes no conflict query (interval 0) but walks regions.
        for name,live in (("nloops2",5),("chain",3)):
            text=shapes.scaling_probes(8)[name].replace("fn f(","fn g(").replace("fn main() {}","")
            work=self.forward_work(text,f"sites_{name}")
            sites=[work[f"site_{s}"] for s in ("other","version","edge","interval","region")]
            with self.subTest(probe=name,sites=sites,units=work["units"]):
                self.assertEqual(sum(sites),work["units"])
                self.assertTrue(all(s>0 for s in sites[:live]))
                if name=="chain": self.assertGreater(sites[4],0)
                self.assertGreater(work["site_hashcons_nodes"],0)

    def test_forward_temporaries_close(self):
        # A call temporary (`mk().get()`: an rvalue receiver) lives in the scope of its statement
        # and the scope's Close step drops it, as it does a binding. n blocks with one each leave
        # nothing behind: the locals still in the state at the body's end are the parameter.
        # Leaked, they were n + 1 (the E0301 / E0204 close checks skipped them too).
        def left(n):
            text=("struct P { v: i32; } fn mk(): P { return P { v: 1 }; } fn P.get(self: &P): i32 { return self.v; } "
                  +"fn g(c: bool) { "+"{ let x: i32 = mk().get(); } "*n+"}")
            return self.forward_work(text,f"temporaries_{n}")["end_locals"]
        for n in (1,60):
            with self.subTest(blocks=n): self.assertEqual(left(n),1)

    def scaling_units(self,name,n):
        """(borrow work units, source bytes, CPU seconds) of probe `name` at size n, budget lifted.
        A scale probe: the shipped engine, no CROSSCHECK oracle (dense, superlinear on these)."""
        source=self.fixture("module scaling; "+shapes.gated_probes(n)[name],f"scaling_{name}_{n}")
        timing=source.parent/"timings.json"
        result=self.invoke("check",source,"--timings",timing,"--format","json","--borrow-work-scale","0",
                           env=SHIPPED_ENGINE)
        self.assertEqual(result.returncode,0,result.stdout[:2000])
        data=json.loads(timing.read_text())
        # The borrow pass alone (reference_loans phase seconds), for pass_ratio below.
        self.assertIn("reference_loans",data["milliseconds"],"timings lost the borrow pass phase")
        self.last_pass_s=data["milliseconds"]["reference_loans"]/1000
        return data["counters"]["borrow_work"],len(source.read_bytes()),self.last_cpu

    def borrow_scaling(self,sizes,cpu_ratio=None,ceiling=7,pass_ratio=None):
        # D106: borrow work linear in the body. Each probe at n and 4n: units ratio <= 4.4 and
        # units / source byte <= `ceiling` (7 = D52 k at R4a.5: D144; D444: a linearity bound per
        # call, not k); with cpu_ratio, CPU time ratio too; with pass_ratio, the borrow pass's
        # own time ratio (D445: shapes whose whole compile is resolve / typecheck dominated).
        # The budget is lifted, so the old engine's superlinear shapes report their units
        # instead of E0002.
        for name,n in sizes.items():
            runs=[]
            for k in (n,4*n):
                runs.append(self.scaling_units(name,k)+(self.last_pass_s,))
            (small,_,cpu_small,pass_small),(large,size,cpu_large,pass_large)=runs
            with self.subTest(probe=name,units=(small,large),bytes=size,cpu=(cpu_small,cpu_large),
                              borrow_pass=(pass_small,pass_large)):
                self.assertLessEqual(large/small,4.4)
                self.assertLessEqual(large/size,ceiling)
                # D152: under TSan the units ratio above gates (instrumentation skews CPU by phase).
                if cpu_ratio and CPU_FACTOR==1:
                    self.assertLessEqual(cpu_large/max(cpu_small,0.05),cpu_ratio)
                if pass_ratio and CPU_FACTOR==1:
                    self.assertLessEqual(pass_large/max(pass_small,0.05),pass_ratio)

    def test_borrow_scaling(self):
        # Sizes keep the old engine under the 20 s invoke timeout (whiles 8: ~10 s Debug).
        self.borrow_scaling({"whiles":2,"seqloops":50,"discards":3,"widematch":200,"borrowers":200,
                             "partialmoves":200})
        # R4a+ sp2 (D154): interned roots / loan sets + the place index make depth linear
        # (u/B at 60 was 13.5, now 2.8); indirect / reborrows are the sp1 probes.
        self.borrow_scaling({"depth":15,"indirect":50,"reborrows":50})
        # 4n = 60, a4 u/B 99.4 / 659; largest chain 60, ~0.8 s Debug. sp3 (D155): prunes walk
        # death lists, so nloops2 / breaks prune linearly, but the dense state's whole-state work
        # stays n x n (nloops2: `active` visits every live holder per access; breaks: n exits each
        # clear and join n dead holders): pinned at 1.5 x their sp3 u/B (4.2 / 9.2) until sp6.
        # sp6k (D428): the sparse engine (sp6j) makes breaks / defers linear -> the D106 gate; base
        # (dense, 2291c06) fails every one: breaks 15 -> 60 x4 14.1, u/B at 60 nloops2 25.7, nloops3
        # 99.4, chain 659. nloops2 / chain still grow (x2 2.0 -> 2.3 per
        # doubling, 15 -> 120) and nloops3 sits at 7.06 u/B (> D144's 7), so they keep growth pins,
        # re-pinned at 1.5 x the sparse u/B at 60 (4.0 / 7.06 / 6.17; were 1.5 x the a4 / sp3 values).
        self.borrow_scaling({"breaks":15,"defers":50})
        # sp7 slice 4 (D431): a cut dovetail attempt pays its cap, not its whole lump, so nloops2
        # is linear (30 -> 120: 4.07; main 4.74, 15 -> 60 passes on main at 4.33, hence 30).
        # repoint (D442) is linear with it too (4.05; pre-D431 4.87): the evidence that the D433
        # loan-liveness seam is not needed, pinned.
        self.borrow_scaling({"nloops2":30,"repoint":30})
        # sp7 slice 4b (D432): escape / permit misses fold the region DAG (one memo entry per
        # region) instead of scanning each store's materialized set, so chain is linear (30 ->
        # 120: 3.84, region units 215 -> 845; main 4.87, region 834 -> 8860).
        self.borrow_scaling({"chain":30})
        # sp7 slice 3b (D441 / D444): nloops3 is linear (units 4n/n ~3.97, u/B 6.58 -> 7.10 at
        # 15 -> 120 measured at sp7f, constant only); its growth pin becomes the D106 gate with a
        # u/B ceiling of 8 (1.13 x 7.10). Base (dense, 2291c06): u/B 99.4 at 60 -> fails.
        self.borrow_scaling({"nloops3":15},ceiling=8)

    def test_sparse_retains_linear(self):
        # R4a+ sp6e4 (D165): the sparse engine retains one Held per value (its RefSet handle, 1
        # unit), not one per reference: chain / depth units at 4n / n were 4.57 / 4.60 (sp6e3c),
        # 4.17 / 3.88 with it.
        sparse={}
        for name in ("chain","depth"):
            def units(n):
                probe=shapes.scaling_probes(n)[name].replace("fn main() {}","").replace("fn f(","fn g(")
                return self.forward_work(probe,f"retains_{name}_{n}",env=sparse)["units"]
            small,large=units(15),units(60)
            with self.subTest(shape=name,units=(small,large)):
                self.assertLessEqual(large/small,4.4)

    def test_partial_move_bookkeeping_bounded(self):
        # R4a.8 security review (docs/audits/2026-11-20-r4a-borrow-security.md #1). Each access
        # scanned every moved field of its local, off the work meter: 2000 fields moved then read
        # took ~10 s Debug (D87 bound). Lookups now: well under a second.
        source=self.fixture("module bookkeeping; "+shapes.partial_moves(2000)+" fn main() {}","bookkeeping")
        result=self.invoke("check",source,"--format","json")
        self.assertEqual(result.returncode,0,result.stdout[:2000])
        self.assertLess(self.last_cpu,4.0*CPU_FACTOR)
        # Moves in reverse field order shift the sorted moved-field list on every insert: that
        # shift is charged, so a huge reverse-order body meets the work budget (E0002) quickly
        # instead of spending unmetered time.
        reverse=shapes.partial_moves(4000,order=range(3998,-1,-1))
        data=self.reject("module bookkeeping_reverse; "+reverse+" fn main() {}","E0002")
        self.assertIn("work budget",data["diagnostics"][0]["message"])
        self.assertLess(self.last_cpu,10.0*CPU_FACTOR)
        # The same body at n = 400 is far under the budget and accepted.
        self.accept("module bookkeeping_small; "+shapes.partial_moves(400,order=range(398,-1,-1))+" fn main() {}")

    def test_chain_pools_n_log_n(self):
        # sp7g (D448, D443 follow-up): chain's id / loan / place pools grow n log n (materialize's
        # prefix LoanSets share Patricia paths, not whole sets): 30 / 60 / 120 / 240 = 877 / 1829 /
        # 4301 / 9983 (4n/n 4.90 / 5.46) while units stay linear (3.84 / 4.01). Gate: 4n/n <=
        # 4.4 x log2(4n) / log2(n) (= 5.89 at 60), so a linear-per-step blowup (n^2) fails.
        def pools(n):
            probe=shapes.scaling_probes(n)["chain"].replace("fn main() {}","").replace("fn f(","fn g(")
            return self.forward_work(probe,f"pools_chain_{n}")["pools"]
        small,large=pools(60),pools(240)
        with self.subTest(pools=(small,large)):
            self.assertLessEqual(large/small,4.4*math.log2(240)/math.log2(60))

    def test_borrow_tables_bounded(self):
        # R4a+ sp2 security (borrow-sparse.md Notes sp2): the interned id / loan-set pools (nodes +
        # union / difference memo entries) and the place index grow only through charged work, so
        # their size (forward-work `tables`) is at most 2 x the body's work units (a memo miss is
        # one unit and adds one entry and at most one node): under the default budget that is
        # O(source). They belong to the body's checker: a later body starts from empty tables,
        # so `g` after 8 copies of itself reports about its own size, not 9 x.
        for name,n in (("indirect",200),("reborrows",200),("nloops2",30),("breaks",30),("defers",60),
                       ("borrowers",200),("chain",30)):
            probe=shapes.scaling_probes(n)[name]
            work=self.forward_work(probe.replace("fn main() {}","").replace("fn f(","fn g("),f"tables_{name}")
            with self.subTest(probe=name,tables=work["tables"],units=work["units"]):
                self.assertGreater(work["tables"],0)
                self.assertLessEqual(work["tables"],2*work["units"])
        body="var x: i32 = 0; let r0: &mut i32 = &mut x; "+"".join(
            f"let r{i}: &mut i32 = &mut *r{i-1}; " for i in range(1,100))+"*r99 = 1;"
        alone=self.forward_work("fn g() { "+body+" }","tables_alone")
        before="".join(shapes.indirect(100+10*k).replace("fn g()",f"fn h{k}()")+" " for k in range(8))
        after=self.forward_work(before+"fn g() { "+body+" }","tables_after")
        # Ids are symbol numbers, so the tries' shapes (not their growth) shift with the bodies before;
        # kept tables would add the 8 earlier (different, so not shared by interning) bodies' nodes.
        with self.subTest(alone=alone,after=after):
            self.assertLess(after["tables"],2*alone["tables"])
            self.assertLessEqual(after["tables"],2*after["units"])
        # sp6d5 exit memo (D185): the sparse engine's (loop, canonical exit point) -> dead plain
        # holders map is in `tables`, one entry per charged miss, and belongs to the body: breaks(30)
        # (30 breaks + the loop condition share one c) misses once; after 8 other breaks bodies (their
        # (loop, point) keys collide with g's) g still misses once (a kept memo would hit).
        sparse={}
        # sp6e2: the sparse engine's loan-region table (RefSet handles) is charged and in `tables` too:
        # its footprint (`regions`) is non-zero, at most the units, and on top of the run's own id /
        # loan / place pools (`forward-work pools=`, read at the same moment), so dropping
        # it from `tables` fails here. D420 (sp6i): compared with the run's own pools, not the dense
        # run's tables: since sp6g3b's shared pools + dovetail the sparse pools can be smaller than
        # dense's (nloops2(30): sparse tables 500 < dense 464 + regions 90), not a growth bug.
        # D421 (sp6i slice 2): the sparse tables are at most 4 x the dense run's on the same body
        # (measured: indirect 2.42, reborrows 1.54, nloops2 1.08, borrowers 2.98), so a sparse
        # table that grows faster than dense's (nloops3(30) before shared phis: 7.27) fails here.
        # sp7 slice 4b (D432): chain's fold entries (escape / permit memo, one per charged region
        # visit) are in `tables` too, so chain(30) joins the bounds.
        for name,n in (("indirect",200),("reborrows",200),("nloops2",30),("borrowers",200),("chain",30)):
            probe=shapes.scaling_probes(n)[name].replace("fn main() {}","").replace("fn f(","fn g(")
            work=self.forward_work(probe,f"regions_{name}",sparse)
            dense=self.forward_work(probe,f"regions_dense_{name}",{"CRUX_INTERNAL_BORROW_DENSE":"1"})
            pools=self.sparse_pools(probe,f"regions_pools_{name}")
            with self.subTest(sparse=name,work=work,dense_tables=dense["tables"],pools=pools):
                self.assertLessEqual(work["tables"],2*work["units"])
                self.assertGreater(work["regions"],0)
                self.assertLessEqual(work["regions"],work["units"])
                self.assertEqual(dense["regions"],0)
                self.assertGreater(pools["pools"],0)
                self.assertGreaterEqual(pools["tables"],pools["pools"]+pools["regions"])
                self.assertLessEqual(work["tables"],4*dense["tables"])
        alone=self.forward_work(shapes.breaks(30),"memo_alone",sparse)
        before="".join(shapes.breaks(20+k).replace("fn g(",f"fn h{k}(")+" " for k in range(8))
        after=self.forward_work(before+shapes.breaks(30),"memo_after",sparse)
        for work in (alone,after):
            with self.subTest(memo=work):
                self.assertEqual((work["exit_misses"],work["exit_hits"]),(1,61))
                self.assertLessEqual(work["tables"],2*work["units"])
        self.assertLess(after["tables"],2*alone["tables"])

    def test_exit_memo_scans_linear(self):
        # sp6d5 (D185): each break of breaks(n) (n holders live around the loop) leaves it at one
        # canonical point, so the n plain holders are walked once (memo miss) and every other
        # exit costs 1: prune_scans 2160 -> 391 at 30, linear in n (was n^2: 7920 at 60).
        sparse={}
        small,large=(self.forward_work(shapes.breaks(n),f"memo_scans_{n}",sparse)["prune_scans"] for n in (30,60))
        self.assertLessEqual(small,400)
        self.assertLessEqual(large/small,2.2)

    def test_borrow_stage_at_depth_limits(self):
        # R4a.8 security review (#2): the borrow engine (CFG build, liveness, loan worklist)
        # recurses per nesting level under the parser's stack-derived guards. At every depth around
        # the 8 MiB stack's limit (19 levels here, 680 at 256 MiB) each shape is accepted or
        # refused with E0002, never a stack overflow, with loans live at every level.
        small={"CRUX_INTERNAL_STACK_SIZE":str(8<<20)}
        shapes={
            "if":lambda n:"fn f(c: bool) { var x: i32 = 1; "+"if (c) { let r: &mut i32 = &mut x; *r = 1; "*n+"} "*n+"}",
            "while":lambda n:"fn f(c: bool) { var x: i32 = 1; "+"while (c) { let r: &i32 = &x; discard *r; "*n+"} "*n+"}",
            "expr":lambda n:"fn f(r: &i32): i32 { return "+"(*r + "*n+"1"+")"*n+"; }",
            "result":lambda n:("enum E { bad, } fn g(): Result<i32, E> { return ok(1); } fn f(c: bool) { let q = g(); "
                               +"if (c) { let p = &q; "*n+"} "*n+"discard q; }"),
        }
        for name,shape in shapes.items():
            seen=set()
            for n in range(10,31):
                source=self.fixture(f"module depth_{name}; "+shape(n)+" fn main() {}",f"depth_{name}_{n}")
                result=self.invoke("check",source,"--format","json",env=small)
                data=self.envelope(result)
                codes=[d["code"] for d in data["diagnostics"]]
                with self.subTest(shape=name,depth=n,codes=codes):
                    self.assertIn(data["status"],("success","error"))
                    self.assertIn(codes,([],["E0002"]))
                    seen.add(data["status"])
            self.assertEqual(seen,{"success","error"},name)

    @unittest.skipUnless(os.environ.get("CRUX_SLOW_TESTS"),"slow: its own ctest (borrow-scaling)")
    def test_borrow_scaling_slow(self):
        # S1 sizes (borrow-stopgap.md Notes S1), Release CPU ratio <= 6 (D106).
        self.borrow_scaling({"whiles":40,"seqloops":1000,"discards":15},cpu_ratio=6)
        # No CPU ratio: the whole-compile time of a 8000-arm match is dominated by resolve and
        # typecheck (500 ms -> 5.8 s for 8000 -> 32000 arms, not the borrow pass: reference_loans
        # 332 -> 1333 ms), so the join is gated by units + test_forward_join_scans_linear.
        # sp7g (D445): the borrow pass's own time (reference_loans phase) ratio <= 6 instead.
        self.borrow_scaling({"widematch":2000},pass_ratio=6)
        # Old prune scan: 5.1 s Debug at n = 2000, 130 s at 8000 (CPU ratio ~25 per 4x).
        self.borrow_scaling({"borrowers":1000},cpu_ratio=6)
        # R4a.8 security review: the old moved-field scans took 1.7 s Debug at n = 1000, 51 s at
        # 4000 (units linear: the scans were off the meter). No CPU ratio, as widematch: the
        # whole-compile time of a 4000-field struct is dominated by resolve and typecheck (field
        # init / access by name: 43 -> 419 ms Release for 1000 -> 4000, ROADMAP R4 hardening debt;
        # reference_loans 13.5 -> 63.5 ms), so the scans are gated by units +
        # test_partial_move_bookkeeping_bounded (old binary: invoke timeout). sp7g: borrow pass
        # time ratio <= 6, like widematch.
        self.borrow_scaling({"partialmoves":1000},pass_ratio=6)
        # 4n = 120, a4 u/B 85.1 / 243.8 / 2515 / 25.2 (doublings 3.3 / 2.4 / 3.8 / 1.9 at 60 ->
        # 120); largest chain 120, ~7 s Debug. sp7g: CPU ratio <= 6 on every slow shape.
        self.borrow_scaling({"indirect":200,"reborrows":200},cpu_ratio=6)
        # sp3 u/B at 120: nloops2 5.5, breaks 15.1 (pins 1.5 x, see test_borrow_scaling). depth
        # 7.1 (30 -> 120: 4.81): store / retain now charge each reference they visit (D155), and
        # r holds one reference per level's loan, so depth's real n x n work is on the meter
        # (Debug wall 120 / 240 / 480: 0.06 / 0.15 / 0.40 s); sparse regions (sp6) take it back.
        # sp6k (D428): depth / breaks / defers linear under the sparse engine (30 -> 120: 3.95 / 4.02,
        # defers 50 -> 200: 3.86); nloops2 / nloops3 / chain re-pinned at 1.5 x the sparse u/B at 120
        # (4.41 / 7.08 / 7.25).
        self.borrow_scaling({"depth":30,"breaks":30,"defers":200},cpu_ratio=6)
        # sp7 slice 4 (D431): nloops2 linear (see test_borrow_scaling), Release CPU ratio <= 6.
        self.borrow_scaling({"nloops2":60,"repoint":60},cpu_ratio=6)
        # sp7 slice 4b (D432): chain linear (60 -> 240: 4.01), Release CPU ratio <= 6.
        self.borrow_scaling({"chain":60},cpu_ratio=6)
        # sp7 slice 3b (D444): nloops3 linear (see test_borrow_scaling), Release CPU ratio <= 6.
        self.borrow_scaling({"nloops3":30},cpu_ratio=6,ceiling=8)

    def test_borrow_work_counter(self):
        # Borrow stopgap S1 (borrow-stopgap.md): the timings counter `borrow_work` is
        # deterministic (the S2 budget compares it, so every host must reach the same verdict)
        # and grows linearly with straight-line code.
        def work(text,name):
            source=self.fixture(text,name)
            timing=source.parent/"timings.json"
            result=self.invoke("check",source,"--timings",timing,"--format","json")
            self.assertEqual(result.returncode,0,result.stdout[:2000])
            return json.loads(timing.read_text())["counters"]["borrow_work"]
        def lets(n):
            return ("module work; fn f(): i32 { var x: i32 = 0; "
                    +"".join(f"let a{i}: &i32 = &x; let b{i}: i32 = *a{i} + 1; " for i in range(n))
                    +"return x; } fn main() {}")
        once,again=work(lets(200),"work_a"),work(lets(200),"work_b")
        self.assertGreater(once,0)
        self.assertEqual(once,again)
        double=work(lets(400),"work_c")
        self.assertGreater(double,1.8*once)
        self.assertLess(double,2.2*once)

    def test_borrow_work_budget(self):
        # Borrow stopgap S2 (borrow-stopgap.md, D52-D54, D87): a body whose borrow analysis passes
        # max(F, k x source bytes) work units is refused with E0002 naming it, within a CPU bound
        # (Debug <= 10 s, D87).
        # --borrow-work-scale N multiplies the budget, 0 lifts it (a user cutoff, not a cap).
        # D409: the sparse engine fits the 240-link loan chain (~186K units), so under
        # the sparse default (DENSE unset) it is accepted, not refused. sp7g (D446): the
        # 480-level nested loops chain is linear now (sp7 slices 3b-4b: 157988 units, 3% of the
        # 5.2M floor; sp6e4 4.67M), so it is an accept pin under SPARSE. Every case keeps a CPU
        # cap: D87 10 s, except DENSE=1 nested loops (7-13 s Debug to refuse): a new DENSE-only 20 s
        # cap (the D181 15 s cap is gone, borrow-stopgap.md; no ctest runs DENSE).
        sparse=not os.environ.get("CRUX_INTERNAL_BORROW_DENSE")  # sp6j: sparse is the default
        for name,(function,text) in shapes.budget_cases().items():
            with self.subTest(case=name):
                text="module budget; "+text+" fn main() {}"
                cap=10 if sparse or name!="nested loops" else 20
                if sparse and name in ("loan chain","nested loops"):
                    self.accept(text)
                    self.assertLess(self.last_cpu,cap*CPU_FACTOR,name)
                    continue
                data=self.reject(text,"E0002")
                self.assertLess(self.last_cpu,cap*CPU_FACTOR,name)
                messages=[d["message"] for d in data["diagnostics"] if d["code"]=="E0002"]
                self.assertEqual(len(messages),1,messages)
                self.assertRegex(messages[0],
                                 rf"^borrow analysis of '{function}' exceeds its work budget "
                                 r"\(\d+ > \d+ for \d+ source bytes\); split the function or pass "
                                 r"--borrow-work-scale 0$")
                self.assertEqual(data["checks"]["ownership"],"failed")
        # Just over the floor (820 live borrowers, ~6.2M units): refused at the default, accepted
        # with the budget doubled or lifted. 720 (~4.8M) fit the default. sp3: was 260 / 240
        # nested borrows, which prune now keeps linear (196K units at 300).
        over="module budget_small; "+shapes.live_borrowers(820)+" fn main() {}"
        source=self.fixture(over,"budget_small")
        def check(*extra):
            return self.envelope(self.invoke("check",source,"--format","json",*extra))
        refused=check()
        self.assertEqual([d["code"] for d in refused["diagnostics"]],["E0002"],refused)
        for scale in ("0","2"):
            with self.subTest(scale=scale):
                self.assertEqual(check("--borrow-work-scale",scale)["status"],"success")
        self.assertEqual(check("--borrow-work-scale","1")["status"],"error")
        self.accept("module budget_fits; "+shapes.live_borrowers(720)+" fn main() {}")
        # The budget is per body: two bodies of 720 (~9.5M units together) each fit on their own.
        split=" ".join(shapes.live_borrowers(720).replace("fn g(",f"fn g{i}(",1) for i in range(2))
        self.accept("module budget_split; "+split+" fn main() {}")
        for bad in ("x","-1","1.5",""):
            with self.subTest(flag=bad):
                result=self.envelope(self.invoke("check",source,"--format","json","--borrow-work-scale",bad))
                self.assertIn("E0005",[d["code"] for d in result["diagnostics"]],result)

    def check_borrow_work_ceiling(self, n, min_bytes):
        text="module budget_ceiling; "+shapes.live_borrowers(n)+" fn main() {}"
        self.assertGreater(len(text),min_bytes)
        data=self.reject(text,"E0002")
        self.assertLess(self.last_cpu,10*CPU_FACTOR)
        messages=[d["message"] for d in data["diagnostics"] if d["code"]=="E0002"]
        self.assertEqual(len(messages),1,messages)
        match=re.search(r"\((\d+) > (\d+) for (\d+) source bytes\)",messages[0])
        self.assertIsNotNone(match,messages[0])
        units,budget,nbytes=(int(g) for g in match.groups())
        self.assertEqual(budget,8_000_000)
        self.assertGreater(32*nbytes,budget)
        self.assertLess(units,budget+budget//100)

    def test_borrow_work_ceiling(self):
        # D449 (sp8, D87 DoS bound) fast pin: the smallest body the ceiling caps (32 x 266 KB =
        # 8.5M > 8M; live borrowers, n = 5600) refuses at 8M, not k x bytes. ~3 s Debug: the
        # refusal spends the whole ceiling at any size; the 1 MB case is test_borrow_work_ceiling_slow.
        self.check_borrow_work_ceiling(5600,260_000)

    @unittest.skipUnless(os.environ.get("CRUX_SLOW_TESTS"),"slow: its own ctest (borrow-scaling)")
    def test_borrow_work_ceiling_slow(self):
        # D449: a 1 MB superlinear body (n = 21000) is refused at the 8M ceiling, not k x bytes
        # (32 x 1.03 MB = 33M, ~12 s Debug before the cap), within D87's 10 s Debug CPU.
        self.check_borrow_work_ceiling(21000,1_000_000)

    def test_borrow_work_scale_joins_noop_key(self):
        # D53: --borrow-work-scale joins the input-manifest context, so a build accepted with the
        # budget lifted must not turn a later default build into a no-op that skips the refusal.
        source=self.fixture("module budget_noop; "+shapes.live_borrowers(820)+" fn main(): i32 { return 7; }","budget_noop")
        exe=".exe" if os.name=="nt" else ""
        output=source.parent/("budget"+exe)
        timing=source.parent/"timings.json"
        def build(*extra):
            return subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--timings",str(timing),
                                   "--format","json",*extra],cwd=WORK,capture_output=True,text=True,
                                  encoding="utf-8",timeout=120)
        lifted=build("--borrow-work-scale","0")
        self.assertEqual(lifted.returncode,0,lifted.stdout[:2000])
        hit=build("--borrow-work-scale","0")
        self.assertEqual(hit.returncode,0,hit.stdout[:2000])
        self.assertTrue(json.loads(timing.read_text())["cache_hit"])
        default=self.envelope(build())
        self.assertEqual([d["code"] for d in default["diagnostics"]],["E0002"],default)

    def test_reference_control_flow(self):
        positives=[
            "fn step(r:&mut i32){*r+=1;}fn main():i32{var x=40;var r=&mut x;for(var i=0;i<2;i+=1){step(move r);r=&mut x;}return x;}",
            "fn main():i32{var x=40;let r=&x;if(x>0){let n=*r;}x=42;return x;}",
            "fn main():i32{var x=40;var y=42;var r=&mut x;for(var i=0;i<2;i+=1){r=&mut y;let n=*r;}return y;}",
            "fn use(r:&mut i32):i32{*r+=1;return *r;}fn sum(a:i32,b:i32):i32{return a+b;}fn main():i32{var x=20;return sum(use(&mut x),x);}",
            "fn use(r:&mut i32):i32{*r+=1;return *r;}fn sum(a:i32,b:i32):i32{return a+b;}fn main():i32{var x=20;let r=&mut x;return sum(use(r),x);}",
            "fn read(r:&i32):i32{return *r;}fn sum(a:i32,b:&mut i32):i32{*b+=1;return a+*b;}fn main():i32{var x=20;let r=&x;return sum(read(r),&mut x)+1;}",
            "fn read(r:&i32):i32{return *r;}fn main():i32{var x=41;let r=&mut x;*r=read(&*r)+1;return x;}",
        ]
        for body in positives:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native("module ref_flow;"+body,42,mode=mode)
        cases=[
            ("fn use(r:&mut i32){}fn f(flag:bool){var x=1;var r=&mut x;while(flag){use(move r);if(flag){continue;}r=&mut x;}}fn main(){}","E0203"),
            ("fn f(flag:bool){var x=1;var r=&mut x;while(flag){let child=&mut *r;r=move child;}}fn main(){}","E0902"),
        ]
        for body,code in cases:
            self.reject("module ref_flow;"+body,code,"unsupported" if code=="E0902" else "error")

    def test_conflict_messages(self):
        self.check_conflict_messages()

    def test_sparse_h_side_replay(self):
        # R4a+ sp6f1 (D414): under the sparse engine phase 2 asks the H query (permit unions per
        # region, no certain / may set) and a hit replays the explicit query on the same step
        # state, which raises the exact diagnostic. CROSSCHECK compares H with the explicit set
        # at every query (E9000 on a difference). The borrow log's "replay" field is the sparse
        # engine's own first error (before check_body's whole-body dense replay, D182): it must
        # be the dense diagnostic (code + span), so the step replay, not D182, produced it.
        log=RUN/"h_side_log"
        log.mkdir()
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
             "CRUX_INTERNAL_BORROW_LOG":str(log)}
        self.check_conflict_messages(env)
        # A certain conflict no rest fact precedes (the read of x leaves r's loan intact).
        text="module conflicts; fn f() { var x: i32 = 1; let r: &mut i32 = &mut x; discard x; *r = 2; } fn main() {}"
        data=self.reject(text,"E0202","error",env)
        self.assertEqual([d["message"] for d in data["diagnostics"]],
                         [f"access conflicts with exclusive loan at 1:{text.index('&mut x')+1}"])
        rows=[json.loads(line) for path in log.glob("*.jsonl") for line in path.read_text().splitlines()]
        rejects=[row for row in rows if row["verdict"]=="reject"]
        self.assertEqual(len(rejects),4,rows)
        same=[row for row in rejects if (row["replay"]["code"],row["replay"]["span"])==(row["code"],row["span"])]
        # The table's certain case (x = 2 while r is live, then discard r): phase 1 runs with the
        # access checks off and meets the rest-fact E0205 at `discard r` first (D161, monotone,
        # real); D182's dense replay reports the conflict.
        self.assertEqual(len(same),3,rejects)
        self.assertEqual([row["replay"]["code"] for row in rejects if row not in same],["E0205"])

    def test_sparse_escape_summaries(self):
        # R4a+ sp6f2: under the sparse engine the store / match / defer checks read a frozen
        # per-region escape summary (deepest root scope, temporary resource / root flags); a hit
        # replays the per-reference scan, which raises the exact diagnostic. CROSSCHECK compares
        # every summary with the per-reference scan (E9000 on a difference). The log's "replay"
        # field is the sparse engine's own first error: it must equal the dense code + span.
        log=RUN/"escape_log"
        log.mkdir()
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
             "CRUX_INTERNAL_BORROW_LOG":str(log)}
        cases=[
            # store: a reference escapes its source storage's scope
            ("store","fn main(){var escaped:&i32?=null;{let x=1;escaped=&x;}if let r=escaped{let seen=*r;}}",
             "E0204","error"),
            # store through a cyclic region: the inner loop-head phi of t (self-sub) holds &b
            ("store_cycle","fn f(c:bool){let a=1;var out:&i32=&a;while(c){let b=2;var t:&i32=&b;"
             "while(c){let u=t;t=u;}out=t;}discard out;} fn main(){}","E0204","error"),
            # store: retaining a loan into an owning temporary (E0902 site)
            ("store_temp","struct Item{value:i32;} fn main(){let r=&(new Item{value:1}).value;let n=*r;}",
             "E0902","unsupported"),
            # match result borrowing an arm-local payload
            ("match","enum E{data{n:i32},}fn get(e:&E):&i32{let local=E.data{n:1};"
             "return match &local{.data{n}=>n,};}fn main(){}","E0204","error"),
            # return: the reference borrows from an input other than the `from` one
            ("return","fn get(a:&i32,b:&i32):&i32 from a{return b;} fn main(){}","E0204","error"),
            # defer capturing a loan into a temporary resource (E0902 site)
            ("defer","struct Item{value:i32;} fn inspect(x:&i32){} fn main(){defer inspect(&(new Item{value:1}).value);}",
             "E0902","unsupported"),
        ]
        for name,body,code,status in cases:
            with self.subTest(case=name):
                self.reject("module escapes; "+body,code,status,env)
        rows=[json.loads(line) for path in log.glob("*.jsonl") for line in path.read_text().splitlines()]
        rejects=[row for row in rows if row["verdict"]=="reject"]
        self.assertEqual(len(rejects),len(cases),rows)
        for row in rejects:
            self.assertEqual((row["replay"]["code"],row["replay"]["span"]),(row["code"],row["span"]),row)
        # Accepts: summaries of loop-carried (cyclic) regions whose loans all outlive the target.
        self.accept("module escapes_ok; fn f(c:bool){let a=1;var out:&i32=&a;var t:&i32=&a;"
                    "while(c){let u=t;t=u;out=t;}discard out;} fn main(){}",env)

    def test_sparse_c_side(self):
        # R4a+ sp6g1: CROSSCHECK runs the C query (candidate loans on the place's root -> base
        # regions of the loan or a child loan -> up the region edges -> a holder's region, exact
        # permits check) at every sparse access and compares it with the explicit conflicting
        # set (E9000 on a difference). Each reject below needs C to find the live loan through
        # one path: a direct base, a child reborrow, a loop-head phi, a defer argument.
        # sp6g2: child edges are direct parents only, so a grandchild needs the BFS closure;
        # C also answers the scope-close outliving query (H == C at every close); in the close
        # cases the store check raises E0204 first, so both sides find nothing at the close.
        # CROSSCHECK also asserts C's set is non-empty exactly when H hits, so a stubbed C
        # (returning nothing) fails every reject here (Notes sp6g2).
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
             "CRUX_INTERNAL_CLOSE_CHECK":"1"}
        rejects=[
            ("direct","fn f(){var x=1;let r=&mut x;x=2;*r=3;}fn main(){}","E0202"),
            ("child","fn f(){var x=1;let r=&mut x;let c=&mut *r;x=2;*c=3;}fn main(){}","E0202"),
            ("grandchild","fn f(){var x=1;let r=&mut x;let c=&mut *r;let g=&mut *c;x=2;*g=3;}"
             "fn main(){}","E0202"),
            ("phi","fn f(c:bool){var x=1;var y=1;var r=&mut y;while(c){r=&mut x;}x=2;*r=3;}fn main(){}",
             "E0202"),
            ("defer","fn use(r:&mut i32){}fn f(){var x=1;defer use(&mut x);x=2;}fn main(){}","E0202"),
            ("close","fn f(){let y=1;var r=&y;{let x=2;r=&x;}let z=*r;}fn main(){}","E0204"),
            ("close_child","fn f(){let y=1;var r=&y;{let x=2;let a=&x;r=&*a;}let z=*r;}fn main(){}",
             "E0204"),
            # sp6g3 (model_s1463 / model_s10685 reduced): sparse phase 2 closes a sibling scope at
            # the escaped local's depth with the back-edge loan already live, before the store
            # that raises E0204; CLOSE_CHECK's scan took it for a skipped close (E9000).
            ("close_sibling_branch","fn f(c:bool){let y=1;var r=&y;while(c){if(c){let z=*r;}"
             "else{let w=1;r=&w;}}}fn main(){}","E0204"),
            ("close_sibling_loop","fn f(c:bool){var n=1;var r=&n;while(c){if(c){}while(c){let v=1;"
             "let z=*r;r=&v;}}}fn main(){}","E0204"),
        ]
        for name,body,code in rejects:
            with self.subTest(case=name):
                self.reject("module c_side; "+body,code,"error",env)
        # sp6g2b: FAULT=close lets the store escape (no store E0204), so the close itself meets
        # the live outliving loan: close H == C compared on a non-null loan (a stubbed close C
        # returning null -> E9000 here). The close E0204 is the sparse engine's own; the dense
        # replay reports the store's, so the verdict code is E0204 either way.
        for name,body,code in rejects[5:7]:
            with self.subTest(case=name+"_fault"):
                self.reject("module c_side; "+body,code,"error",
                            env|{"CRUX_INTERNAL_BORROW_SPARSE_FAULT":"close"})
        self.accept("module c_side_ok; fn f(c:bool){var x=1;var r=&mut x;while(c){let s=&mut *r;*s=2;}"
                    "*r=3;x=4;}fn main(){}",env)

    def test_sparse_holder_index_fault(self):
        # R4a+ sp6g3 (sp6g2b review): CRUX_INTERNAL_BORROW_SPARSE_FAULT=note_<site> drops the
        # region -> holders index notes of one call site, so CROSSCHECK's index completeness
        # check raises E9000 at the first C query that meets the unlisted live holder. Without
        # the fault each program is a plain E0202. field / reinstate / join_deferred: no user
        # shape found that reaches them with a live holder (hardening-debt.md sp6g3).
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"}
        cases=[
            ("store","fn f(){var x=1;let r=&mut x;x=2;*r=3;}"),
            ("join_local","fn f(c:bool){var x=1;var y=1;var r=&mut y;while(c){r=&mut x;}x=2;*r=3;}"),
            ("defer","fn use(r:&mut i32){}fn f(){var x=1;defer use(&mut x);x=2;}"),
            ("retain","fn g(p:&i32,q:&mut i32){}fn f(){var x=1;g(&x,&mut x);}"),
        ]
        for site,body in cases:
            with self.subTest(site=site):
                text="module holder_index; "+body+" fn main(){}"
                self.reject(text,"E0202","error",env)
                data=self.reject(text,"E9000","error",
                                 env|{"CRUX_INTERNAL_BORROW_SPARSE_FAULT":"note_"+site})
                self.assertIn("missing from the region holders index",
                              data["diagnostics"][0]["message"])

    def test_sparse_permits_hook(self):
        # R4a+ sp6g3b: CROSSCHECK's I7 hook checks each new reference's permits against the
        # child-loan graph (every permit = its own loan or an ancestor). FAULT=edges records no
        # edge, so the first reference taken through another one raises E9000; without the
        # fault the same programs check clean (the dovetail answer == H == C at every query).
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
             "CRUX_INTERNAL_CLOSE_CHECK":"1"}
        cases=[
            ("child","fn f(){var x=1;let r=&mut x;let c=&mut *r;*c=3;}"),
            ("loop","fn f(c:bool){var x=1;var r=&mut x;while(c){let s=&mut *r;*s=2;}*r=3;}"),
        ]
        for name,body in cases:
            with self.subTest(case=name):
                text="module permits_hook; "+body+" fn main(){}"
                self.accept(text,env)
                data=self.reject(text,"E9000","error",env|{"CRUX_INTERNAL_BORROW_SPARSE_FAULT":"edges"})
                self.assertIn("I7 permits",data["diagnostics"][0]["message"])

    def test_sparse_permit_fold_fault(self):
        # R4a+ sp7g (sp7f review should): FAULT=permit_fold adds a bogus id to each permits_of
        # fold miss, so CROSSCHECK's fold == per-reference scan compare raises E9000 (the check
        # can fire); the same program checks clean without the fault.
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"}
        text="module permit_fold; "+shapes.gated_probes(15)["repoint"]
        self.accept(text,env)
        data=self.reject(text,"E9000","error",env|{"CRUX_INTERNAL_BORROW_SPARSE_FAULT":"permit_fold"})
        self.assertIn("permit fold differs",data["diagnostics"][0]["message"])

    def sparse_work_line(self,text,name):
        """The `forward-work` fields of body `g` (sparse default + CROSSCHECK), as ints."""
        source=self.fixture(text,name)
        env={"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
             "CRUX_INTERNAL_LIVENESS_WORK":"1"}
        result=self.invoke("check",source,env=env)
        self.assertEqual(result.returncode,0,result.stderr[:1500])
        line=next(l for l in result.stderr.splitlines() if l.startswith("forward-work g "))
        return {k:int(v) for k,v in (f.split("=") for f in line.split()[2:])}

    def test_sparse_dovetail(self):
        # R4a+ sp6h (sp6g3b review nit): pins the H / C dovetail. An access whose only overlapping
        # loan is dead, beside 60 live borrowers of another root: H (scan every holder) is cut
        # at the first cap, C (no live candidate) decides; the cut attempt's units stay charged
        # (dovetail_cut_units = meter deltas). A lone access: H decides at once, nothing cut.
        c_first=("module dovetail; fn g(c: bool) { var a: i32 = 0; var x: i32 = 0; "
                 "let r: &i32 = &x; discard r; "+"".join(f"let b{i}: &i32 = &a; " for i in range(60))
                 +"x = 1; x = 2; "+"".join(f"discard b{i}; " for i in range(60))+"} fn main() {}")
        counts=self.sparse_work_line(c_first,"dovetail_c")
        self.assertEqual((counts["dovetail_h"],counts["dovetail_c"]),(0,2),counts)
        # D431: each cut attempt pays exactly its cap, so the cut units are a sum of caps: x = 1
        # cuts H at 16, x = 2 cuts H 16, C 16, H 32, C 32, H 64 before C decides (16 + 160; main
        # booked each cut attempt's whole lump: 298).
        self.assertEqual(counts["dovetail_cut_units"],16+(16+16+32+32+64),counts)
        h_first="module dovetail; fn g() { var x: i32 = 0; let r: &i32 = &x; x = 1; } fn main() {}"
        counts=self.sparse_work_line(h_first,"dovetail_h")
        self.assertEqual((counts["dovetail_h"],counts["dovetail_c"],counts["dovetail_cut_units"]),
                         (1,0,0),counts)

    def test_sparse_shared_phis(self):
        # R4a+ sp6i slice 2 (sp6 §8, D422): a loop head whose loop holds every def of a symbol
        # (and whose exit runs straight to the parent's one latch) joins into its owner head's
        # phi; the owner anticipates it on its first run. nloops3 then keeps one handle per
        # r_k: work linear (sp6h 4n/n 11.38), plain units == CROSSCHECK (0 E9000).
        sparse={}
        def units(n,env):
            text="module scaling; "+shapes.scaling_probes(n)["nloops3"]
            source=self.fixture(text,f"shared_{n}_{len(env)}")
            timing=source.parent/"timings.json"
            if timing.exists():
                timing.unlink()
            result=self.invoke("check",source,"--timings",timing,"--format","json","--borrow-work-scale","0",env=env)
            self.assertEqual(result.returncode,0,result.stdout[:1500])
            return json.loads(timing.read_text())["counters"]["borrow_work"]
        small,large=units(15,sparse),units(60,sparse)
        self.assertLessEqual(large/small,4.4)
        self.assertEqual(units(60,sparse|{"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"}),large)
        self.assertGreater(units(60,sparse|{"CRUX_INTERNAL_BORROW_SHARE":"0"}),2*large)
        nest=shapes.scaling_probes(15)["nloops3"].replace("fn f(","fn g(")
        self.assertGreater(self.sparse_work_line("module shared; "+nest,"shared_line")["shared_joins"],0)
        # Notes sp5 slice 5 counterexample: the outer loop defines s outside the inner loop, so
        # the inner head keeps its own phi (no share, else the outer head holds &a: E9000);
        # verdicts == dense, also with a conflicting write after the inner loop.
        bodies={"accept":"discard s; ","reject":"a = 2; discard s; "}
        for verdict,tail in bodies.items():
            text=("module counter; fn g(c: bool) { var a: i32 = 0; var b: i32 = 0; var s: &i32 = &b; "
                  "while (c) { discard s; while (c) { s = &a; } "+tail+"s = &b; } discard s; } fn main() {}")
            with self.subTest(counterexample=verdict):
                if verdict=="accept":
                    self.assertEqual(self.sparse_work_line(text,f"counter_{verdict}")["shared_joins"],0)
                source=self.fixture(text,f"counter_codes_{verdict}")
                def codes(env):
                    result=self.invoke("check",source,"--format","json",env=env)
                    return [d["code"] for d in self.envelope(result)["diagnostics"]]
                dense=codes({"CRUX_INTERNAL_BORROW_DENSE":"1"})
                checked=codes(sparse|{"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"})
                self.assertNotIn("E9000",checked)
                self.assertEqual(checked,dense)
                self.assertEqual(bool(dense),verdict=="reject",dense)
        # A rejecting nest: x written while r_15 (sharing the chain's handle) still holds &x.
        text="module shared_reject; "+nest.replace("discard r15;","x = 3; discard r15;")
        source=self.fixture(text,"shared_reject")
        got=[[d["code"] for d in self.envelope(self.invoke("check",source,"--format","json",env=env))["diagnostics"]]
             for env in ({"CRUX_INTERNAL_BORROW_DENSE":"1"},sparse|{"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"})]
        self.assertEqual(got[0],got[1])
        self.assertTrue(got[0])

    def test_sparse_crosscheck_meter(self):
        # R4a+ sp6h (sp6g3b review should): CROSSCHECK's reruns run off the meter and their memo /
        # index fills are undone (borrow_undo.hpp), so units and the E0002 budget point are the
        # same with the hook on or off. Old code: the reruns pre-filled memos (chain n=15: 2810
        # units plain, 2616 with CROSSCHECK; live borrowers ~7K fewer near the budget).
        plain={}
        cross=plain|{"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1"}
        def units(text,name,env,*extra):
            source=self.fixture(text,name)
            timing=source.parent/"timings.json"
            if timing.exists():
                timing.unlink()
            result=self.invoke("check",source,"--timings",timing,"--format","json",*extra,env=env)
            data=self.envelope(result)
            if not timing.exists(): # a refusal writes no timings
                return None,data
            return json.loads(timing.read_text())["counters"].get("borrow_work"),data
        # chain / repoint drive permits_of (hit + fold miss), whose CROSSCHECK compare (sp7f) must
        # pass: a mismatch is E9000 -> no timings -> unequal units.
        for shape,n in (("chain",15),("nloops2",15),("reborrows",50),("indirect",50),("repoint",15)):
            with self.subTest(shape=shape):
                text="module scaling; "+shapes.gated_probes(n)[shape]
                got=[units(text,f"meter_{shape}",env,"--borrow-work-scale","0")[0] for env in (plain,cross)]
                self.assertEqual(got[0],got[1],got)
        # Budget point: live borrowers padded with cheap `discard b0;` statements up to the first
        # pad the default budget refuses (plain); CROSSCHECK refuses at that pad and accepts one
        # below, like plain.
        def program(pad):
            return ("module budget_point; "
                    +shapes.live_borrowers(752).replace("discard b0; ","discard b0; "*pad)+" fn main() {}")
        def status(pad,env):
            return units(program(pad),f"budget_point_{pad}",env)[1]["status"]
        base,_=units(program(1),"budget_point_lifted",plain,"--borrow-work-scale","0")
        step,_=units(program(2),"budget_point_lifted2",plain,"--borrow-work-scale","0")
        self.assertLess(base,5_200_000,"recalibrate: the 752-borrower body passes the floor")
        pad=start=1+max(1,(5_200_000-base)//max(1,step-base))
        # The estimate lands within a few pads of the point (units are linear in pads); a walk
        # longer than 16 means the meter changed shape: fail with the numbers, never spin.
        for _ in range(16):
            if status(pad,plain)=="error":
                break
            pad+=1
        else:
            self.fail(f"recalibrate: no refusal within 16 pads of {start} (base {base}, step {step})")
        for _ in range(16):
            if pad<=1 or status(pad-1,plain)!="error":
                break
            pad-=1
        else:
            self.fail(f"recalibrate: still refused 16 pads below {start} (base {base}, step {step})")
        self.assertEqual(status(pad,cross),"error",pad)
        self.assertEqual(status(pad-1,cross),"success",pad)

    def test_sparse_stale_snapshot(self):
        # R4a+ sp6e5: r's loop-head phi grows in place on the 3rd head run (r = s carries s's
        # &y one iteration late), so the head entry compares equal and the body's phase-1
        # snapshot of `&*r` (only &x) is stale. Phase 2 re-runs on the frozen regions, finds
        # changed outs (validations > 0), resumes phase 1; the verdict equals dense (accept).
        text=("module stale; fn a(c:bool){var x:i32=1;var y:i32=2;var r:&i32=&x;var s:&i32=&x;"
              "var k:&i32=&x;while(c){let t:&i32=&*r;k=t;r=s;s=&y;}discard k;} fn main(){}")
        source=self.fixture(text)
        for env in ({"CRUX_INTERNAL_BORROW_DENSE":"1"},{},
                    {"CRUX_INTERNAL_SPARSE_CROSSCHECK":"1",
                     "CRUX_INTERNAL_CLOSE_CHECK":"1"}):
            with self.subTest(env=env):
                result=self.invoke("check",source,env=env|{"CRUX_INTERNAL_LIVENESS_WORK":"1"})
                self.assertEqual(result.returncode,0,result.stderr[:1500])
                line=next(l for l in result.stderr.splitlines() if l.startswith("forward-work a "))
                work={k:int(v) for k,v in (item.split("=") for item in line.split()[2:])}
                if "CRUX_INTERNAL_BORROW_DENSE" in env:
                    self.assertEqual(work["validations"],0,line)
                else:
                    self.assertGreater(work["validations"],0,line)

    def check_conflict_messages(self, env=None):
        # D109 (r4-foundations.md a5): every may-conflict is E0202, an error, not E0902
        # "unsupported". The message says whether the loan is live on every path (certain) or
        # on some path only, names the loan's line:column and a note points at it. E0902 stays
        # for lost alias identity: one loan id stands for every iteration's loan at a site.
        cases=[
            ("path","fn f(c: bool) { var x: i32 = 1; var y: i32 = 2; var r: &i32 = &y; if (c) { r = &x; } x = 3; discard r; }",
             "E0202","error","&x","access may conflict: shared loan live on a path through {at}","shared loan taken here"),
            ("certain","fn f() { var x: i32 = 1; let r: &mut i32 = &mut x; x = 2; discard r; }",
             "E0202","error","&mut x","access conflicts with exclusive loan at {at}","exclusive loan taken here"),
            # The previous iteration's `&mut x` (held by v) meets this iteration's loan at the same
            # site: access()'s site rule, not borrow()'s permits check (a reborrow through itself).
            ("identity","fn f(flag: bool) { var x = 1; var y = 2; var v: &mut i32 = &mut y; while (flag) { let w = &mut x; *v = 3; v = move w; } }",
             "E0902","unsupported",None,"loop-carried reborrow identity requires a more precise analysis",None),
        ]
        for name,body,code,status,loan,message,note in cases:
            with self.subTest(case=name):
                text="module conflicts; "+body+" fn main() {}"
                data=self.reject(text,code,status,env)
                self.assertEqual(len(data["diagnostics"]),1,data)
                diagnostic=data["diagnostics"][0]
                if loan is None:
                    self.assertEqual(diagnostic["message"],message)
                    self.assertEqual(diagnostic["related"],[])
                    continue
                column=text.index(loan)+1
                self.assertEqual(diagnostic["message"],message.format(at=f"1:{column}"))
                self.assertEqual([(r["message"],r["span"]["start_column"]) for r in diagnostic["related"]],
                                 [(note,column)])

    # R4a+ sp3 review: an `if let` body has no Enter step of its own, so the edge deaths a3 keys to
    # Before(body) (and the loop-exit full lists a `break` lands there) must be pruned in branch_if.
    # The holder `r` dies on the from->then edge and is not read again in the then-branch.
    IF_LET_EDGE_DEATHS=[
        "fn f(o:i32?){var x:i32=1;let r:&i32=&x;if let v=o{x=v;}else{discard r;}} fn main(){}",
        "fn f(o:i32?){var x:i32=1;let r:&i32=&x;if let v=&o{x=*v;}else{discard r;}} fn main(){}",
        "fn f(o:i32?,n:bool){var x:i32=1;let r:&i32=&x;while(n){if let v=o{x=v;break;}else{discard r;}}} fn main(){}",
        "fn f(o:i32?,n:bool){var x:i32=1;let r:&i32=&x;while(n){if let v=&o{x=*v;break;}else{discard r;}}} fn main(){}",
    ]

    # The right operand of `&&` / `||` / `??` is no block in the a3 graph, so its join gets no edge-death
    # row: the holders the operand's prune dropped must be prune candidates again after the join
    # (unite restores the left state's holders). `r` / `t` are dead after the operator.
    SHORT_CIRCUIT_DEATHS=[
        "fn main(){var x:i32=1;let r:&i32=&x;let q=x>5||*r>2;x=3;}",
        "fn main(){var x:i32=1;let r:&i32=&x;let q=x>5&&*r>2;x=3;}",
        "fn main(){var x:i32=1;var o:i32?=null;let r:&i32=&x;let q=(o??*r)>2;x=3;}",
        "fn main(){var x:i32=1;let r:&i32=&x;if(x>5||*r>2){return;}x=3;}",
        "fn main(){var b:u8[6]=[1,2,3,4,5,6];let t=b.slice(1,3);if(t.len()!=2||t[0]!=3){return;}b[0]=1;}",
        "fn main(){var x:i32=1;let r:&i32=&x;let q=x>5||(x>6&&*r>2);x=3;}",
    ]

    def test_short_circuit_deaths(self):
        for body in self.SHORT_CIRCUIT_DEATHS:
            with self.subTest(body=body):
                self.accept("module short_circuit; "+body)
                self.accept("module short_circuit; "+body,env={"CRUX_INTERNAL_CLOSE_CHECK":"1"})

    def test_if_let_edge_deaths(self):
        for body in self.IF_LET_EDGE_DEATHS:
            with self.subTest(body=body):
                self.accept("module if_let_edge; "+body)
                self.accept("module if_let_edge; "+body,env={"CRUX_INTERNAL_CLOSE_CHECK":"1"})

    def test_close_shortcut_holds(self):
        # close() skips its E0204 scan when no closing local has a loan (a4 review). It relies on
        # the scope lists naming every local declared at the closing level (bindings, `if let`
        # and arm payloads, call temporaries). CRUX_INTERNAL_CLOSE_CHECK=1 re-runs the full scan
        # behind the shortcut and reports a skipped E0204 as an internal error (E9000); verdicts
        # must not change.
        cases=[
            "enum E{data{n:i32},}fn main(){let outer=1;var escaped=&outer;{let e=E.data{n:2};escaped=match &e{.data{n}=>n,};}let x=*escaped;}",
            "enum E{data{n:i32},}fn get(e:&E):&i32{let local=E.data{n:1};return match &local{.data{n}=>n,};}fn main(){}",
            "fn main(){var escaped:&i32?=null;{let x=1;escaped=&x;}if let r=escaped{let seen=*r;}}",
            "struct Item{n:i32;} enum E{a{item:own Item},} fn main(){let e=E.a{item:new Item{n:1}};let r=match move e{.a{item}=>&item.n,};let n=*r;}",
            "fn main(){var x=1;var r=&x;{let y=2;{let z=3;r=&z;}}discard r;}",
            "fn main(){var x=1;var r=&x;while(x<3){let y=x;if(y>1){r=&y;break;}x+=1;}discard r;}",
            "struct P{v:i32;} fn mk():P{return P{v:1};} fn P.get(self:&P):i32{return self.v;} fn main(){var t=0;{let x=mk().get();t=x;}{let y=&t;discard y;}}",
            "enum O{some{v:i32},none,} fn main(){var x=1;var r=&x;let o=O.some{v:2};match o{.some{v}=>{r=&v;},.none=>{},}discard r;}",
            "fn main(){var x=1;var r=&x;{var y=2;let s=&y;r=s;}discard r;}",
            "fn main(){var x=1;{let r=&x;let n=*r;}x=2;}",
        ]+self.IF_LET_EDGE_DEATHS+self.SHORT_CIRCUIT_DEATHS
        for index,body in enumerate(cases):
            with self.subTest(body=body[:100]):
                source=self.fixture("module close_check; "+body,f"close_check_{index}")
                def codes(**env):
                    result=subprocess.run([str(COMPILER),"check",str(source),"--format","json"],cwd=WORK,
                                          capture_output=True,text=True,encoding="utf-8",timeout=120,
                                          env=dict(os.environ,**env))
                    return [d["code"] for d in self.envelope(result)["diagnostics"]]
                plain,checked=codes(),codes(CRUX_INTERNAL_CLOSE_CHECK="1")
                self.assertNotIn("E9000",checked)
                self.assertEqual(checked,plain)

    def test_runtime_checks(self):
        bodies = [
            ("fn f(x:i8):i8{return x+1;} fn main(){let x=f(127);}", "P0001"),
            ("fn f(x:u64):u64{return x*2;} fn main(){let x=f(18446744073709551615);}", "P0001"),
            ("fn f(x:u8):u8{return x-1;} fn main(){let x=f(0);}", "P0001"),
            ("fn f(x:i32):i32{return -x;} fn main(){let x=f(-2147483648);}", "P0001"),
            ("fn f(x:i32):i32{return 1/x;} fn main(){let x=f(0);}", "P0002"),
            ("fn f(x:i32):i32{return -2147483648/x;} fn main(){let x=f(-1);}", "P0001"),
            ("fn f(x:i32):i32{return -2147483648%x;} fn main(){let x=f(-1);}", "P0001"),
            ("fn f(x:i32):i32{return 1<<x;} fn main(){let x=f(32);}", "P0003"),
            ("fn f(x:i32):i32{return 1>>x;} fn main(){let x=f(-1);}", "P0003"),
            ("fn f(x:i32):u8{return x as u8;} fn main(){let x=f(256);}", "P0004"),
            ("fn f(x:i32):u32{return x as u32;} fn main(){let x=f(-1);}", "P0004"),
            ("fn f(x:u64):i64{return x as i64;} fn main(){let x=f(18446744073709551615);}", "P0004"),
            # Range checks compare in the source type (fast-builds step 6): the first value past
            # each bound panics.
            ("fn f(x:u64):i64{return x as i64;} fn main(){let x=f(9223372036854775808);}", "P0004"),
            ("fn f(x:i8):u8{return x as u8;} fn main(){let x=f(-128);}", "P0004"),
            ("fn f(x:i8):u8{return x as u8;} fn main(){let x=f(-1);}", "P0004"),
            ("fn f(x:u8):i8{return x as i8;} fn main(){let x=f(128);}", "P0004"),
            ("fn f(x:i64):i32{return x as i32;} fn main(){let x=f(2147483648);}", "P0004"),
            ("fn f(x:i64):i32{return x as i32;} fn main(){let x=f(-2147483649);}", "P0004"),
            ("fn f(x:isize):u64{return x as u64;} fn main(){let x=f(-1);}", "P0004"),
            ("fn f(x:i64):u32{return x as u32;} fn main(){let x=f(4294967296);}", "P0004"),
            ("fn f(x:u64):u32{return x as u32;} fn main(){let x=f(4294967296);}", "P0004"),
            ("fn f(x:u32):i16{return x as i16;} fn main(){let x=f(32768);}", "P0004"),
            ("fn f(x:f64):i32{return x as i32;} fn main(){let x=f(2147483648.0);}", "P0004"),
            ("fn f(x:f64):i32{return x as i32;} fn main(){let x=f(-2147483649.0);}", "P0004"),
            ("fn f(x:f64):u8{return x as u8;} fn main(){let x=f(-1.0);}", "P0004"),
            ("fn f(x:f64):u8{return x as u8;} fn main(){let x=f(256.0);}", "P0004"),
            ("fn n(x:f64):f64{return x/x;} fn f(x:f64):i64{return x as i64;} "
             "fn main(){let x=f(n(0.0));}", "P0004"),
        ]
        # Every bound itself converts.
        edges = """module tests::edges;
fn a(x:u64):i64{return x as i64;} fn b(x:i8):u8{return x as u8;} fn c(x:u8):i8{return x as i8;}
fn d(x:i64):i32{return x as i32;} fn e(x:isize):u64{return x as u64;}
fn g(x:i64):u32{return x as u32;} fn h(x:u64):u32{return x as u32;} fn k(x:u32):i16{return x as i16;}
fn m(x:f64):i32{return x as i32;} fn p(x:f64):u8{return x as u8;} fn q(x:u32):i64{return x as i64;}
fn main():i32{
    if (a(9223372036854775807) != 9223372036854775807 || a(0) != 0) { return 1; }
    if (b(127) != 127 || b(0) != 0) { return 2; }
    if (c(127) != 127 || c(0) != 0) { return 3; }
    if (d(2147483647) != 2147483647 || d(-2147483648) != -2147483648) { return 4; }
    if (e(9223372036854775807) != 9223372036854775807 || e(0) != 0) { return 5; }
    if (g(4294967295) != 4294967295 || g(0) != 0) { return 6; }
    if (h(4294967295) != 4294967295) { return 7; }
    if (k(32767) != 32767 || k(0) != 0) { return 8; }
    if (m(2147483647.0) != 2147483647 || m(-2147483648.0) != -2147483648) { return 9; }
    if (m(-2147483648.5) != -2147483648 || p(255.5) != 255 || p(-0.5) != 0) { return 10; }
    if (q(4294967295) != 4294967295) { return 11; }
    return 42;
}
"""
        for mode in ("debug", "release"):
            with self.subTest(edges=True, mode=mode):
                self.native(edges, 42, mode=mode)
        for body, panic in bodies:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native('module tests::panic;\n' + body, panic=panic, mode=mode)

    def test_panic_messages(self):
        # Each category prints its own text; the location is relative to the module root, so a
        # binary does not embed the directory it was built in.
        source = self.module_fixture({
            "main.cx": "module app;\nimport geometry::grid;\n"
                          "fn main(): i32 {\n    return grid::cell(2);\n}\n",
            "geometry/grid.cx": "module geometry::grid;\n"
                                   "pub fn cell(i: usize): i32 {\n"
                                   "    let a: u8[2] = [1, 2];\n    return a[i] as i32;\n}\n"})
        executable = source.parent / ("program.exe" if os.name == "nt" else "program")
        for mode in ([], ["--release"]):
            with self.subTest(mode=mode):
                result = self.invoke("build", source, "-o", executable, "--format", "json", *mode)
                self.assertEqual(result.returncode, 0, self.envelope(result))
                run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
                self.assertNotEqual(run.returncode, 0)
                self.assertEqual(run.stderr.splitlines()[0],
                                 "geometry/grid.cx:4:12: P0006: index out of bounds")
                binary = executable.read_bytes()
                for spelling in {str(source.parent), source.parent.as_posix()}:
                    self.assertNotIn(spelling.encode(), binary)
        # A source outside its module root keeps only its file name.
        outside = self.fixture("module main;\nfn main() {\n    let x: u8[1] = [0];\n"
                               "    let i: usize = 3;\n    let y = x[i];\n}\n")
        sibling = outside.parent.parent / (outside.parent.name + "-root")
        sibling.mkdir(exist_ok=True)
        executable = outside.parent / ("program.exe" if os.name == "nt" else "program")
        result = self.invoke("build", outside, "--module-root", sibling, "-o", executable,
                             "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
        self.assertEqual(run.stderr.splitlines()[0], "main.cx:5:13: P0006: index out of bounds")
        for spelling in {str(outside.parent), outside.parent.as_posix()}:
            self.assertNotIn(spelling.encode(), executable.read_bytes())
        # Dependency units print `<package name>/`; a name or version that is not plain label
        # text falls back to the package identity.
        application = self.module_fixture({
            "main.cx": "module main;\nimport dep;\nfn main(): i32 {\n    return dep::cell(2);\n}\n"})
        library = self.fixture("").parent / "lib.cx"
        library.write_text("module lib;\npub fn cell(i: usize): i32 {\n"
                           "    let a: u8[2] = [1, 2];\n    return a[i] as i32;\n}\n")
        plan = application.parent / "plan.toml"
        executable = application.parent / ("program.exe" if os.name == "nt" else "program")
        for label_fields, prefix in (('name="dep-lib"\nversion="1.2.0"\n', "dep-lib/"),
                                     ('name="../up"\nversion="1"\n', "p_dep/"),
                                     ('name="' + "n" * 65 + '"\n', "p_dep/"),
                                     ("", "p_dep/")):
            with self.subTest(label=label_fields):
                plan.write_text(
                    'schema_version=1\nentry_package="p_main"\n'
                    '[[packages]]\nid="p_main"\nroot=' + json.dumps(application.parent.as_posix()) +
                    '\nsource_root="."\nentry="main.cx"\n[packages.dependencies]\ndep="p_dep"\n'
                    '[[packages]]\nid="p_dep"\n' + label_fields +
                    'root=' + json.dumps(library.parent.as_posix()) +
                    '\nsource_root="."\nentry="lib.cx"\n')
                result = self.invoke("build", application, "--source-plan", plan, "-o", executable,
                                     "--format", "json")
                self.assertEqual(result.returncode, 0, self.envelope(result))
                run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
                self.assertEqual(run.stderr.splitlines()[0],
                                 prefix + "lib.cx:4:12: P0006: index out of bounds")
                binary = executable.read_bytes()
                for folder in (application.parent, library.parent):
                    for spelling in {str(folder), folder.as_posix()}:
                        self.assertNotIn(spelling.encode(), binary)
        cases = [
            ("fn f(x: i8): i8 { return x + 1; } fn main() { let x = f(127); }",
             "P0001: integer overflow"),
            ("fn f(x: i32): i32 { return 1 / x; } fn main() { let x = f(0); }",
             "P0002: division by zero"),
            ("fn f(x: i32): i32 { return 1 << x; } fn main() { let x = f(32); }",
             "P0003: shift count out of range"),
            ("fn f(x: f64): u8 { return x as u8; } fn main() { let x = f(256.0); }",
             "P0004: conversion out of range"),
        ]
        for body, message in cases:
            with self.subTest(body=body):
                self.native("module main;\n" + body, panic="main.cx:2:")
                source = self.fixture("module main;\n" + body)
                executable = source.parent / ("program.exe" if os.name == "nt" else "program")
                self.invoke("build", source, "-o", executable, "--format", "json")
                run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
                self.assertTrue(run.stderr.startswith("main.cx:2:"), run.stderr)
                self.assertIn(": " + message + "\n", run.stderr)
        # One message global per category per module, however many checks use it.
        [ir] = self.generated_ir("module main; fn f(a: i32, b: i32): i32 { "
                                 "return a + b + a + b; } fn main() { let x = f(1, 2) + 3; }")
        self.assertEqual(ir.count("@.panic.P0001 = "), 1)
        self.assertGreaterEqual(ir.count("ptr @.panic.P0001"), 3)

    def test_doc_checks(self):
        # crux-doc.md step 2: one case per doc code under `check --doc-check`; W = warning (exit 0),
        # E = error (exit 1). Without the flag, doc comments cost and report nothing (D309).
        enum = "module m;\n/// E.\npub enum E {\n/// A.\na,\n/// B.\nb,\n}\n"
        cases = [
            ("pub fn f() {}\nfn main() {}", "W0700"),
            ("fn main() {}\nconst A: i32 = 1; /// trailing\n", "W0701"),
            ("/// F.\n/// @param y none\nfn f(x: i32) {}\nfn main() {}", "E0702"),
            ("/// F.\n/// @param x a\n/// @param x b\nfn f(x: i32) {}\nfn main() {}", "E0702"),
            ("/// F.\n/// @returns nothing\nfn f() {}\nfn main() {}", "W0703"),
            (enum + "/// F.\n/// @fails c none\n/// @fails a x\n/// @fails b y\nfn f() fails E { return ok(); }\nfn main() {}", "E0704"),
            ("/// F.\n/// @fails a x\nfn f() {}\nfn main() {}", "E0704"),
            (enum + "/// F.\n/// @fails a x\nfn f() fails E { return ok(); }\nfn main() {}", "W0706"),
            ("/// F.\n/// @bogus x\nfn f() {}\nfn main() {}", "W0707"),
            ("/// F.\n/// @since soon\nfn f() {}\nfn main() {}", "W0709"),
            ("/// F.\n/// @example run\nfn f() {}\nfn main() {}", "W0711"),
            ("/// F.\n/// @example\n/// ```text\n/// x\n/// ```\nfn f() {}\nfn main() {}", "W0711"),
            ("/// F, see {@link nope}.\nfn f() {}\nfn main() {}", "E0705"),
            ("/// F.\n/// @see f.missing\nfn f() {}\nfn main() {}", "E0705"),
        ]
        for text, code in cases:
            with self.subTest(code=code, text=text):
                source = self.fixture(text if text.startswith("module") else "module m;\n" + text)
                result = self.invoke("check", source, "--format", "json", "--doc-check")
                data = self.envelope(result)
                found = {d["code"]: d["severity"] for d in data["diagnostics"]}
                self.assertEqual(sorted(found), [code], data)
                self.assertEqual(found[code], "warning" if code[0] == "W" else "error")
                self.assertEqual(result.returncode, 0 if code[0] == "W" else 1)
                self.assertEqual(data["checks"]["docs"], "passed" if code[0] == "W" else "failed")
                plain = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(plain["diagnostics"], [])
                self.assertNotIn("docs", plain["checks"])
        clean = self.fixture(enum + "/// F.\n/// @param x in\n/// @returns out\n/// @fails a x\n"
                             "/// @fails b y\n/// @since 0.4\npub fn f(x: i32): i32 fails E { return ok(x); }\n"
                             "fn main() {}")
        data = self.envelope(self.invoke("check", clean, "--format", "json", "--doc-check"))
        self.assertEqual(data["diagnostics"], [])
        # A crux fence in any spelling doc_examples runs: no W0711 (was: "``` crux" fired).
        for fence in ("```crux", "  ```crux", "``` crux", "```crux run", "``` crux compile  "):
            with self.subTest(fence=fence):
                fenced = self.fixture("module m;\n/// F.\n/// @example\n/// " + fence +
                                      "\n/// f();\n/// ```\nfn f() {}\nfn main() {}")
                data = self.envelope(self.invoke("check", fenced, "--format", "json", "--doc-check"))
                self.assertEqual(data["diagnostics"], [])
        # Indented `@target` items: the block above the dropped one is not an orphan W0701.
        targeted = self.fixture("module m;\n/// W.\n    @target::os(\"windows\") fn f() {}\n"
                                "/// L.\n    @target::os(\"linux\") fn f() {}\nfn main() {}")
        data = self.envelope(self.invoke("check", targeted, "--format", "json", "--doc-check"))
        self.assertEqual(data["diagnostics"], [])
        human = self.invoke("check", self.fixture("module m;\npub fn f() {}\nfn main() {}"), "--doc-check")
        self.assertEqual(human.returncode, 0)
        self.assertIn(": warning W0700: missing docs on pub fn 'f'", human.stderr)
        self.assertEqual(self.invoke("build", clean, "--doc-check").returncode, 1)
        # std modules: W0700 / W0707 are errors E0700 / E0707 (D331); a non-std module keeps W.
        std = self.module_fixture({
            "main.cx": "module app;\nimport lib::s::T;\nimport other::U;\nfn main() {}\n",
            "lib/s.cx": "module lib::s;\npub struct T {\n/// X.\npub x: i32;\n}\n/// F.\n/// @bogus z\npub fn f() {}\n",
            "other.cx": "module other;\npub struct U {}\n"})
        std_root = str(Path(std).parent / "lib")
        result = self.invoke("check", std, "--format", "json", "--doc-check", "--std-root", std_root)
        data = self.envelope(result)
        found = sorted((d["code"], d["severity"]) for d in data["diagnostics"])
        self.assertEqual(found, [("E0700", "error"), ("E0707", "error"), ("W0700", "warning")], data)
        self.assertEqual((result.returncode, data["checks"]["docs"]), (1, "failed"))
        # D332: std = source inside the real std root, not a module named `std::x` (here: no root).
        result = self.invoke("check", std, "--format", "json", "--doc-check")
        data = self.envelope(result)
        found = sorted((d["code"], d["severity"]) for d in data["diagnostics"])
        self.assertEqual(found, [("W0700", "warning"), ("W0700", "warning"), ("W0707", "warning")], data)
        self.assertEqual(result.returncode, 0)
        # E0705 span = the link path (crux-doc.md Verify, step 3).
        broken = self.fixture("module m;\n/// F {@link nope label}.\nfn f() {}\nfn main() {}")
        data = self.envelope(self.invoke("check", broken, "--format", "json", "--doc-check"))
        span = data["diagnostics"][0]["primary_span"]
        self.assertEqual(broken.read_bytes()[span["start_byte"]:span["end_byte"]], b"nope")

    def doc_check(self, source):
        return self.envelope(self.invoke("check", source, "--format", "json", "--doc-check"))["diagnostics"]

    def test_doc_checks_methods_links_modules(self):
        # C nits 2: `self` is no documentable parameter, method / module-alias link targets,
        # a two-module project, diagnostics in source order (orphan, item check, link mixed).
        pt = "module m;\nstruct P {\nx: i32;\n}\n"
        method = self.fixture(pt + "/// Reads.\n/// @param self the receiver\nfn P.get(self: &P): i32 { return self.x; }\nfn main() {}")
        found = self.doc_check(method)
        self.assertEqual([d["code"] for d in found], ["E0702"], found)
        self.assertIn("'self'", found[0]["message"])
        clean = self.fixture(pt + "/// Adds.\n/// @param n amount\n/// @returns the sum\nfn P.add(self: &P, n: i32): i32 { return self.x + n; }\n"
                             "/// See {@link P.add} and {@link P.nope}.\nfn f() {}\nfn main() {}")
        found = self.doc_check(clean)
        self.assertEqual([(d["code"], d["message"]) for d in found],
                         [("E0705", "doc link 'P.nope' names nothing in module scope")], found)
        aliased = self.module_fixture({
            "main.cx": "module app;\nimport geo as g;\n/// See {@link g::shift} and {@link g::gone}.\nfn main() {}\n",
            "geo.cx": "module geo;\n/// S.\npub fn shift() {}\n"})
        found = self.doc_check(aliased)
        self.assertEqual([(d["code"], d["message"]) for d in found],
                         [("E0705", "doc link 'g::gone' names nothing in module scope")], found)
        two = self.module_fixture({
            "main.cx": "module app;\nimport geo;\npub fn a() {}\nfn main() {}\n",
            "geo.cx": "module geo;\npub fn b() {}\n/// F.\n/// @bogus x\npub fn c() {}\n"})
        found = self.doc_check(two)
        self.assertEqual(sorted(d["message"] for d in found),
                         ["missing docs on pub fn 'a'", "missing docs on pub fn 'b'",
                          "unknown doc tag '@bogus'"], found)
        order = self.fixture("module m;\nfn main() {}\n/// F {@link nope}.\npub fn f() {}\nconst A: i32 = 1; /// trailing\n")
        found = self.doc_check(order)
        self.assertEqual([d["code"] for d in found], ["E0705", "W0701"], found)
        lines = [d["primary_span"]["start_line"] for d in found]
        self.assertEqual(lines, sorted(lines), found)

    def test_doc_checks_alias_target_anchor(self):
        # C batch 9: `@fails` through a type alias of an enum checks the enum's cases.
        enum = "module m;\n/// E.\npub enum E {\n/// A.\na,\n/// B.\nb,\n}\n/// F.\ntype F = E;\n"
        both = self.fixture(enum + "/// G.\n/// @fails a x\n/// @fails b y\nfn g() fails F { return ok(); }\nfn main() {}")
        self.assertEqual(self.doc_check(both), [])
        one = self.fixture(enum + "/// G.\n/// @fails a x\n/// @fails c z\nfn g() fails F { return ok(); }\nfn main() {}")
        found = self.doc_check(one)
        self.assertEqual([(d["code"], d["message"]) for d in found],
                         [("E0704", "@fails 'c' is not a case of 'E'"),
                          ("W0706", "'fails' case 'b' has no @fails")], found)
        # A link to an item `@target` drops on this host fails cleanly (E0705); one kept per OS
        # under the same name resolves.
        dropped = "linux" if sys.platform.startswith("win") else "windows"
        targeted = self.fixture(f"module m;\n/// L.\n@target::os(\"linux\") fn only() {{}}\n"
                                f"/// W.\n@target::os(\"windows\") fn only() {{}}\n/// Ok {{@link only}}.\nfn f() {{}}\n"
                                f"/// X.\n@target::os(\"{dropped}\") fn gone() {{}}\n/// See {{@link gone}}.\nfn main() {{}}\n")
        found = self.doc_check(targeted)
        self.assertEqual([(d["code"], d["message"]) for d in found],
                         [("E0705", "doc link 'gone' names nothing in module scope")], found)
        # D335: `](#get)` beside an item `get` and a heading `## get` is a doc-only rule (the link
        # lands on the item anchor; tests/doc_markdown.cpp "anchors"), no doc-check warning.
        anchored = self.fixture("module m;\n/// G.\npub fn get() {}\n/// F.\n///\n/// ## get\n///\n"
                                "/// See [it](#get).\npub fn f() {}\nfn main() {}")
        self.assertEqual(self.doc_check(anchored), [])

    def test_doc_json(self):
        # crux-doc.md step 3: `cruxc doc --format json` schema 1.1 (1.0 + examples[]) on the two-module fixture.
        # Golden = tests/doc/links/expected.json (compared as parsed JSON).
        fixture = ROOT / "tests/doc/links"
        expected = json.loads((fixture / "expected.json").read_text())
        result = self.invoke("doc", fixture / "app.cx", "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), expected)
        out = RUN / "doc_json" / "api.json"
        out.parent.mkdir(exist_ok=True)
        result = self.invoke("doc", fixture / "app.cx", "--out", out)
        self.assertEqual((result.returncode, result.stdout), (0, ""), result.stderr)
        self.assertEqual(json.loads(out.read_text()), expected)
        # Doc errors: human diagnostics on stderr, nothing on stdout, exit 1.
        broken = self.fixture("module m;\n/// F, see {@link nope}.\nfn main() {}")
        result = self.invoke("doc", broken, "--format", "json")
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertIn(": error E0705: doc link 'nope'", result.stderr)
        self.assertEqual(self.invoke("doc", broken, "--format", "human").returncode, 1)
        self.assertEqual(self.invoke("check", broken, "--out", out).returncode, 1)
        # Package mode: units are named `<package>.<module>`; links still spell plain modules.
        # Empty `{@link}` gets its own message; `{@link` inside inline code is not a link.
        main = self.module_fixture({
            "main.cx": "module main;\nimport geo;\nimport util;\nfn main() {}\n",
            "geo.cx": "/// Uses {@link util} and {@link util::f}, not `{@link nope}`.\nmodule geo;\n",
            "util.cx": "module util;\n/// F.\npub fn f() {}\n"})
        plan = main.parent / "plan.toml"
        plan.write_text('schema_version=1\nentry_package="p_main"\n[[packages]]\nid="p_main"\nroot=' +
                        json.dumps(main.parent.as_posix()) + '\nsource_root="."\nentry="main.cx"\n')
        result = self.invoke("doc", main, "--source-plan", plan, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        modules = json.loads(result.stdout)["modules"]
        geo = next(m for m in modules if m["path"] == "geo")  # D328: no package identity
        self.assertEqual([(link["path"], link["target"]) for link in geo["links"]],
                         [("util", "util"), ("util::f", "util::f")])
        ids = {m["path"] for m in modules} | {i["id"] for m in modules for i in m["items"]}
        self.assertLessEqual({link["target"] for link in geo["links"]}, ids)
        # A code span opened on one `///` line and closed on the next is one span (Markdown joins
        # paragraph lines), so `{@link` inside it is not a link; a blank line ends the paragraph.
        spanning = self.fixture("module m;\n/// F `a\n/// {@link nope}` b.\n///\n/// `c\n///\n"
                                "/// {@link f}`.\nfn f() {}\nfn main() {}")
        result = self.invoke("doc", spanning, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        item = json.loads(result.stdout)["modules"][0]["items"][0]
        self.assertEqual([link["target"] for link in item["links"]], ["m::f"])
        empty = self.fixture("module m;\n/// F {@link}.\nfn main() {}")
        result = self.invoke("doc", empty, "--format", "json")
        self.assertIn(": error E0705: empty doc link", result.stderr)

    def test_negative_cases(self):
        cases = [
            ("fn main(){let x:u8=256;}", "E0501"),
            ("fn main(){let x=2147483648;}", "E0501"),
            ("fn main(){let x:i8=-129;}", "E0501"),
            ("fn main(){let x:u64=18446744073709551615*18446744073709551615;}", "E0501"),
            ("fn main(){let x=1/0;}", "E0501"),
            ("fn main(){let x=1<<32;}", "E0501"),
            ("fn main(){let x=256 as u8;}", "E0501"),
            ("fn main(){if(1){}}", "E0102"),
            ("fn main(){let x:i32=true;}", "E0102"),
            ("fn main(){let x=3; x=4;}", "E0104"),
            ("fn f(x:i32){x=2;} fn main(){}", "E0104"),
            ("fn main(){let x=1; let x=2;}", "E0101"),
            ("fn f(x:i32){let x=2;} fn main(){}", "E0101"),
            ("fn main(){return missing;}", "E0100"),
            ("fn f():i32{} fn main(){}", "E0108"),
            ("fn main(){break;}", "E0105"),
            ("fn main(){return 1;}", "E0102"),
            ("fn main(){let x:u8=1; let y:i32=x;}", "E0102"),
            ("fn f(x:i32){} fn main(){f();}", "E0102"),
            ("fn main(){let x=1<2<3;}", "E0004"),
            ("fn main(){let x=0x_;}", "E0003"),
            ("fn main(){let x=1__0;}", "E0003"),
            ("fn main(){let x=0b2;}", "E0003"),
            ("fn main(){/* unfinished", "E0006"),
            ("fn main(){let x:void=1;}", "E0102"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject('module tests::bad;\n'+body, code)

    def test_labeled_break_continue(self):
        # L5 (core-ergonomics.md section 5, D643): `name: while` / `name: for`, `break name;` /
        # `continue name;` jump past / to the next iteration of the named loop, running the
        # cleanup of every scope they leave (destructors innermost first), at O0 and O2.
        nested = ("struct A{v:i32;} struct B{v:i32;} struct C{v:i32;} struct D{v:i32;} "
                  "drop fn A(self:&mut A){} drop fn B(self:&mut B){} drop fn C(self:&mut C){} drop fn D(self:&mut D){} "
                  "fn main():i32{var total=0;let a:A={v:14};"
                  "outer: for(var i=0;i<3;i+=1){let b:B={v:2};"
                  "middle: while(true){let c:C={v:3};"
                  "for(var k=0;k<4;k+=1){let d:D={v:4};total+=1;"
                  "if(i==1){break outer;} if(k==1){continue outer;}}"
                  "break middle;}}"
                  "return total*a.v;}")
        drops = ["D", "D", "C", "B", "D", "C", "B", "A"]
        loops = ("module labels; fn f():i32{outer: while(true){while(true){break outer;}} return 7;} "
                 "fn g():i32{var n=0; rows: for(var r=0;r<3;r+=1){cols: for(var c=0;c<3;c+=1){"
                 "if(c>r){continue rows;} n+=1; if(n>=5){break cols;}}} return n;} "
                 "fn h(): i32{var n=0; outer: while(n<40){n+=1; while(true){continue outer;}} return n;} "
                 "fn main():i32{return f()+g()+h()-12;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.resources(nested, drops=drops, mode=mode)
                # f 7 + g (rows 0..2: 1 + 2 + 2 before cols breaks at n 5) 5 + h 40 - 12 = 40.
                self.native(loops, exit_code=40, mode=mode)
        cases = [
            ("fn main(){while(true){break nope;}}", "E0910"),
            ("fn main(){while(true){continue nope;}}", "E0910"),
            ("fn main(){a: while(true){a: while(true){break a;}}}", "E0911"),
            ("fn main(){a: while(false){}}", "E0912"),
            ("fn main(){a: {}}", "E0913"),
            ("fn main(){a: if(true){}}", "E0913"),
            ("fn main(){break a;}", "E0105"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject('module tests::bad;\n'+body, code)

    def test_int128_helpers_link_and_run(self):
        # R1d step 2 (D45, D531): i128 / u128 div, rem and int <-> float casts lower to libcalls
        # (__divti3, __umodti3, __floattidf, __fixunssfti, ...) resolved by the embedded
        # compiler-rt archive on every target; guards trap before the helper call.
        umax, imin, e = 2**128-1, 2**127, 2**64+1
        fns = ("fn sd(a:i128,b:i128):i128{return a/b;} fn sm(a:i128,b:i128):i128{return a%b;}"
               "fn ud(a:u128,b:u128):u128{return a/b;} fn um(a:u128,b:u128):u128{return a%b;}"
               "fn itod(a:i128):f64{return a as f64;} fn utod(a:u128):f64{return a as f64;}"
               "fn itof(a:i128):f32{return a as f32;} fn utof(a:u128):f32{return a as f32;}"
               "fn dtoi(a:f64):i128{return a as i128;} fn dtou(a:f64):u128{return a as u128;}"
               "fn ftoi(a:f32):i128{return a as i128;} fn ftou(a:f32):u128{return a as u128;}")
        checks = [f"ud({umax},3)=={umax//3}", f"um({umax},10)==5", f"sd(-{imin},3)==-{imin//3}",
                  f"sm(-{imin},3)==-2", f"ud({e}*3,{e})==3", f"um({e}*3+2,{e})==2", "sd(-7,2)==-3",
                  "sm(-7,2)==-1", "dtoi(itod(-1))==-1", f"dtou(utod({e}))=={2**64}",
                  f"ftoi(itof(-{imin}))==-{imin}", f"ftou(utof({e}))=={2**64}"]
        body = "".join(f"if(!({c})){{return {i+1};}}" for i, c in enumerate(checks))
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(f"module wide_run; {fns} fn main():i32{{{body}return 42;}}", 42, mode=mode)
                self.native(f"module wide_zero; {fns} fn main():i32{{let z:i128=0;let r=sd(-{imin},z);return 0;}}",
                            panic="P0002", mode=mode)
                self.native(f"module wide_min; {fns} fn main():i32{{let z:i128=0;let r=sd(-{imin},z-1);return 0;}}",
                            panic="P0001", mode=mode)
                self.native(f"module wide_urem; {fns} fn main():i32{{let z:u128=0;let r=um(1,z);return 0;}}",
                            panic="P0002", mode=mode)

    def test_int128_security(self):
        # R1d step 6 audit (docs/audits/2026-11-21-r1d-security.md).
        # (a) A 1M-digit literal is E0501 in linear time: 100k vs 1M digits, the fold never grows.
        times = {}
        for digits in (100_000, 1_000_000):
            for text in ("9" * digits, "0x" + "f" * digits):
                source = self.fixture(f"module wide_lit; fn main(){{let x:u128={text};}}")
                start = time.perf_counter()
                result = self.invoke("check", source, "--format", "json")
                times[digits] = max(times.get(digits, 0.0), time.perf_counter() - start)
                self.assertEqual([d["code"] for d in self.envelope(result)["diagnostics"]], ["E0501"])
        self.assertLess(times[1_000_000], 5.0, times)
        self.assertLess(times[1_000_000] / times[100_000], 30.0, times)  # quadratic = ~100x
        # (d) Guard order: the zero and min / -1 guards branch to their panics before the
        # sdiv / srem / udiv / urem that LLVM lowers to __divti3 / __modti3 / __udivti3 / __umodti3.
        source = self.fixture("module wide_guard; fn sd(a:i128,b:i128):i128{return a/b;}"
                              "fn sm(a:i128,b:i128):i128{return a%b;} fn ud(a:u128,b:u128):u128{return a/b;}"
                              "fn um(a:u128,b:u128):u128{return a%b;}"
                              "fn main():i32{return (sd(7,2)+sm(7,2)) as i32+(ud(7,2)+um(7,2)) as i32;}")
        executable = source.parent / ("guard.exe" if os.name == "nt" else "guard")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 8)
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = slot_ir(records[0].parent)
        zero = (r"icmp eq i128 %\w+, 0\n\s*br i1 %\w+, label %(?P<z>\w+), label %(?P<ok>\w+)\n"
                r"(?P=z):\n[^\n]*@\.panic\.P0002.*?\n(?P=ok):\n")
        minus = (r".*?icmp eq i128 %\w+, -170141183460469231731687303715884105728\n"
                 r"[^\n]*icmp eq i128 %\w+, -1\n.*?br i1 %\w+, label %(?P<m>\w+), label %(?P<go>\w+)\n"
                 r"(?P=m):\n[^\n]*@\.panic\.P0001.*?\n(?P=go):\n")
        for name, op, signed in (("sd", "sdiv", True), ("sm", "srem", True), ("ud", "udiv", False),
                                 ("um", "urem", False)):
            with self.subTest(fn=name):
                body = re.search(r"define [^\n]*@[^\n(]*\b" + name + r"\([^\n]*\{\n(.*?)\n\}", ir, re.S)
                self.assertIsNotNone(body, name)
                self.assertRegex(body.group(1), re.compile(
                    zero + (minus if signed else "") + r"\s*%\w+ = " + op + r" i128 ", re.S))
                self.assertEqual(body.group(1).count(f" = {op} i128 "), 1)
        # (c) Linux: each helper is defined once in the exe and it is ours (int128.a), not libgcc's.
        # No `nm` on Linux: fail under CI, else say SKIP loudly (a silent pass hid part (c)).
        if sys.platform.startswith("linux") and not shutil.which("nm"):
            if os.environ.get("CI"):
                self.fail("test_int128_security (c): `nm` not on PATH under CI; install binutils")
            print("SKIP test_int128_security (c): `nm` not on PATH; helper-once check not run",
                  file=sys.stderr)
        if sys.platform.startswith("linux") and shutil.which("nm"):
            archive = COMPILER.parent / "generated/runtime/int128.a"
            self.assertTrue(archive.is_file(), archive)
            source = self.fixture("module wide_once; fn sd(a:i128,b:i128):i128{return a/b;}"
                                  "fn um(a:u128,b:u128):u128{return a%b;} fn d(a:i128):f64{return a as f64;}"
                                  "fn main():i32{return (sd(9,2)+(um(9,4) as i128)) as i32+d(1) as i32;}")
            executable = source.parent / "once"
            result = self.invoke("build", source, "-o", executable, "--format", "json")
            self.assertEqual(result.returncode, 0, self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode, 6)

            def sizes(path):
                listing = subprocess.run(["nm", "-S", "--defined-only", str(path)], capture_output=True,
                                         text=True, check=True).stdout
                found = {}
                for line in listing.splitlines():
                    parts = line.split()
                    if len(parts) == 4 and parts[3] in ("__divti3", "__umodti3", "__floattidf"):
                        found.setdefault(parts[3], []).append(parts[1])
                return found
            ours, linked = sizes(archive), sizes(executable)
            for helper in ("__divti3", "__umodti3", "__floattidf"):
                self.assertEqual(len(linked.get(helper, [])), 1, (helper, linked))
                self.assertEqual(linked[helper], ours[helper], helper)

    CHAR_PROGRAM = (
        "module chars; fn code(c: char): u32 { return c as u32; }"
        "fn lower(c: char): bool { return c >= 'a' && c <= 'z'; }"
        "fn main(): i32 { let a: char = 'a'; let nl = '\\n'; let smile = '\\u{1F600}';"
        " let e = 'é'; let q = '\\''; let b: u8 = b'A';"
        " var total: u32 = code(a) + code(nl) + (smile as u32) - 0x1F600 + code(e) + code(q);"
        " if (lower(a) && !lower('Z') && a != smile && a < smile) { total += 1; }"
        " let ok = char.from_u32(0x41); if (ok != null) { total += 1; }"
        " var bad_in: u32 = 0xD800; let bad = char.from_u32(bad_in); if (bad == null) { total += 1; }"
        " var top: u32 = 0x10FFFF; if (char.from_u32(top) != null) { total += 1; }"
        " total += b as u32; return (total - 400) as i32; }")

    def test_char_run(self):
        # R2 step 1: 97 + 10 + 0 + 233 + 39, four checks true, + 65 -> 448 - 400.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.CHAR_PROGRAM, exit_code=48, mode=mode)

    def test_char_rejects(self):
        lexer = {"''": "E0008", "'ab'": "E0008", "'\\u{D800}'": "E0008", "'\\u{110000}'": "E0008",
                 "'\\q'": "E0008", "'\\u{}'": "E0008", "'\\u{1234567}'": "E0008",
                 "b'é'": "E0009", "b'\\u{41}'": "E0009"}
        for literal, code in lexer.items():
            with self.subTest(literal=literal):
                self.reject(f"module c; fn main() {{ let x = {literal}; }}", code)
        self.reject("module c; fn main() { let x = 'a", "E0008")
        checker = {"'a' + 'b'": "E0102", "'a' *% 'b'": "E0102", "'a' << 1": "E0102",
                   "97 as char": "E0102", "'a' as f64": "E0102",
                   "char.from_u32(0xD800)": "E0501", "char.from_u32(0x110000)": "E0501",
                   "'\\u{1F600}' as u8": "E0501"}
        for expression, code in checker.items():
            with self.subTest(expression=expression):
                self.reject(f"module c; fn main() {{ let x = {expression}; }}", code)
        self.reject("module c; fn main() { let x: char = 97; }", "E0102")
        self.accept("module c; fn main() { let x: char? = char.from_u32(0x10FFFF);"
                    " let y = 'a' == 'b'; let z: u8 = b'\\n'; }")

    def test_char_cast_ir(self):
        # `c as u32` is the scalar itself: no zext / trunc / bitcast, the argument is returned.
        for ir in self.generated_ir("module chars_ir; fn code(c: char): u32 { return c as u32; }"
                                    "fn main(): i32 { return code('*') as i32; }"):
            body = re.search(r"define [^\n]*\$code\(i32 %arg0\)[^\n]*\{\n(.*?)\n\}", ir, re.S)
            self.assertIsNotNone(body, ir)
            self.assertNotRegex(body.group(1), r"zext|sext|trunc|bitcast|icmp|call")
            self.assertIn("ret i32", body.group(1))

    MATCH_VALUE_PROGRAM = (
        "module values;"
        "fn class(c: char): i32 { return match c { 'a'..='z' => 1, 'A'..='Z' => 2,"
        " '0'..='9' | '_' => 3, _ => 0, }; }"
        "fn digit(n: u8): i32 { return match n { 0 => 10, 1 => 11, 2 => 12, 3 => 13, 4 => 14,"
        " 5 => 15, 6..=9 => 16, _ => 0, }; }"
        "fn sign(x: i8): i32 { return match x { -128..=-1 => -1, 0 => 0, 1..=127 => 1, }; }"
        "fn plane(c: char): i32 { match c { '\\u{0}'..='\\u{D7FF}' => { return 1; }"
        " '\\u{E000}'..='\\u{10FFFF}' => { return 2; } } }"
        "fn wide(x: u64): i32 { return match x { 0 | 18446744073709551615 => 1,"
        " 1..=18446744073709551614 => 2, }; }"
        "fn main(): i32 {"
        " let a = class('q') + class('Q') + class('7') + class('_') + class('-');"
        " let b = digit(0) + digit(5) + digit(8) + digit(200);"
        " let c = sign(-128) + sign(0) + sign(127) + sign(-5);"
        " let d = plane('a') + plane('\\u{1F600}');"
        " let e = wide(0) + wide(18446744073709551615) + wide(7);"
        " return a + b + c + d + e; }")

    def test_match_value_run(self):
        # R2 step 2: class 1+2+3+3+0, digit 10+15+16+0, sign -1+0+1-1, plane 1+2, wide 1+1+2.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.MATCH_VALUE_PROGRAM, exit_code=56, mode=mode)

    def test_match_value_rejects(self):
        cases = {"0..=254 => 1,": "E0310", "0..=5 => 1, 5 => 2, _ => 3,": "E0311",
                 "3 | 3 => 1, _ => 2,": "E0311", "_ => 1, 4 => 2,": "E0311",
                 "5..=3 => 1, _ => 2,": "E0312", "0..5 => 1, 4 => 2, _ => 3,": "E0311",
                 "'a' => 1, _ => 2,": "E0102", "256 => 1, _ => 2,": "E0501",
                 "-1 => 1, _ => 2,": "E0501", ".red => 1, _ => 2,": "E0102"}
        for arms, code in cases.items():
            with self.subTest(arms=arms):
                self.reject(f"module m; fn f(x: u8): i32 {{ return match x {{ {arms} }}; }}"
                            " fn main() {}", code)
        self.reject("module m; fn f(c: char): i32 { return match c { '\\u{0}'..='\\u{D7FF}' => 1,"
                    " }; } fn main() {}", "E0310")
        self.reject("module m; fn f(x: u8): i32 { return match &x { _ => 1, }; } fn main() {}",
                    "E0102")
        self.accept("module m; fn f(x: u8): i32 { return match x { 0..=127 => 1, 128..=255 => 2,"
                    " }; } fn main() {}")

    def test_char_lexing_and_value_match_conformance(self):
        # Lane C conformance: quote / backslash escapes, a multi-byte source scalar, `'` inside a
        # comment or text literal, escaped char bounds and or-patterns, negative i64 ranges.
        # esc 39+92+34+34+0+233+39 = 471, it's 4, kind 1+1+2+3+0 = 7, big 1+2+3 = 6 -> 488 - 400.
        program = (
            "module lexing; // it's a comment with a quote\n"
            "fn esc(): i32 { return ('\\'' as i32) + ('\\\\' as i32) + ('\"' as i32)"
            " + ('\\\"' as i32) + ('\\0' as i32) + ('é' as i32) + (b'\\'' as i32); }"
            "fn len(s: std::string::StringView): i32 { return s.byte_len() as i32; }"
            "fn kind(c: char): i32 { return match c { '\\'' | '\"' => 1, '\\\\' => 2,"
            " '\\u{80}'..='\\u{7FF}' => 3, _ => 0, }; }"
            "fn big(x: i64): i32 { return match x { -1000..=-1 => 1, 0 => 2, _ => 3, }; }"
            "fn main(): i32 { return esc() + len(\"it's\") + kind('\\'') + kind('\"')"
            " + kind('\\\\') + kind('é') + kind('x') + big(-1000) + big(0) + big(5) - 400; }")
        self.native(program, exit_code=88)
        rejects = {"-'a' => 1, _ => 2,": "E0003", "'a'..'a' => 1, _ => 2,": "E0312",
                   "'\\u{D800}'..='\\u{DFFF}' => 1, _ => 2,": "E0008",
                   "'a'..='z' | 'm' => 1, _ => 2,": "E0311", "'z'..='a' => 1, _ => 2,": "E0312"}
        for arms, code in rejects.items():
            with self.subTest(arms=arms):
                self.reject(f"module m; fn f(c: char): i32 {{ return match c {{ {arms} }}; }}"
                            " fn main() {}", code)

    def test_l8_half_open_ranges_and_if_let_patterns(self):
        # L8 slice 1: half-open `a..b` range patterns (D-C220) fold to `a..=b-1` for coverage,
        # overlap and lowering; `if let PATTERN = v` (D-C221) is a statement match with a `_`
        # arm for `else`, so variant / value / `else if let` chains work and keep match rules.
        program = (
            "module main;\n"
            "enum Event { quit, damage { amount: i32 }, heal { amount: i32 } }\n"
            "fn digit(c: char): i32 { match c { '0'..='9' => { return 1; } 'a'..'z' => { return 2; }"
            " _ => { return 0; } } }\n"
            "fn bucket(n: u8): i32 { return match n { 0..10 => 1, 10..100 => 2, 100..=255 => 3, }; }\n"
            "fn main(): i32 {\n"
            "let e = Event.damage { amount: 12 }; var total = 0;\n"
            "if let .damage { amount } = e { total += amount; } else { return 1; }\n"
            "let q = Event.quit;\n"
            "if let .damage { amount } = q { return 2; } else if let .quit = q { total += 1; }\n"
            "if let 5..=9 = total { return 3; }\n"
            "let hp = Event.heal { amount: 3 };\n"
            "if let .heal { amount: h } = hp { total += h; }\n"
            "if (digit('7') != 1 || digit('c') != 2 || digit('z') != 0) { return 4; }\n"
            "if (bucket(9) != 1 || bucket(10) != 2 || bucket(99) != 2 || bucket(100) != 3) { return 5; }\n"
            "return total + 26; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, exit_code=42, mode=mode)
        rejects = {
            # half-open coverage stops before the high bound: 255 is uncovered.
            "gap": ("fn f(x: u8): i32 { return match x { 0..255 => 1, }; }", "E0310"),
            "overlap": ("fn f(x: u8): i32 { return match x { 0..10 => 1, 9 => 2, _ => 3, }; }",
                        "E0311"),
            "empty": ("fn f(x: u8): i32 { return match x { 3..3 => 1, _ => 2, }; }", "E0312"),
            "if let wrong scrutinee": ("fn f(x: u8) { if let .quit = x { } }", "E0102"),
            "if let binding scope": ("enum E { a { v: i32 }, b } fn f(e: E): i32 {"
                                     " if let .a { v } = e { } return v; }", "E0100"),
        }
        for label, (body, code) in rejects.items():
            with self.subTest(case=label):
                self.reject("module m; " + body + " fn main() {}", code)
        self.accept("module m; fn f(x: u8): i32 { return match x { 0..128 => 1, 128..=255 => 2, };"
                    " } fn main() {}")

    def test_l8_if_let_literal_word_is_not_a_binding(self):
        # Review carry (slice 1): `true` / `false` / `null` before `=` took the optional-unwrap
        # name form, binding a variable named `true`; they are pattern words, rejected as patterns.
        for word in ("true", "false", "null"):
            with self.subTest(word=word):
                data = self.reject("module m; fn f(b: bool) { if let " + word + " = b { } }"
                                   " fn main() {}", "E0003")
                self.assertIn("expected a pattern", data["diagnostics"][0]["message"], data)

    def test_l8_half_open_range_in_generic_instances(self):
        # Review carry (slice 1): the half-open fold no longer writes `b - 1` into the AST, so every
        # monomorphized instance re-checks and lowers the written bound exactly once.
        program = (
            "module main;\n"
            "fn bucket<T>(x: T, n: u8): i32 { return match n { 0..10 => 1, 10..=255 => 2, }; }\n"
            "fn main(): i32 {\n"
            "if (bucket(1, 9) != 1 || bucket(1, 10) != 2) { return 1; }\n"
            "if (bucket(true, 9) != 1 || bucket(true, 10) != 2) { return 2; }\n"
            "if (bucket('c', 0) != 1 || bucket('c', 255) != 2) { return 3; }\n"
            "return 42; }\n")
        self.native(program, exit_code=42)

    def test_match_value_overlap_names_every_arm(self):
        # [0,10] covers both later arms: 2..=3 is the diagnostic, 5..=6 (not adjacent to
        # [0,10] after sorting) a related location, not silently dropped.
        data = self.reject("module m; fn f(x: u8): i32 { return match x { 0..=10 => 1, 2..=3 => 2,"
                           " 5..=6 => 3, _ => 4, }; } fn main() {}", "E0311")
        related = data["diagnostics"][0]["related"]
        self.assertEqual([r["message"] for r in related],
                         ["earlier pattern (value 2)", "also overlaps (value 5)"], data)

    def test_match_value_overlap_or_pattern_related_once(self):
        # Both alternatives of the later arm overlap 0..=10: one diagnostic, the earlier arm listed
        # once, and the primary arm's second alternative is not an "also overlaps" location.
        data = self.reject("module m; fn f(x: u8): i32 { return match x { 0..=10 => 1, 2 | 5 => 2,"
                           " _ => 4, }; } fn main() {}", "E0311")
        related = data["diagnostics"][0]["related"]
        self.assertEqual([r["message"] for r in related], ["earlier pattern (value 2)"], data)

    def test_match_value_overlap_wide_arm_last(self):
        # The wide arm is last in source: it is the diagnostic, both earlier arms it covers are
        # related (not the wide arm pointing at itself).
        text = ("module m; fn f(x: u8): i32 { return match x { 2..=3 => 1, 5..=6 => 2,"
                " 0..=10 => 3, _ => 4, }; } fn main() {}")
        data = self.reject(text, "E0311")
        diagnostic = data["diagnostics"][0]
        start = diagnostic["primary_span"]["start_byte"]
        self.assertEqual(start, text.index("0..=10"), data)
        related = diagnostic["related"]
        self.assertEqual([r["message"] for r in related],
                         ["earlier pattern (value 2)", "earlier pattern (value 5)"], data)

    def test_match_negative_char_rejected(self):
        data = self.reject("module m; fn f(c: char): i32 { return match c { -'a' => 1, _ => 2, }; }"
                           " fn main() {}", "E0003")
        self.assertIn("negative char literal", data["diagnostics"][0]["message"], data)

    STRING_VIEW_PROGRAM = (
        "module views; import std::string::StringView;"
        "fn count(b: Slice<u8>): usize { return b.len(); }"
        "fn first(b: Slice<u8>): u8 { return b[0]; }"
        "fn size(v: StringView): usize { return v.byte_len(); }"
        "fn label(): std::string::StringView { return \"crux\"; }"
        "fn main(): i32 {"
        " let hello = \"h\\u{E9}llo\\n\"; let v: StringView = \"abc\"; let empty = \"\";"
        " let total = hello.byte_len() + count(v.bytes()) + size(empty) + size(\"xyz\")"
        "   + size(\"abcd\") + label().byte_len();"
        " if (first(\"A\".bytes()) != 65) { return 1; }"
        " if (first(hello.bytes().slice(1, 2)) != 0xC3) { return 2; }"
        " return total as i32; }")

    def test_string_view_run(self):
        # R2 step 3: 7 (h, two-byte e-acute, llo, \n) + 3 + 0 + 3 + 4 + 4 = 21.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.STRING_VIEW_PROGRAM, exit_code=21, mode=mode)

    RAW_TEXT_PROGRAM = (
        'module raw;\r\n'
        'fn main(): i32 {\n'
        '    let one = """He said "hi" now""";\n'           # 16 bytes, quotes kept
        '    let bare = """a\\nb""";\n'                      # 4 bytes: no escapes in raw
        '    let many = """"x """ y"""";\n'                  # 4 quotes hold a 3-quote run: 7 bytes
        '    let block = """\n'
        '        a\n'
        '          b\n'
        '\n'
        '        c "" d\n'
        '        """;\n'                                     # "a\n  b\n\nc \"\" d" = 13 bytes
        '    let crlf = """\r\n        x\r\n        y\r\n        """;\r\n'  # "x\ny" (D561)
        '    if (one.byte_len() != 16) { return 1; }\n'
        '    if (bare.byte_len() != 4 || bare.bytes()[1] != 92) { return 2; }\n'
        '    if (many.byte_len() != 7) { return 3; }\n'
        '    if (block.byte_len() != 13 || block.bytes()[3] != 32) { return 4; }\n'
        '    if (crlf.byte_len() != 3 || crlf.bytes()[1] != 10) { return 5; }\n'
        '    return 42;\n'
        '}\n')

    def test_raw_text_run(self):
        # R2 step 6 F0: raw `"""` literals (C# 11 rules, string-format.md Syntax).
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.RAW_TEXT_PROGRAM, exit_code=42, mode=mode)

    def test_raw_text_rejects(self):
        cases = {
            "unterminated": ('let s = """abc; }', "unterminated raw"),
            "closing run too long": ('let s = """abc""""; }', "exactly as many quotes"),
            "empty single line": ('let s = """""" ; }', "unterminated raw"),
            "text after opening": ('let s = """ x\n    """; }', "starts on the line after"),
            "text before closing": ('let s = """\n    a"""; }', "start their own line"),
            "indentation": ('let s = """\n  a\n    """; }', "closing line's indentation"),
            # Slice 1 review carry: a lone CR as the opening line break slipped through as a
            # newline (D561 says any lone CR is an error).
            "lone CR first break": ('let s = """\r    a\n    """; }', "lone CR"),
            "lone CR in content": ('let s = """\n    a\rb\n    """; }', "lone CR"),
            "no content line": ('let s = """\n    """; }', "at least one content line"),
            "blank line other whitespace": ('let s = """\n    a\n\t\n    """; }',
                                            "closing line's indentation"),
        }
        for name, (body, message) in cases.items():
            with self.subTest(case=name):
                data = self.reject("module raw;\nfn main() {\n    " + body + "\n", "E0007")
                self.assertIn(message, data["diagnostics"][0]["message"], data)

    INTERPOLATED_TEXT_PROGRAM = (
        'module interp;\n'
        'fn main(): i32 {\n'
        '    let joined = "ab" + "cd" + "ef";\n'                    # D601: 6 bytes
        '    let plain = $"x{"y"}z {{}} \\u{41}";\n'                 # "xyz {} A" = 8 bytes
        '    let nested = $"<{$"{"in" + "ner"}!"}>";\n'             # "<inner!>" = 8 bytes
        '    let raw = $"""\n'
        '        q{"r"}\n'
        '          {{s}}\n'
        '        """;\n'                                             # "qr\n  {s}" = 8 bytes
        '    let empty = $"";\n'
        '    if (joined.byte_len() != 6 || joined.bytes()[5] != 102) { return 1; }\n'
        '    if (plain.byte_len() != 8 || plain.bytes()[4] != 123 || plain.bytes()[7] != 65) { return 2; }\n'
        '    if (nested.byte_len() != 8 || nested.bytes()[6] != 33) { return 3; }\n'
        '    if (raw.byte_len() != 8 || raw.bytes()[2] != 10 || raw.bytes()[5] != 123) { return 4; }\n'
        '    if (empty.byte_len() != 0) { return 5; }\n'
        '    return 42;\n'
        '}\n')

    def test_interpolated_text_folds(self):
        # R2 step 6 F0 slice 2: const `+` (D601) and const interpolation (D607) fold to one
        # static literal: the IR holds the joined bytes and no runtime concatenation.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.INTERPOLATED_TEXT_PROGRAM, exit_code=42, mode=mode)
        source = WORK / "interp_fold.cx"
        source.write_text('module interp_fold;\nfn main(): i32 {\n    let s = $"he{"ll" + "o_"}fold";\n'
                          '    if (s.byte_len() == 10) { return 9; }\n    return 1;\n}\n')
        executable = WORK / ("interp_fold" + (".exe" if os.name == "nt" else ""))
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 9)
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = "".join(slot_ir(path.parent) for path in records)
        folded = "".join("\\%02x" % b for b in b"hello_fold\0")
        self.assertIn('@.text.0 = private unnamed_addr constant [11 x i8] c"' + folded + '"', ir)
        self.assertNotIn("@.text.1", ir, "segments must fold into one static literal")

    def test_text_plus_parenthesised_folds(self):
        # Step 6 slice 2 review carry: a parenthesised const `+` chain on either side of `+`
        # folded to E0102 ("operator requires numeric operands") instead of one literal.
        self.native('module paren_plus;\nfn main(): i32 {\n'
                    '    let s = ("a" + "b") + ("c" + "d");\n'
                    '    let t = (("x" + $"{"y"}") + "z") + ("" + ("w" + "v"));\n'
                    '    if (t.byte_len() != 5 || t.bytes()[4] != 118) { return 1; }\n'
                    '    if (s.byte_len() != 4 || s.bytes()[3] != 100) { return 2; }\n'
                    '    return 42;\n}\n', exit_code=42)
        data = self.reject('module paren_plus;\nfn main() {\n    let a = "x";\n'
                           '    let s = ("y" + "z") + a;\n}\n', "E0102")
        self.assertIn("constant text (D601)", data["diagnostics"][0]["message"], data)

    def test_interpolated_hole_comments(self):
        # Step 6 slice 2 review nit: comments inside a hole are trivia (C#); a `}` or `"` in
        # them used to end the hole or open a literal.
        self.native('module hole_comments;\nfn main(): i32 {\n'
                    '    let a = $"<{"x" /* } " */ + "y"}>";\n'
                    '    let b = $"{"z" // }"\n    }!";\n'
                    '    if (a.byte_len() != 4 || a.bytes()[2] != 121) { return 1; }\n'
                    '    if (b.byte_len() != 2 || b.bytes()[1] != 33) { return 2; }\n'
                    '    return 42;\n}\n', exit_code=42)
        data = self.reject('module hole_comments;\nfn main() {\n    let s = $"{"a" /* }";\n}\n',
                           "E0006")
        self.assertIn("unterminated block comment", data["diagnostics"][0]["message"], data)

    def test_interpolated_nesting_bounded(self):
        # R2 phase-end security review (docs/audits/2026-11-21-r2-security.md T2): hole
        # nesting recursed in the scan without a bound (stack blowup / multi-minute rescans);
        # the stack-derived nesting limit stops it at the first lexer scan.
        for depth, tail in ((200_000, '"x"' + '}"' * 200_000), (500_000, "")):
            with self.subTest(depth=depth, closed=bool(tail)):
                data = self.reject("module nest;\nfn main() {\n    let s = " + '$"{' * depth +
                                   tail + ";\n}\n", "E0002")
                self.assertIn("interpolated literal nesting", data["diagnostics"][0]["message"])

    def test_interpolated_nesting_linear(self):
        # Audit T3: each parse level re-scanned (and copied) everything inside it, O(size x
        # depth): 100 levels around 10 MB took 35 s Debug. One shared scan per literal: < 1 s.
        source = self.fixture("module nest;\nfn main(): i32 {\n    let s = " + '$"{' * 200 +
                              '"' + "a" * 2_000_000 + '"' + '}"' * 200 +
                              ";\n    return s.byte_len() as i32;\n}\n")
        result = self.invoke("check", source, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertLess(self.last_cpu, 6.0, "nested interpolation must check in linear time")

    def test_raw_interpolated_nesting_linear(self):
        # R2 review: the raw `$"""` branch still copied (and masked) everything inside it at
        # each level, O(size x depth): this input took 10.6 s Debug. Holes now mask to one
        # marker byte, so each level touches only its own text: linear.
        source = self.fixture("module nest;\nfn main(): i32 {\n    let s = " +
                              '$"""{' * 200 + '"' + "a" * 4_000_000 + '"' + '}"""' * 200 +
                              ";\n    return s.byte_len() as i32;\n}\n")
        result = self.invoke("check", source, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertLess(self.last_cpu, 6.0, "nested raw interpolation must check in linear time")

    def test_text_diagnostic_spans(self):
        # Step 6 slice 2 review nit: escape / segment errors point at the real offset inside
        # the literal (were the literal's start; raw `$"""` drifted after the first hole).
        cases = {
            "plain escape": ('    let s = "ab\\q";\n', 3, 16),
            "segment escape": ('    let s = $"ab{"x"}c\\q";\n', 3, 23),
            "raw after hole": ('    let s = $"""\n        {"x" +\n  "y"}z\n      b\n        """;\n',
                               6, 1),
        }
        for name, (body, line, column) in cases.items():
            with self.subTest(case=name):
                data = self.reject("module spans;\nfn main() {\n" + body + "}\n", "E0007")
                span = data["diagnostics"][0]["primary_span"]
                self.assertEqual((span["start_line"], span["start_column"]), (line, column), data)
        # Masked raw `$"""` holes are one byte each (r2-7-end): a span past a hole maps back
        # over the whole hole, and past multi-byte UTF-8 (byte offsets, character columns).
        ranges = {
            "closing line hole": ('    let s = $"""\n        a\n      {"x"}""";\n', 5, 1, 12),
            "after utf8 + hole": ('    let s = $"""\n        a\n      é{"x"}中""";\n',
                                  5, 1, 14),
            "line after utf8": ('    let s = $"""\n        é{"x"}中\n      b\n        """;\n',
                                5, 1, 8),
        }
        for name, (body, line, start, end) in ranges.items():
            with self.subTest(case=name):
                data = self.reject("module spans;\nfn main() {\n" + body + "}\n", "E0007")
                span = data["diagnostics"][0]["primary_span"]
                self.assertEqual((span["start_line"], span["start_column"], span["end_line"],
                                  span["end_column"]), (line, start, line, end), data)

    def test_raw_interpolated_marker_byte(self):
        # U+0001 marks a masked hole: one in the raw literal's own text is refused, one inside a
        # hole (plain, raw, nested `$"""` hole, comment) belongs to that hole and is fine.
        data = self.reject('module marker;\nfn main() {\n    let s = $"""a\x01{"x"}b""";\n}\n',
                           "E0007")
        self.assertIn("cannot hold U+0001", data["diagnostics"][0]["message"])
        holes = {
            "plain": '$"""a{"\x01"}b"""',
            "raw": '$"""a{"""\x01"""}b"""',
            "nested": '$"""a{$"""c{"\x01"}"""}b"""',
            "comment": '$"""a{/*\x01*/"x"}b"""',
        }
        for name, literal in holes.items():
            with self.subTest(case=name):
                source = self.fixture("module marker;\nfn main() {\n    let s = " + literal +
                                      ";\n}\n")
                result = self.invoke("check", source, "--format", "json")
                self.assertEqual(result.returncode, 0, self.envelope(result))

    def test_interpolated_text_rejects(self):
        cases = {
            "runtime hole": ('let n = 3; let s = $"{n}"; }', "E0901", "runtime interpolation"),
            "runtime plus": ('let a = "x"; let s = "y" + a; }', "E0102", "constant text (D601)"),
            "number plus": ('let s = "y" + 1; }', "E0102", "expected StringView, found i32"),
            "format": ('let s = $"{"a":X4}"; }', "E0901", "alignment and format"),
            "alignment": ('let s = $"{"a",5}"; }', "E0901", "alignment and format"),
            "empty hole": ('let s = $"{}"; }', "E0007", "needs an expression"),
            "lone close": ('let s = $"a}b"; }', "E0007", "written '}}'"),
            "unterminated hole": ('let s = $"{("a"; }', "E0007", "unterminated interpolation hole"),
            "unterminated": ('let s = $"""abc;', "E0007", "unterminated interpolated"),
            "newline in text": ('let s = $"a\n"; }', "E0007", "unescaped newline"),
            "bad hole": ('let s = $"{"a" "b"}"; }', "E0003", "interpolation hole"),
        }
        for name, (body, code, message) in cases.items():
            with self.subTest(case=name):
                data = self.reject("module interp;\nfn main() {\n    " + body + "\n", code,
                                   "unsupported" if code == "E0901" else "error")
                self.assertIn(message, data["diagnostics"][0]["message"], data)

    def test_string_view_reference_receiver(self):
        # `&StringView` answers .byte_len() / .bytes() like `&T[N]` answers .len() (auto-deref).
        program = ("module views_ref; import std::string::StringView;"
                   "fn f(s: &std::string::StringView): usize { return s.byte_len(); }"
                   "fn count(b: Slice<u8>): usize { return b.len(); }"
                   "fn g(s: &StringView): usize { return count(s.bytes()); }"
                   "fn main(): i32 { let v = \"abcd\"; return (f(&v) + g(&v)) as i32; }")
        self.native(program, exit_code=8)

    def test_string_view_rejects(self):
        cases = {
            # Naming the type needs the import; literals do not.
            "fn f(s: StringView) {} fn main() {}": "E0100",
            # Literal bytes are immutable through the shared view.
            "fn set(b: Slice<u8>) { b[0] = 1; } fn main() { set(\"ab\".bytes()); }": "E0104",
            "fn main() { let n = \"abc\" as usize; }": "E0102",
            "fn main() { let x = \"a\" == \"b\"; }": "E0102",
            "fn main() { let x: i32 = -\"5\"; }": "E0102",
            "fn main() { let a: u8[\"x\"] = []; }": "E0102",
            "fn main() { let n = \"abc\".len(); }": "E0102",
            # D555: StringView is a borrowed type: no struct / enum fields, `own`, arrays.
            "import std::string::StringView; struct N { name: StringView; } fn main() {}": "E0204",
            "import std::string::StringView; struct N { name: StringView?; } fn main() {}": "E0204",
            "import std::string::StringView; enum E { a { name: StringView } } fn main() {}": "E0204",
            "import std::string::StringView; fn f(x: own StringView) {} fn main() {}": "E0204",
            "fn main() { let n = \"abc\".byte_len(1); }": "E0102",
        }
        for body, code in cases.items():
            with self.subTest(body=body):
                self.reject("module s; " + body, code)
        self.reject("module s; import std::string::StringView;"
                    " fn main() { let a: StringView[2] = [\"a\", \"b\"]; }", "E0901", "unsupported")

    @staticmethod
    def utf8_vector_program():
        # R2 step 4: tests/vectors/utf8.json -> one Crux program; main returns the 1-based index
        # of the first failing vector (decode vectors first, then encode), 0 when all pass.
        vectors = json.loads((ROOT / "tests/vectors/utf8.json").read_text(encoding="utf-8"))
        kinds = vectors["kinds"]
        arms = " ".join(f".{kind} => {i}," for i, kind in enumerate(kinds))

        def array(name, element, values):
            items = ", ".join(str(v) for v in values)
            return f"var {name}: {element}[{len(values)}] = [{items}];"

        checks = []
        for index, case in enumerate(vectors["decode"], 1):
            data = [int(x, 16) for x in case["hex"].split()]
            error = case["error"]
            valid = "true" if error is None else "false"
            offset = error["offset"] if error else 0
            kind = kinds.index(error["kind"]) if error else 0
            checks.append(f"{{ {array('b', 'u8', data)} {array('w', 'u32', case['scalars'])}"
                          f" if (!check(&b, &w, {valid}, {offset}, {kind})) {{ return {index}; }} }}")
        base = len(vectors["decode"])
        for index, case in enumerate(vectors["encode"], base + 1):
            data = [int(x, 16) for x in case["hex"].split()]
            checks.append(f"{{ {array('w', 'u8', data)}"
                          f" if (!encoded('\\u{{{case['scalar']:X}}}', &w)) {{ return {index}; }} }}")
        return (
            "module utf8_vectors; import std::string::utf8;"
            f"fn kind_id(k: utf8::Utf8ErrorKind): i32 {{ return match k {{ {arms} }}; }}"
            "fn check(b: Slice<u8>, want: Slice<u32>, valid: bool, offset: usize, kind: i32): bool {"
            " if (utf8::validate(b) != valid) { return false; }"
            " if let e = utf8::first_error(b) {"
            "  if (valid || e.offset != offset || kind_id(e.kind) != kind) { return false; }"
            " } else if (!valid) { return false; }"
            " if let n = utf8::scalar_count(b) { if (!valid || n != want.len()) { return false; } }"
            " else if (valid) { return false; }"
            " var at: usize = 0; var i: usize = 0;"
            " while (i < want.len()) {"
            "  if let d = utf8::decode_next(b, at) {"
            "   if (d.scalar as u32 != want[i]) { return false; } at += d.length;"
            "  } else { return false; }"
            "  i += 1; }"
            " if (valid && at != b.len()) { return false; }"
            " if (!valid && at != offset) { return false; }"
            " if let d = utf8::decode_next(b, at) { return false; }"
            " return true; }"
            "fn encoded(c: char, want: Slice<u8>): bool {"
            " var out: u8[4] = [0; 4];"
            " let n = utf8::encode(c, &mut out);"
            " if (n != want.len() || utf8::encoded_len(c) != n) { return false; }"
            " var i: usize = 0;"
            " while (i < n) { if (out[i] != want[i]) { return false; } i += 1; }"
            " var short: u8[4] = [0; 4];"
            " if (utf8::encode(c, (&mut short).slice(0, n - 1)) != 0 || short[0] != 0) {"
            "  return false; }"
            " if let d = utf8::decode_next(&out, 0) { return d.scalar == c && d.length == n; }"
            " return false; }"
            "fn main(): i32 {" + " ".join(checks) + " return 0; }")

    def test_utf8_vectors(self):
        # R2 step 4: std::string::utf8 against the shared RFC 3629 vectors, O0 + O2.
        program = self.utf8_vector_program()
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, exit_code=0, mode=mode)

    def test_utf8_literal_bytes(self):
        # A literal's bytes reach utf8 as a call argument (D547: no `let b = s.bytes();` yet).
        program = ("module utf8_literal; import std::string::utf8;"
                   "fn main(): i32 {"
                   " if (!utf8::validate(\"h\\u{E9}llo \\u{1F600}\".bytes())) { return 100; }"
                   " if let n = utf8::scalar_count(\"h\\u{E9}llo \\u{1F600}\".bytes()) {"
                   "  return n as i32; }"
                   " return 101; }")
        self.native(program, exit_code=7)

    UTF8_VIEW_PROGRAM = (
        "module utf8_view; import std::string::StringView; import std::string::utf8;"
        "fn size(text: StringView): usize { return text.byte_len(); }"
        "fn measure(b: Slice<u8>): usize fails utf8::Utf8Error {"
        " return ok(size(try utf8::view(b)) + (try utf8::view(b)).byte_len()); }"
        "fn main(): i32 {"
        " let word: u8[4] = [0x63, 0xC3, 0xA9, 0x21];"
        " let n = match measure(word.slice(0, 4)) { ok(n) => n, err(e) => 0, };"
        " if (n != 8) { return 1; }"
        # 0xED 0xA0 = an encoded surrogate at offset 2.
        " let bad: u8[4] = [0x61, 0x62, 0xED, 0xA0];"
        " return match measure(bad.slice(0, 4)) {"
        "  ok(n) => 2,"
        "  err(e) => (e.offset as i32) + 40, }; }")

    def test_utf8_view_run(self):
        # R2 step 5: view validates then retypes (no copy); invalid bytes fail with the offset.
        program = self.UTF8_VIEW_PROGRAM
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, exit_code=42, mode=mode)

    def test_unsafe_fn_rules(self):
        # D556: calling an unsafe fn needs an unsafe block; an unsafe fn body is not one (spec 15).
        unsafe_fn = "module m; unsafe fn raw(): i32 { return 1; }"
        self.accept(unsafe_fn + " fn main() { unsafe { let x = raw(); } }")
        self.accept(unsafe_fn + " unsafe fn outer(): i32 { unsafe { return raw(); } } fn main() {}")
        data = self.reject(unsafe_fn + " fn main() { let x = raw(); }", "E0830")
        self.assertIn("unsafe", data["diagnostics"][0]["message"], data)
        self.reject(unsafe_fn + " unsafe fn outer(): i32 { return raw(); } fn main() {}", "E0830")
        self.reject(unsafe_fn + " fn main() { unsafe { } let x = raw(); }", "E0830")
        # D687 (H2.5): the retype is a general unsafe operation (raw-memory.md list item 9):
        # any unit that imports StringView (any alias) calls it inside `unsafe { }`, else E0830.
        # Old (D556 std-only): E0110 in both.
        retype = ("fn n(t: SV): usize { return t.byte_len(); }"
                  "fn main(): i32 { var b: u8[2] = [65, 66]; let s = b.slice(0, 2);")
        head = "module m; import std::string::StringView as SV; "
        self.native(head + retype + " unsafe { return n(SV.from_utf8_unchecked(s)) as i32; } }",
                    exit_code=2)
        data = self.reject(head + retype + " return n(SV.from_utf8_unchecked(s)) as i32; }",
                           "E0830")
        self.assertIn("from_utf8_unchecked", data["diagnostics"][0]["message"], data)
        # The result is a transient view like `utf8::view`'s (D557): it drops the slice's loan,
        # so binding or returning it is E0902 (old: accepted, returned a view of a dead array).
        for body in ("fn f(): SV { var b: u8[2] = [72, 105]; let s = b.slice(0, 2);"
                     " unsafe { return SV.from_utf8_unchecked(s); } }",
                     "fn f(): usize { var b: u8[2] = [72, 105]; let s = b.slice(0, 2);"
                     " unsafe { let v = SV.from_utf8_unchecked(s); return v.byte_len(); } }"):
            with self.subTest(body=body):
                self.reject(head + body + " fn main() {}", "E0902", "unsupported")
        # Without the import the spelling stays an unknown alias (std's bare name is std-only).
        self.reject("module m; fn main() { var b: u8[1] = [65];"
                    " unsafe { let v = StringView.from_utf8_unchecked(b.slice(0, 1)); } }",
                    "E0110")

    def test_utf8_view_cannot_escape(self):
        # D557: the borrow engine does not track a StringView's loan yet, so a view of borrowed
        # bytes cannot be bound or returned (returning a view of a local array would dangle).
        head = ("module m; import std::string::StringView; import std::string::utf8;"
                "fn size(t: StringView): usize { return t.byte_len(); }"
                "fn count(b: Slice<u8>): usize { return b.len(); }")
        cases = [
            "fn f(b: Slice<u8>): StringView fails utf8::Utf8Error { return ok(try utf8::view(b)); }",
            "fn f(): StringView fails utf8::Utf8Error { let a: u8[1] = [65];"
            " return ok(try utf8::view(a.slice(0, 1))); }",
            "fn f(b: Slice<u8>): usize fails utf8::Utf8Error { let v = try utf8::view(b);"
            " return ok(size(v)); }",
            "fn f(b: Slice<u8>): usize { let r = utf8::view(b); return 0; }",
            "fn pass(t: StringView): StringView { return t; }"
            " fn f(b: Slice<u8>): usize fails utf8::Utf8Error {"
            " let v = pass(try utf8::view(b)); return ok(0); }",
            "fn f(b: Slice<u8>): usize fails utf8::Utf8Error {"
            " return ok(count((try utf8::view(b)).bytes())); }",
        ]
        for body in cases:
            with self.subTest(body=body):
                self.reject(head + body + " fn main() {}", "E0902", "unsupported")

    def test_mut_ref_to_view_rejected(self):
        # D558: a transient view passed to a callee that holds `&mut StringView` could be stored
        # through it (`*out = t`) and dangle once the caller's array dies. No `&mut` / `SliceMut`
        # of a view-holding type until StringView carries loans.
        head = ("module m; import std::string::StringView; import std::string::utf8;")
        for param in ("&mut StringView", "&mut StringView?"):
            with self.subTest(param=param):
                self.reject(head + f"fn put(out: {param}, t: StringView) {{ *out = t; }}"
                            " fn main() {}", "E0901", "unsupported")
        self.reject(head + "fn f(out: &mut StringView): usize fails utf8::Utf8Error"
                    " { var arr: u8[3] = [97, 98, 99];"
                    " discard try utf8::view(arr.slice(0, 3)); return ok(0); }"
                    " fn main() {}", "E0901", "unsupported")
        # shared references to a view stay legal
        self.accept(head + "fn size(t: &StringView): usize { return t.byte_len(); } fn main() {}")

    def test_utf8_std_resolution(self):
        # D549: a local std/ module tree still wins; a missing std module names the shipped root.
        self.reject("module m; import std::string::nothing_here; fn main() {}", "E0110")
        self.accept("module m; import std::string::utf8::validate;"
                    " fn main() { var b: u8[1] = [65]; let ok = validate(&b); }")

    def test_string_view_static_provenance(self):
        # D427: a literal view's bytes borrow the static-text root (program lifetime, read-only):
        # index, len, a bound view and a returned view pass; 8 + 3 + 4 + 5 = 20.
        program = ("module views_static; fn lit(p: &i32): Slice<u8> { return \"xyz\".bytes(); }"
                   " fn main(): i32 { let a = \"abc\".bytes()[1]; let n = \"abc\".bytes().len();"
                   " let s = \"hello\"; let b = s.bytes(); let c = b[0]; let x: i32 = 1;"
                   " let l = lit(&x); return (a as i32) - 90 + (n as i32) + (c as i32) - 100"
                   " + (l[0] as i32) - 115; }")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, exit_code=20, mode=mode)
        self.accept(program, env={"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1"})
        self.accept(program, env={"CRUX_INTERNAL_BORROW_DENSE": "1"})
        # parens are a flag, not a node: still the literal origin. D430: a `let` bound directly
        # to a literal keeps the literal origin, so its bytes may be returned.
        for accepted in ("fn main(): i32 { return ((\"abc\")).bytes()[0] as i32; }",
                         "fn f(p: &i32): Slice<u8> { let v = \"abc\"; return v.bytes(); }"
                         " fn main() {}"):
            for env in (None, {"CRUX_INTERNAL_BORROW_DENSE": "1"}):
                with self.subTest(accepted=accepted, dense=bool(env)):
                    self.accept("module s; " + accepted, env=env)
        cases = {
            # writes through the static view stay rejected
            "fn main() { let b = \"abc\".bytes(); b[0] = 1; }": "E0104",
            # static provenance never leaks to a local array's view: its loan still conflicts
            "fn main() { var arr: u8[3] = [1, 2, 3]; let s = arr.slice(0, 3); arr[0] = 5;"
            " discard s[0]; }": "E0202",
            "fn f(c: bool) { var arr: u8[3] = [1, 2, 3]; var s = \"ab\".bytes();"
            " if (c) { s = arr.slice(0, 2); } arr[0] = 5; discard s[0]; } fn main() {}": "E0202",
            # nor to a returned local view
            "fn f(p: &i32): Slice<u8> { var arr: u8[2] = [1, 2]; return arr.slice(0, 2); }"
            " fn main() {}": "E0204",
            # D429: static provenance is keyed on literal ORIGIN, never the StringView type:
            # a parameter view's bytes borrow the parameter
            "import std::string::StringView; fn f(s: StringView, p: &i32): Slice<u8>"
            " { return s.bytes(); } fn main() {}": "E0204",
            # D430: only an immutable `let` keeps the literal origin; a `var` view borrows itself
            "fn f(p: &i32): Slice<u8> { var v = \"abc\"; return v.bytes(); } fn main() {}": "E0204",
            # a shadowing `let` gets a fresh symbol: the param-bound view loses the static origin
            "import std::string::StringView; fn f(s: StringView, p: &i32): Slice<u8>"
            " { let v = \"abc\"; if (true) { let v = s; return v.bytes(); } return v.bytes(); }"
            " fn main() {}": "E0204",
        }
        # reassigning the literal-bound `let` is refused before the borrow checker sees it
        self.reject("module s; fn f(p: &i32): Slice<u8> { let v = \"abc\"; v = \"de\";"
                    " return v.bytes(); } fn main() {}", "E0104")
        # a non-place view (call result) is refused: bind the view first
        computed = ("module s; import std::string::StringView; fn g(): StringView"
                    " { return \"a\"; } fn main() { let b = g().bytes(); }")
        for env in (None, {"CRUX_INTERNAL_BORROW_DENSE": "1"}):
            with self.subTest(computed=True, dense=bool(env)):
                data = self.reject(computed, "E0902", status="unsupported", env=env)
                self.assertIn("bind the view first",
                              " ".join(d["message"] for d in data["diagnostics"]), data)
        for body, code in cases.items():
            for env in (None, {"CRUX_INTERNAL_SPARSE_CROSSCHECK": "1"},
                        {"CRUX_INTERNAL_BORROW_DENSE": "1"}):
                with self.subTest(body=body, crosscheck=bool(env)):
                    self.reject("module s; " + body, code, env=env)

    def test_string_view_ir(self):
        # One private NUL-terminated constant per distinct literal (identical literals share
        # it) and the view is {ptr, len} built from it: no allocation call.
        text = ("module views_ir; fn size(b: Slice<u8>): usize { return b.len(); }"
                "fn main(): i32 { return (size(\"abc\".bytes()) + size(\"abc\".bytes())"
                " + \"de\".byte_len()) as i32; }")
        for ir in self.generated_ir(text):
            abc = r'private unnamed_addr constant \[4 x i8\] c"\\61\\62\\63\\00"'
            self.assertEqual(len(re.findall(abc, ir)), 1, ir)
            self.assertRegex(ir, r'private unnamed_addr constant \[3 x i8\] c"\\64\\65\\00"')
            body = re.search(r"define [^\n]*\$main\(\)[^\n]*\{\n(.*?)\n\}", ir, re.S)
            self.assertIsNotNone(body, ir)
            self.assertRegex(body.group(1), r"insertvalue \{ ptr, i64 \} [^\n]*, i64 3, 1")
            self.assertNotIn("crux_allocate", body.group(1))

    def test_match_value_switch_ir(self):
        # Literal arms (more than switch_chain_limit = 4) -> one `switch`; the range -> sub + ule.
        for ir in self.generated_ir(self.MATCH_VALUE_PROGRAM):
            body = re.search(r"define [^\n]*\$digit\(i8 %arg0\)[^\n]*\{\n(.*?)\n\}", ir, re.S)
            self.assertIsNotNone(body, ir)
            self.assertRegex(body.group(1), r"switch i8 ")
            self.assertRegex(body.group(1), r"icmp ule i8 ")

    def test_int128_lowering(self):
        # R1d step 3: i128 / u128 arithmetic, shifts (D48), casts (D51), aggregates and
        # Direct-word results (D47) lower, run and trap like every other width.
        umax, imin = 2**128-1, 2**127
        imax = imin-1
        fns = ("fn add(a:i128,b:i128):i128{return a+b;} fn uadd(a:u128,b:u128):u128{return a+b;}"
               "fn sub(a:i128,b:i128):i128{return a-b;} fn usub(a:u128,b:u128):u128{return a-b;}"
               "fn mul(a:i128,b:i128):i128{return a*b;} fn umul(a:u128,b:u128):u128{return a*b;}"
               "fn neg(a:i128):i128{return -a;} fn sd(a:i128,b:i128):i128{return a/b;}"
               "fn shl(a:u128,n:u32):u128{return a<<n;} fn sar(a:i128,n:i128):i128{return a>>n;}"
               "fn ushr(a:u128,n:u128):u128{return a>>n;} fn nshl(a:i64,n:u128):i64{return a<<n;}"
               "fn bshl(a:i128,n:i8):i128{return a<<n;}"
               "fn tol(a:i128):i64{return a as i64;} fn toul(a:u128):u64{return a as u64;}"
               "fn wide(a:i64):u128{return a as u128;} fn itou(a:i128):u128{return a as u128;}"
               "fn utoi(a:u128):i128{return a as i128;} fn dtoi(a:f64):i128{return a as i128;}"
               "fn dtou(a:f64):u128{return a as u128;} fn ftou(a:f32):u128{return a as u128;}"
               "fn ftoi(a:f32):i128{return a as i128;} fn utof(a:u128):f32{return a as f32;}"
               "fn utod(a:u128):f64{return a as f64;}")
        checks = [f"add({imax},-1)=={imax-1}", f"uadd({umax-1},1)=={umax}", f"sub(-{imax},1)==-{imin}",
                  f"usub({umax},{umax})==0", f"mul(-{2**63},{2**64})==-{imin}",
                  f"umul({2**64+1},{2**64-1})=={umax}", f"neg({imax})==-{imax}",
                  f"shl(1,127)=={2**127}", f"sar(-{imin},127)==-1", f"ushr({umax},127)==1",
                  "nshl(1,62)==4611686018427387904", f"bshl(1,126)=={2**126}",
                  f"tol(-{2**63})==-{2**63}", f"toul({2**64-1})=={2**64-1}", f"wide(5)==5",
                  f"itou({imax})=={imax}", f"utoi({imax})=={imax}", f"dtoi(-1e30)<-{10**29}",
                  "dtou(1e38)>0", "ftou(3.0e38)>0", f"ftoi(-1.0e38)<0", f"utod({umax})>1.0e38",
                  f"utof({2**128-2**104})>3.0e38"]
        body = "".join(f"if(!({c})){{return {i+1};}}" for i, c in enumerate(checks))
        traps = [
            (f"add({imax},1)", "P0001"), (f"uadd({umax},1)", "P0001"), (f"sub(-{imin},1)", "P0001"),
            ("usub(0,1)", "P0001"), (f"mul({2**64},{2**63})", "P0001"), (f"umul({2**64},{2**64})", "P0001"),
            (f"neg(-{imin})", "P0001"), (f"sd(-{imin},-1)", "P0001"), ("sd(1,0)", "P0002"),
            ("shl(1,128)", "P0003"), ("sar(1,-1)", "P0003"), (f"ushr(1,{2**127})", "P0003"),
            ("nshl(1,64)", "P0003"), ("bshl(1,-1)", "P0003"),
            (f"tol({2**63})", "P0004"), (f"toul({2**64})", "P0004"), ("wide(-1)", "P0004"),
            ("itou(-1)", "P0004"), (f"utoi({imin})", "P0004"), ("dtoi(1e39)", "P0004"),
            ("dtou(-1.0)", "P0004"), ("dtou(1e39)", "P0004"), ("ftoi(-2.0e38)", "P0004"),
            ("ftou(-1.0)", "P0004"), (f"utof({2**128-2**103})", "P0004"), (f"utof({umax})", "P0004"),
        ]
        aggregates = ("enum E{bad,} enum P{none,big{v:i128},} struct S{a:u8;b:i128;}"
                      f"fn opt(f:bool):i128?{{if(f){{return -{imin};}}return null;}}"
                      f"fn res(f:bool):Result<u128,E>{{if(f){{return ok({umax});}}return err(.bad);}}"
                      f"fn arr(a:i128[4]):i128[4]{{var b=a;b[3]=b[0]+b[1];return b;}}"
                      f"fn st(s:S):S{{return S{{a:s.a+1,b:s.b-1}};}}"
                      f"fn pay(f:bool):P{{if(f){{return .big{{v:{imax}}};}}return .none;}}"
                      f"fn agg():i32{{if let v=opt(true){{if(v!=-{imin}){{return 1;}}}}else{{return 2;}}"
                      "if let w=opt(false){discard w;return 3;}"
                      f"let r=match res(true){{ok(u)=>u,err(_)=>0,}};if(r!={umax}){{return 4;}}"
                      f"let a=arr([1,{2**100},3,4]);if(a[3]!={2**100+1}){{return 5;}}"
                      f"let s=st(S{{a:1,b:-{imax}}});if(s.a!=2 || s.b!=-{imin}){{return 6;}}"
                      f"let p=match pay(true){{.big{{v}}=>v,.none=>0,}};if(p!={imax}){{return 7;}}"
                      "return 0;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(f"module wide_ops; {fns} {aggregates} fn main():i32{{{body}let g=agg();"
                            "if(g!=0){return 100+g;}return 42;}", 42, mode=mode)
                for call, code in traps:
                    with self.subTest(call=call):
                        self.native(f"module wide_trap; {fns} fn main():i32{{let x={call};return 0;}}",
                                    panic=code, mode=mode)
        # Storage bound: i128? is 32 bytes, so [32768] is exactly 1 MiB.
        self.accept("module wide_store; fn take(v:(i128?)[32768]){discard v;} fn main(){}")
        self.reject("module wide_store; fn take(v:(i128?)[32769]){discard v;} fn main(){}", "E0002")
        # D47: results count 8-byte words; {i128, i128} = 4 words -> sret, {i128, u64} = 3 -> Direct.
        source = self.fixture("module wide_abi; struct Two{a:i128;b:i128;} struct Mix{a:i128;b:u64;}"
                              "fn two():Two{return Two{a:1,b:2};} fn mix():Mix{return Mix{a:1,b:2};}"
                              "fn main():i32{let t=two();let m=mix();return (t.a+t.b) as i32+m.b as i32;}")
        executable = source.parent / ("abi.exe" if os.name == "nt" else "abi")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 5)
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = slot_ir(records[0].parent)
        self.assertRegex(ir, r"define [^\n]*void @[^\n(]*two\(ptr [^\n]*sret")
        self.assertRegex(ir, r"define [^\n]*%crux_user_wide_abi\.Mix @[^\n(]*mix\(\)")

    def test_wrapping_operators_all_widths(self):
        # R1d step 4 (D49): `+% -% *%`, unary `-%` and compound forms wrap mod 2^bits at every
        # width, folded constants (never E0501) and run time agree, O0 + O2.
        def wrap(v, bits, signed):
            v &= (1 << bits) - 1
            return v - (1 << bits) if signed and v >> (bits - 1) else v
        fns, body = [], []
        for name, bits, signed in [(f"{s}{b}", b, s == "i") for s in "iu" for b in (8, 16, 32, 64, 128)] + \
                [("isize", 64, True), ("usize", 64, False)]:
            low, high = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
            t = name
            fns.append(f"fn add_{t}(a:{t},b:{t}):{t}{{return a+%b;}} fn sub_{t}(a:{t},b:{t}):{t}{{return a-%b;}}"
                       f"fn mul_{t}(a:{t},b:{t}):{t}{{return a*%b;}} fn neg_{t}(a:{t}):{t}{{return -%a;}}"
                       f"fn cmp_{t}(a:{t},b:{t}):{t}{{var v=a;v+%=b;v-%=b;v-%=b;v*%=3;return v;}}")
            minus_one = -1 if signed else high
            checks = [(f"add_{t}({high},1)", low), (f"sub_{t}({low},1)", high),
                      (f"mul_{t}({high},{high})", wrap(high * high, bits, signed)),
                      (f"neg_{t}({low})", low), (f"neg_{t}(1)", minus_one),
                      (f"cmp_{t}({high},{2 if signed else 1})", wrap((high - 2) * 3 if signed else (high - 1) * 3,
                                                                     bits, signed))]
            if signed:
                checks.append((f"mul_{t}({low},-1)", low))
            folded = [(f"{high}+%1", low), (f"{low}-%1", high), (f"-%({low})", low),
                      (f"{high}*%{high}", wrap(high * high, bits, signed))]
            if signed:
                folded.append((f"{low}*%-1", low))
            else:
                folded.append(("0-%1", high))
            for call, value in checks:
                body.append(f"if({call}!={value}){{return {len(body) + 1};}}")
            for expr, value in folded:
                body.append(f"let c{len(body)}:{t}={expr};if(c{len(body)}!={value}){{return {len(body) + 1};}}")
        program = f"module wrapping; {''.join(fns)} fn main():i32{{{''.join(body)}return 42;}}"
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # Folded constants never E0501; checked forms still do.
        self.accept("module wrap_const; const A:i8=127+%1; const B:u128=0-%1; fn main(){}")
        self.reject("module wrap_const; const A:i8=127+1; fn main(){}", "E0501")
        for bad in ("fn f(a:f64):f64{return a+%1.0;}", "fn f(a:bool):bool{return a*%a;}",
                    "fn f(a:f32):f32{return -%a;}", "fn f(a:f64):f64{var v=a;v-%=1.0;return v;}",
                    "fn f(a:bool):bool{return -%a;}"):
            with self.subTest(bad=bad):
                data = self.reject(f"module wrap_bad; {bad} fn main(){{}}", "E0102")
                # One diagnostic, the wrapping one (not the generic numeric / integers message).
                self.assertEqual([(d["code"], d["message"]) for d in data["diagnostics"]],
                                 [("E0102", "wrapping operator requires integers")], data)

    def wide_build(self, text, mode):
        """Build `text`, return (run result, source folder). Compile must succeed."""
        source = self.fixture(text)
        executable = source.parent / ("program.exe" if os.name == "nt" else "program")
        args = ["build", source, "-o", executable, "--format", "json"]
        if mode == "release":
            args.append("--release")
        result = self.invoke(*args)
        data = self.envelope(result)
        self.assertEqual(result.returncode, 0, [d["message"] for d in data["diagnostics"]][:5])
        return subprocess.run([str(executable)], capture_output=True, text=True, timeout=30 * SCALE)

    def wide_matrix_program(self, t):
        """One program per type: every non-trapping boundary case, parameter-fed (functions) and
        folded (constants), returning 1 + index % 250 of the first wrong check, else 42. Also
        returns the (op / cast, operands, panic) cases the model says must trap."""
        other = "u128" if t == "i128" else "i128"
        values = wide_values(t)
        names = {}
        consts = []

        def const(type_, v):
            if (type_, v) not in names:
                names[(type_, v)] = f"k{len(names)}"
                consts.append(f"const {names[(type_, v)]}:{type_}={wide_literal(v)};")
            return names[(type_, v)]
        defs, checks, traps, fold_traps = [], [], [], []
        for name, op in WIDE_OPS.items():
            result = "bool" if op in ("==", "!=", "<", "<=", ">", ">=") else t
            defs.append(f"fn {name}(a:{t},b:{t}):{result}{{return a{op}b;}}")
            for a in values:
                for b in (wide_counts(t) if op in ("<<", ">>") else values):
                    kind, expect = wide_model(op, a, b, t)
                    if kind == "trap":
                        traps.append((op, a, b, expect))
                        fold_traps.append(f"let x:{result}={const(t, a)}{op}{const(t, b)};")
                        continue
                    text = str(expect).lower() if result == "bool" else wide_literal(expect)
                    checks.append(f"{name}({wide_literal(a)},{wide_literal(b)})!={text}")
                    checks.append(f"({const(t, a)}{op}{const(t, b)})!={text}")
        casts = []
        for v in values:
            casts += [(t, dst, v) for dst in [*NARROW_TYPES, other, "f32", "f64"]]
        for narrow, (low, high) in NARROW_TYPES.items():
            casts += [(narrow, t, v) for v in sorted({low, 0, 1, high, *([-1] if low < 0 else [])})]
        f32max = (2 - 2.0**-23) * 2.0**127
        round32 = lambda x: struct.unpack("f", struct.pack("f", x))[0]
        casts += [("f32", t, v) for v in (0.0, 1.5, -1.5, 2.0**63, 2.0**64, -2.0**63, 2.0**127, -2.0**127,
                                          f32max, -f32max, round32(1e30), round32(-1e30), 1.0, -1.0)]
        casts += [("f64", t, v) for v in (0.0, 1.5, -1.5, -0.5, 2.0**63, 2.0**64, -2.0**63, 1e30, -1e30,
                                          2.0**127, -2.0**127, 2.0**128 - 2.0**75, 2.0**128, 1e39, -1.0)]
        cast_traps = []
        defined = set()
        for src, dst, v in casts:
            if (src, dst) not in defined:
                defined.add((src, dst))
                ret = "f64" if dst in ("f32", "f64") else dst
                body = f"let f:f32=a as f32;return f as f64;" if dst == "f32" else f"return a as {dst};"
                defs.append(f"fn c_{src}_{dst}(a:{src}):{ret}{{{body}}}")
            kind, expect = wide_cast_model(v, src, dst)
            if kind == "trap":
                cast_traps.append((src, dst, v, expect))
                if src not in ("f32", "f64"):
                    fold_traps.append(f"let x:{dst}={const(src, v)} as {dst};")
                continue
            text = wide_literal(expect)
            checks.append(f"c_{src}_{dst}({wide_literal(v)})!={text}")
            if src not in ("f32", "f64"):
                if dst == "f32":
                    checks.append(f"(({const(src, v)} as f32) as f64)!={text}")
                else:
                    checks.append(f"({const(src, v)} as {dst})!={text}")
        body = "".join(f"if({c}){{return {1 + i % 250};}}" for i, c in enumerate(checks))
        program = (f"module wide_matrix; {''.join(consts)} {''.join(defs)} "
                   f"fn main():i32{{{body}return 42;}}")
        return program, checks, traps, cast_traps, fold_traps, consts

    def test_int128_matrix(self):
        # R1d step 5: every boundary value x {+ - * / % << >> & | ^ compares, `as` to / from each
        # integer type, f32, f64} against exact Python integers (int -> f32 rounds once,
        # nearest-even). Folded constants and parameter-fed calls agree: a trapping model result
        # is E0501 folded (one check per case) and a run-time panic (one tiny program per kind;
        # O0 and O2 alternate across kinds). The two features R1d adds are advertised.
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertIn("int128", caps["features"])
        self.assertIn("wrapping_operators", caps["features"])
        for t in ("i128", "u128"):
            program, checks, traps, cast_traps, fold_traps, consts = self.wide_matrix_program(t)
            for mode in ("debug", "release"):
                with self.subTest(type=t, mode=mode):
                    run = self.wide_build(program, mode)
                    if run.returncode != 42:
                        index = run.returncode - 1
                        self.fail(f"{t} {mode}: exit {run.returncode} {run.stderr[:200]} first bad "
                                  f"check(s) {[c for i, c in enumerate(checks) if i % 250 == index][:4]}")
            # Folded constants that must trap are E0501, exactly those (one diagnostic per fn).
            lines = ["module wide_fold;", *consts]
            first_e0501_line = len(lines) + 1  # 1-based line of fn t0, the first expected E0501
            lines += [f"fn t{i}(){{{case}}}" for i, case in enumerate(fold_traps)]
            lines.append("fn main(){}")
            source = self.fixture("\n".join(lines))
            result = self.invoke("check", source, "--format", "json", "--error-limit", "0")
            data = self.envelope(result)
            self.assertEqual({d["code"] for d in data["diagnostics"]}, {"E0501"}, data["diagnostics"][:3])
            self.assertEqual(sorted(d["primary_span"]["start_line"] for d in data["diagnostics"]),
                             list(range(first_e0501_line, first_e0501_line + len(fold_traps))), t)
            # Run time: one program per trap kind (op + panic code, or cast direction).
            kinds = {}
            for op, a, b, code in traps:
                kinds.setdefault((op, code, b < 0), []).append((op, a, b, code))
            for src, dst, v, code in cast_traps:
                if dst in ("i8", "u64", "f32", "u128", "i128") or src in ("f32", "f64", "i8", "i64"):
                    kinds.setdefault((src, dst, code), []).append((src, dst, v, code))
            for index, (key, cases) in enumerate(sorted(kinds.items(), key=str)):
                mode = ("debug", "release")[index % 2]
                case = cases[0] if mode == "debug" else cases[-1]
                with self.subTest(type=t, kind=key, mode=mode):
                    if len(key) == 3 and key[0] in WIDE_OPS.values():
                        op, a, b, code = case
                        body = (f"fn f(a:{t},b:{t}):{t}{{return a{op}b;}} fn main():i32{{"
                                f"let x=f({wide_literal(a)},{wide_literal(b)});return 0;}}")
                    else:
                        src, dst, v, code = case
                        ret = "f64" if dst in ("f32", "f64") else dst
                        cast = "let f:f32=a as f32;return f as f64;" if dst == "f32" else f"return a as {dst};"
                        body = (f"fn f(a:{src}):{ret}{{{cast}}} fn main():i32{{"
                                f"let x=f({wide_literal(v)});return 0;}}")
                    run = self.wide_build(f"module wide_trap; {body}", mode)
                    self.assertNotEqual(run.returncode, 0, case)
                    self.assertIn(code, run.stderr, case)

    def test_int128_names_and_constants(self):
        # R1d step 1 (check only): i128 / u128 names, full-range constants (D44), D51 f32 bound.
        umax = str(2**128-1)
        imin = str(2**127)
        f32_inf = 2**128-2**103  # rounds to +inf as f32 (D51)
        accepted = [
            f"fn main(){{let x:u128={umax};}}",
            f"fn main(){{let x:i128=-{imin};}}",
            f"fn main(){{let x:i128={2**127-1};}}",
            "fn main(){let x:u128=0x" + "ffff_"*7 + "ffff;}",
            "fn main(){let x:u128=0b1" + "_0000"*31 + "000;}",
            "fn main(){let x:u128=1<<127; let y:i128=-1<<127;}",
            f"fn main(){{let x:u128={umax}/3*3+{umax}%3;}}",
            "fn main(){let a:u64=1; let b:u128=a; let c:i128=a as i128;}",
            f"const M:u128={f32_inf-1}; fn main(){{let f=M as f32; let g=M as f64;}}",
            f"const N:i128=-{imin}; fn main(){{let f=N as f32;}}",
        ]
        for body in accepted:
            with self.subTest(body=body):
                self.accept('module tests::wide;\n'+body)
        rejected = [
            (f"fn main(){{let x:u128={2**128};}}", "E0501"),
            (f"fn main(){{let x:i128=-{2**127+1};}}", "E0501"),
            (f"fn main(){{let x:i128={imin};}}", "E0501"),
            ("fn main(){let x=-1 as u128;}", "E0501"),
            (f"fn main(){{let x:i128=-{imin}/-1;}}", "E0501"),
            (f"fn main(){{let x:i128=-{imin}%0;}}", "E0501"),
            ("fn main(){let x:u128=1<<128;}", "E0501"),
            (f"fn main(){{let x:u128={umax}*2;}}", "E0501"),
            (f"fn main(){{let x:u128={umax}+1;}}", "E0501"),
            (f"fn main(){{let x:i128=-{imin}-1;}}", "E0501"),
            (f"fn main(){{let x:i128=-(-{imin});}}", "E0501"),
            (f"const M:u128={umax}; fn main(){{let f=M as f32;}}", "E0501"),
            (f"const M:u128={f32_inf}; fn main(){{let f=M as f32;}}", "E0501"),
            (f"fn main(){{let x={umax} as u64;}}", "E0501"),
            ("fn main(){let a:u64=1; let b:i128=a;}", "E0102"),
            ("fn main(){let a:i128=1; let b:i64=a;}", "E0102"),
        ]
        for body, code in rejected:
            with self.subTest(body=body):
                self.reject('module tests::wide;\n'+body, code)
        # pub const u128 max crosses a module boundary (interface text keeps every digit).
        source = self.module_fixture({
            "main.cx": "module main; import wide; fn main(){let x:u128=wide::top; let y:i128=wide::low;}",
            "wide.cx": f"module wide; pub const top:u128={umax}; pub const low:i128=-{imin};"})
        result = self.invoke("check", source, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))

    def _is1_spans(self, text):
        # Any refusal status: the IS1 gates are E0901 (unsupported) beside ordinary errors.
        source = self.fixture(text)
        result = self.invoke("check", source, "--format", "json")
        data = self.envelope(result)
        self.assertNotEqual(result.returncode, 0)
        return [(d["code"], d["primary_span"]["start_line"], d["primary_span"]["start_column"])
                for d in data["diagnostics"]]

    def test_interface_is1_forms_parse(self):
        # IS1 A1: every new conformance form parses. A2 checks lists + `type T.Name` (here:
        # missing methods E0412, no such associated type E0413, unknown interface E0102); the
        # A3 checks statements (u32 impl Score: missing method E0412); `unsafe Share` stays
        # E0901 (atomics); A6 checks qualified receivers (unknown interface -> E0003).
        spans = self._is1_spans(
            "module tests::is1;\n"
            "interface Score { fn score(self: &Self): i32; }\n"
            "struct Holder<T: Score> impl Score, unsafe Share { item: T; }\n"
            "enum Shape impl Score { circle, square }\n"
            "u32 impl Score;\n"
            "type Holder.Item = u8;\n"
            "type Vec3.Mul<f32>.Output = Vec3;\n"
            "fn Vec3.Mul<f32>.mul(self: i32): i32 { return self; }\n"
            "fn q::Sq.m(self: i32) {}\n"
            "fn main() {}\n")
        self.assertEqual(sorted(spans, key=lambda s: (s[1], s[2])),
                         [("E0412", 3, 30), ("E0901", 3, 37), ("E0412", 4, 17),
                          ("E0412", 5, 10), ("E0413", 6, 1), ("E0102", 7, 1),
                          ("E0003", 8, 1), ("E0003", 9, 1)])  # A6: Mul unknown -> E0003
        # A method's own generics stay generics (`<C>` is followed by `(`, not `.`).
        self.accept("module tests::is1; struct Pair { a: i32; }\n"
                    "fn Pair.m<C>(self: &Pair, x: C): i32 { return self.a; }\n"
                    "fn main(): i32 { let p = Pair { a: 1 }; return p.m(2); }\n")
        # `pub` has no meaning on a statement or a module-scope associated type (spec 11).
        self.reject("module tests::is1; interface I {} pub u32 impl I; fn main() {}", "E0003")
        self.reject("module tests::is1; pub type T.N = u8; fn main() {}", "E0003")
        # The legacy colon list keeps its own refusal (E0003 since E0411 retired, D706).
        self.reject("module tests::is1; interface I {} struct X: I {} fn main() {}", "E0003")

    def test_interface_is1_parse_recovery(self):
        # IS1 A1 security (untrusted parse): broken lists / statements resync and the parse
        # always progresses; well-formed items after each break still reach the checker.
        spans = self._is1_spans(
            "module tests::is1;\n"
            "interface Score { fn score(self: &Self): i32; }\n"
            "struct A impl , { x: i32; }\n"
            "struct B impl Score { x: i32; }\n"
            "u32 impl ;\n"
            "i64 impl Score\n"
            "fn Vec3.Mul<f32.mul() {}\n"
            "type T. = u8;\n"
            "struct C impl Score Score {}\n"
            "u16 impl Score;\n"
            "fn main() {}\n")
        self.assertIn(("E0003", 3, 15), spans)
        self.assertIn(("E0412", 4, 15), spans)   # struct B after the broken list
        self.assertIn(("E0412", 10, 10), spans)  # statement after the broken struct C (A3: checked)
        # Hostile nesting goes through type()'s depth bound (no new count caps).
        n = 100000
        self.reject("module tests::is1;\nu8 impl " + "I<" * n + "u8" + ">" * n + ";\nfn main() {}\n",
                    "E0002")
        self.reject("module tests::is1;\nfn V." + "I<" * n + "u8" + ">" * n + ".m() {}\n"
                    "fn main() {}\n", "E0002")
        # is1-a1 review nit: generic / qualified statement targets are resync anchors too.
        spans = self._is1_spans(
            "module tests::is1;\n"
            "struct A impl , {}\n"
            "Vec<i32> impl I;\n"
            "struct B impl , {}\n"
            "m::T impl J;\n"
            "fn main() {}\n")
        # A3: both reach the checker (generic instance target E0102 since D725, unknown module
        # E0110).
        self.assertIn(("E0102", 3, 1), spans)
        self.assertIn(("E0110", 5, 1), spans)

    def test_interface_is1_list_conformance_runs(self):
        # IS1 A2: `struct T impl I` + inherent `fn T.m` meet the requirements; `Self` /
        # `Self.Name` in a non-generic `fn T.m`; a bound `T: Score` met via the list; one
        # method meets two interfaces; generic template `Holder<T: Score> impl Score`.
        text = (
            "module tests::is1;\n"
            "interface Score { fn score(self: &Self): i32; }\n"
            "interface Rank { fn score(self: &Self): i32; }\n"
            "interface Shape { type Unit; fn area(self: &Self): Self.Unit; fn scaled(self: &Self, k: i32): Self; }\n"
            "struct Sq impl Shape, Score, Rank { side: i32; }\n"
            "type Sq.Unit = i32;\n"
            "fn Sq.area(self: &Self): Self.Unit { let u: Self.Unit = self.side * self.side; return u; }\n"
            "fn Sq.scaled(self: &Self, k: i32): Self { return Self { side: self.side * k }; }\n"
            "fn Sq.score(self: &Sq): i32 { return self.side; }\n"
            "enum Coin impl Score { heads, tails }\n"
            "fn Coin.score(self: &Coin): i32 { return 2; }\n"
            "struct Holder<T: Score> impl Score { item: T; }\n"
            "fn Holder.score(self: &Self): i32 { return self.item.score() + 100; }\n"
            "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
            "fn rank<T: Rank>(x: &T): i32 { return x.score(); }\n"
            "fn main(): i32 {\n"
            "    let s = Sq { side: 3 };\n"
            "    let t = s.scaled(2);\n"
            "    let h = Holder<Sq> { item: s };\n"
            "    let c = Coin.heads;\n"
            "    return t.area() + total(&h) + rank(&t) + total(&c) - 140;\n"
            "}\n")
        # 36 + 103 + 6 + 2 - 140 = 7
        self.native(text, exit_code=7)
        self.native(text, exit_code=7, mode="release")

    def test_capabilities_list_interfaces_as_supported(self):
        # IS1 C4 slice 2 (debt r4c-c2e): conformances run, so "interfaces" is a feature; only
        # `&Interface` values wait (old output listed "interfaces" under "unsupported").
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        for feature in ("interfaces", "conformance_lists", "conformance_statements",
                        "associated_types", "qualified_conformance_members"):
            self.assertIn(feature, caps["features"])
        self.assertNotIn("interfaces", caps["unsupported"])
        self.assertIn("dynamic_interfaces", caps["unsupported"])
        self.assertIn("E0701", caps["unsupported_details"]["dynamic_interfaces"])

    def test_capabilities_list_generics_as_supported(self):
        # c-debt-batch7 (debt is1-c4b-docs): generic fns / structs / enums + bounds run, so only
        # const parameters on aliases / fns wait (old output listed "generics" as unsupported).
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        for feature in ("generic_functions", "generic_structs", "generic_enums", "interface_bounds"):
            self.assertIn(feature, caps["features"])
        self.assertNotIn("generics", caps["unsupported"])
        self.assertIn("generic_const_parameters", caps["unsupported"])
        self.assertIn("const parameters", caps["unsupported_details"]["generic_const_parameters"])

    def test_interface_is1_list_conformance_rules(self):
        # IS1 A2: one reject per rule (E0412-E0418) for the list form.
        head = ("module tests::is1;\n"
                "pub interface Shape { type Unit; fn area(self: &Self): i32; }\n")
        ok = "type Sq.Unit = i32;\npub fn Sq.area(self: &Sq): i32 { return 1; }\n"
        cases = {
            "missing method": ("pub struct Sq impl Shape { side: i32; }\ntype Sq.Unit = i32;\n",
                               "E0412", "missing method 'area'"),
            "missing type": ("pub struct Sq impl Shape { side: i32; }\npub fn Sq.area(self: &Sq): i32 { return 1; }\n",
                             "E0412", "missing associated type 'Unit'"),
            "mismatch": ("pub struct Sq impl Shape { side: i32; }\ntype Sq.Unit = i32;\npub fn Sq.area(self: &Sq): u8 { return 1; }\n",
                         "E0413", "does not match the signature"),
            "extra type": ("pub struct Sq impl Shape { side: i32; }\n" + ok + "type Sq.Other = u8;\n",
                           "E0413", "'Other' is not an associated type"),
            "unbound": ("fn f<T: Shape>(x: &T) {}\npub struct Sq { side: i32; }\nfn main() { f(&Sq { side: 1 }); }\n",
                        "E0414", "does not implement Shape"),
            "incompatible": ("interface Area { fn area(self: &Self): u8; }\n"
                             "pub struct Sq impl Shape, Area { side: i32; }\n" + ok,
                             "E0416", "incompatible signatures"),
            "ambiguous type": ("interface Other { type Unit; }\n"
                               "pub struct Sq impl Shape, Other { side: i32; }\n" + ok,
                               "E0416", "qualify"),
            "not pub": ("pub struct Sq impl Shape { side: i32; }\ntype Sq.Unit = i32;\nfn Sq.area(self: &Sq): i32 { return 1; }\n",
                        "E0417", "must be 'pub'"),
            "twice": ("pub struct Sq impl Shape, Shape { side: i32; }\n" + ok,
                      "E0418", "already declared"),
            # IS1 A5: the legacy `impl` block is E0701.
            "twice with impl": ("pub struct Sq impl Shape { side: i32; }\n" + ok +
                                "impl Shape for Sq { type Unit = i32; fn area(self: &Sq): i32 { return 1; } }\n",
                                "E0701", "legacy implementation-block syntax"),
            "unsafe marker": ("pub struct Sq impl unsafe Shape { side: i32; }\n" + ok,
                              "E0102", "Share / Transfer"),
        }
        for name, (body, code, message) in cases.items():
            with self.subTest(name=name):
                text = head + body + ("" if "fn main" in body else "fn main() {}\n")
                data = self.reject(text, code)
                messages = [d["message"] for d in data["diagnostics"] if d["code"] == code]
                self.assertTrue(any(message in m for m in messages), (name, messages))
        # The missing-requirement diagnostic points at the requirement too.
        data = self.reject(head + "pub struct Sq impl Shape { side: i32; }\ntype Sq.Unit = i32;\nfn main() {}\n",
                           "E0412")
        related = data["diagnostics"][0].get("related", [])
        self.assertTrue(related, data["diagnostics"][0])
        # Legacy colon list: E0411 retired (D706) -> E0003 naming the new form.
        data = self.reject("module tests::is1; interface I {} struct X: I {} fn main() {}", "E0003")
        self.assertIn("struct T impl I", data["diagnostics"][0]["message"])

    def test_interface_is1_a2_review_fixes(self):
        # is1-a2 review SHOULD: a generic template's `type Holder.Item = T` maps through a bound
        # to the instance's argument (native O0 + O2); a compound `Pair<T>` is refused (E0901).
        generic = ("module tests::is1;\ninterface Get { type Item; fn get(self: &Self, v: Self.Item): Self.Item; }\n"
                   "struct Holder<T> impl Get { item: T; }\ntype Holder.Item = T;\n"
                   "fn Holder.get(self: &Self, v: T): T { return move v; }\n"
                   "fn pull<T: Get>(x: &T, v: T.Item): T.Item { return x.get(move v); }\n"
                   "fn main(): i32 { let h = Holder<i32> { item: 1 }; return pull(&h, 7); }\n")
        self.native(generic, exit_code=7)
        self.native(generic, exit_code=7, mode="release")
        # is1-a7 (was E0901): a compound `Pair<T>` / `T*` maps per instance too (O0 + O2).
        compound = ("module tests::is1;\nstruct Pair<A> { a: A; b: A; }\n"
                    "interface Get { type Item; fn get(self: &Self, v: Self.Item): Self.Item; }\n"
                    "struct Holder<T> impl Get { item: T; }\ntype Holder.Item = Pair<T>;\n"
                    "fn Holder.get(self: &Self, v: Pair<T>): Pair<T> { return move v; }\n"
                    "fn pull<T: Get>(x: &T, v: T.Item): T.Item { return x.get(move v); }\n"
                    "fn main(): i32 { let h = Holder<i32> { item: 4 }; let p = pull(&h, Pair<i32> { a: 4, b: 4 });"
                    " let g = Holder<u8> { item: 3 }; let q = pull(&g, Pair<u8> { a: 3, b: 0 });"
                    " return p.a + p.b + q.a as i32; }\n")
        # Qualified defs on a generic template: `Self.Item` of each member reads its own.
        qualified = ("module tests::is1;\nstruct Pair<A> { a: A; b: A; }\n"
                     "interface Get<K> { type Item; fn get(self: &Self, k: K, v: Self.Item): Self.Item; }\n"
                     "struct Holder<T> impl Get<i32>, Get<u8> { item: T; }\n"
                     "type Holder.Get<i32>.Item = Pair<T>;\ntype Holder.Get<u8>.Item = T;\n"
                     "fn Holder.Get<i32>.get(self: &Self, k: i32, v: Self.Item): Self.Item { return move v; }\n"
                     "fn Holder.Get<u8>.get(self: &Self, k: u8, v: Self.Item): Self.Item { return move v; }\n"
                     "fn main(): i32 { let h = Holder<i32> { item: 4 };"
                     " let p = Holder.Get<i32>.get(&h, 1, Pair<i32> { a: 4, b: 5 });"
                     " let q = Holder.Get<u8>.get(&h, 1, 2); return p.a + p.b + q; }\n")
        for mode in ("debug", "release"):
            with self.subTest(compound=mode):
                self.native(compound, exit_code=11, mode=mode)
                self.native(qualified, exit_code=11, mode=mode)
        # A mismatched use still type-checks against the substituted instance.
        data = self.reject(compound.replace("return p.a + p.b + q.a as i32;", "let z: Pair<u8> = pull(&h, Pair<i32> { a: 1, b: 1 }); return 0;"),
                           "E0102")
        # A concrete associated type on a generic template still runs.
        self.native(
            "module tests::is1;\ninterface Get { type Item; fn get(self: &Self): Self.Item; }\n"
            "struct Holder<T> impl Get { item: T; }\ntype Holder.Item = i32;\n"
            "fn Holder.get(self: &Self): i32 { return 7; }\n"
            "fn pull<T: Get>(x: &T): T.Item { return x.get(); }\n"
            "fn main(): i32 { let h = Holder<u8> { item: 1 }; return pull(&h); }\n", exit_code=7)
        # Nit: a legacy impl block (own `type Unit`) is E0701 since IS1 A5.
        self.reject(
            "module tests::is1;\ninterface A { type Unit; fn a(self: &Self): Self.Unit; }\n"
            "interface B { type Unit; fn b(self: &Self): i32; }\n"
            "struct S impl B { v: i32; }\ntype S.Unit = u8;\nfn S.b(self: &S): i32 { return 1; }\n"
            "impl A for S { type Unit = i32; fn a(self: &S): Self.Unit { return 300; } }\n"
            "fn main(): i32 { let s = S { v: 0 }; return s.b(); }\n", "E0701")
        # Nit: one diagnostic per mistake (no cascade from a failed conformance / type def).
        head = "module tests::is1;\ninterface Shape { type Unit; fn area(self: &Self): i32; }\n"
        for name, body, code in (
                ("unknown interface", "struct Sq impl Nope { v: i32; }\ntype Sq.Unit = i32;\n", "E0102"),
                ("bad type def", "struct Sq impl Shape { v: i32; }\ntype Sq.Unit = Nope;\n"
                                 "fn Sq.area(self: &Sq): i32 { return 1; }\n", "E0100")):
            with self.subTest(name=name):
                data = self.reject(head + body + "fn main() {}\n", code)
                self.assertEqual(len(data["diagnostics"]), 1, data["diagnostics"])

    def test_interface_is1_a7_review_fixes(self):
        # is1-a7 review SHOULD: the D725 hint is followable. A local template lists the
        # conformance on its declaration (old hint `Holder impl I;` -> E0415); a foreign one
        # writes the bare statement. Hints keep the interface's args (old: `impl Mul;`).
        local = ("module tests::is1; interface Mul<A> {} struct Holder<T> { a: T; }\n"
                 "Holder<u8> impl Mul<f32>;\nfn main() {}\n")
        data = self.reject(local, "E0102")
        self.assertIn("list it on the declaration: `struct Holder<T> impl Mul<f32> { .. }`",
                      data["diagnostics"][0]["message"])
        self.native("module tests::is1; interface Mul<A> {} struct Holder<T> impl Mul<f32> { a: T; }\n"
                    "fn main(): i32 { let h = Holder<u8> { a: 3 }; return h.a as i32; }\n", exit_code=3)
        data = self.reject("module tests::is1; interface I {} struct Sq { a: i32; }\nSq<u8> impl I;\nfn main() {}\n",
                           "E0102")
        self.assertIn("instance of type 'Sq'", data["diagnostics"][0]["message"])
        data = self.reject("module tests::is1; interface Mul<A> {} struct Sq { a: i32; }\nSq impl Mul<f32>;\nfn main() {}\n",
                           "E0415")
        self.assertIn("`struct Sq impl Mul<f32> { .. }`", data["diagnostics"][0]["message"])
        foreign = {"main.cx": "module app; import holders as h;\ninterface I {}\nh::Holder<u8> impl I;\n"
                              "fn main(): i32 { return 0; }\n",
                   "holders.cx": "module holders; pub struct Holder<T> { pub a: T; }\n"}
        found = self.envelope(self.invoke("check", self.module_fixture(foreign), "--format", "json"))["diagnostics"]
        self.assertTrue(any(d["code"] == "E0102" and "write `h::Holder impl I;`" in d["message"] for d in found), found)
        # nit: a projection on a template parameter in a definition (`type Holder.Item = T.Item`)
        # cannot be written, so project_associated never maps one (comment narrowed; pinned).
        projection = ("module tests::is1;\ninterface Inner { type Item; }\n"
                      "interface Get { type Item; }\n"
                      "struct Holder<T: Inner> impl Get { item: T; }\ntype Holder.Item = T.Item;\nfn main() {}\n")
        data = self.reject(projection, "E0003")
        self.assertIn("module-qualified types use '::'", data["diagnostics"][0]["message"])

    IS1_STATEMENT_FILES = {
        "main.cx": "module app; import squares as q; import shapes as s; import vec as v;\n"
                   "fn big(x: f32): i32 { if (x > 5.0) { return 6; } return 0; }\n"
                   "fn main(): i32 { let sq = q::make(); let k: f32 = 2.0; let w = k.mul(v::Vec3 { x: 3.0 });\n"
                   "let n: u32 = 7; let c = q::Coin.heads;\n"
                   "return sq.area() + s::twice(&sq) + n.area() + c.area() + big(w.x) + s::total(&n); }\n",
        "shapes.cx": "module shapes; import squares as q;\n"
                     "pub interface Shape { fn area(self: &Self): i32; }\n"
                     "q::Sq impl Shape;\nu32 impl Shape;\nq::Coin impl Shape;\n"
                     "pub fn q::Sq.area(self: &Self): i32 { return self.side + 10; }\n"
                     "pub fn u32.area(self: &Self): i32 { return 1; }\n"
                     "pub fn q::Coin.area(self: &q::Coin): i32 { return 3; }\n"
                     "pub fn twice(v: &q::Sq): i32 { return v.area() * 2; }\n"
                     "pub fn total<T: Shape>(x: &T): i32 { return x.area(); }\n",
        "squares.cx": "module squares; pub struct Sq { pub side: i32; } pub enum Coin { heads, tails }\n"
                      "pub fn make(): Sq { return Sq { side: 4 }; }\n",
        "ops.cx": "module ops; pub interface Mul<R> { type Output; fn mul(self: Self, rhs: R): Self.Output; }\n",
        "vec.cx": "module vec; import ops as o; pub struct Vec3 { pub x: f32; }\n"
                  "f32 impl o::Mul<Vec3>;\ntype f32.Output = Vec3;\n"
                  "pub fn f32.mul(self: Self, rhs: Vec3): Self.Output { return Vec3 { x: self * rhs.x }; }\n",
    }

    def test_interface_is1_statements_run(self):
        # IS1 A3 (D700): statements in I's module (foreign struct / enum / primitive receivers
        # `fn q::Sq.m`, `fn u32.m`) and in an argument type's module (`f32 impl Mul<Vec3>;`);
        # a bound met by a statement; native O0 + O2. 14 + 28 + 1 + 3 + 6 + 1 = 53.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                source = self.module_fixture(self.IS1_STATEMENT_FILES)
                executable = source.parent / ("is1s.exe" if os.name == "nt" else "is1s")
                args = ["build", source, "-o", executable, "--format", "json"] + (["--release"] if mode == "release" else [])
                result = self.invoke(*args)
                self.assertEqual(result.returncode, 0, self.envelope(result))
                self.assertEqual(subprocess.run([str(executable)]).returncode, 53)

    # R4c c7 (spec 11 Operators): user types get operators through std::ops conformances.
    OPS_PRELUDE = (
        "module main; import std::ops;\n"
        "struct V impl ops::Add, ops::Sub, ops::Mul<i32>, ops::Mul<V>, ops::Div, ops::Rem, ops::Neg, ops::Eq {"
        " x: i32; y: i32; }\n"
        "type V.ops::Add.Output = V; type V.ops::Sub.Output = V; type V.ops::Mul<i32>.Output = V;\n"
        "type V.ops::Mul<V>.Output = V; type V.ops::Div.Output = V; type V.ops::Rem.Output = V;\n"
        "type V.ops::Neg.Output = V;\n"
        "fn V.add(self: V, rhs: V): V { return V { x: self.x + rhs.x, y: self.y + rhs.y }; }\n"
        "fn V.sub(self: V, rhs: V): V { return V { x: self.x - rhs.x, y: self.y - rhs.y }; }\n"
        "fn V.ops::Mul<i32>.mul(self: V, rhs: i32): V { return V { x: self.x * rhs, y: self.y * rhs }; }\n"
        "fn V.ops::Mul<V>.mul(self: V, rhs: V): V { return V { x: self.x * rhs.x, y: self.y * rhs.y }; }\n"
        # The trapping impls: integer division by a zero component panics like built-in `/`.
        "fn V.div(self: V, rhs: V): V { return V { x: self.x / rhs.x, y: self.y / rhs.y }; }\n"
        "fn V.rem(self: V, rhs: V): V { return V { x: self.x % rhs.x, y: self.y % rhs.y }; }\n"
        "fn V.neg(self: V): V { return V { x: -self.x, y: -self.y }; }\n"
        "fn V.eq(self: &V, other: &V): bool { return self.x == other.x && self.y == other.y; }\n"
        "struct B impl ops::BitAnd, ops::BitOr, ops::BitXor, ops::Shl<u32>, ops::Shr<u32>, ops::BitNot { m: u8; }\n"
        "type B.ops::BitAnd.Output = B; type B.ops::BitOr.Output = B; type B.ops::BitXor.Output = B;\n"
        "type B.ops::Shl<u32>.Output = B; type B.ops::Shr<u32>.Output = B; type B.ops::BitNot.Output = B;\n"
        "fn B.bitand(self: B, rhs: B): B { return B { m: self.m & rhs.m }; }\n"
        "fn B.bitor(self: B, rhs: B): B { return B { m: self.m | rhs.m }; }\n"
        "fn B.bitxor(self: B, rhs: B): B { return B { m: self.m ^ rhs.m }; }\n"
        "fn B.shl(self: B, rhs: u32): B { return B { m: self.m << rhs }; }\n"
        "fn B.shr(self: B, rhs: u32): B { return B { m: self.m >> rhs }; }\n"
        "fn B.bitnot(self: B): B { return B { m: ~self.m }; }\n")

    def test_operator_interfaces_run(self):
        # One check per operator (+ - * by two Rhs types, / % unary - == != & | ^ << >> ~ and
        # compound += *= on a copyable type); each failing check returns its own code.
        body = (
            # A borrowed left operand dispatches on the pointee (`&V == &V`, `&V + V`).
            "fn same(a: &V, b: &V): bool { return a == b; }\n"
            "fn plus(a: &V, b: V): V { return a + b; }\n"
            "fn main(): i32 { let a = V { x: 7, y: 9 }; let b = V { x: 2, y: 3 };\n"
            "if (!same(&a, &a) || same(&a, &b) || plus(&a, b) != V { x: 9, y: 12 }) { return 12; }\n"
            "if (a + b != V { x: 9, y: 12 }) { return 1; }\n"
            "if (!(a - b == V { x: 5, y: 6 })) { return 2; }\n"
            "if (a * 2 != V { x: 14, y: 18 }) { return 3; }\n"
            "if (a * b != V { x: 14, y: 27 }) { return 4; }\n"
            "if (a / b != V { x: 3, y: 3 }) { return 5; }\n"
            "if (a % b != V { x: 1, y: 0 }) { return 6; }\n"
            "if (-a != V { x: -7, y: -9 }) { return 7; }\n"
            "if ((a + b) * 2 - b != V { x: 16, y: 21 }) { return 8; }\n"
            "var c = a; c += b; c *= 2; if (c != V { x: 18, y: 24 }) { return 9; }\n"
            "let p = B { m: 12 }; let q = B { m: 10 };\n"
            "if ((p & q).m != 8 || (p | q).m != 14 || (p ^ q).m != 6) { return 10; }\n"
            "if ((p << 2).m != 48 || (p >> 2).m != 3 || (~p).m != 243) { return 11; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.OPS_PRELUDE + body, 42, mode=mode)
                # A trapping operator impl panics like the built-in operator it wraps.
                self.native(self.OPS_PRELUDE + "fn main(): i32 { let z = V { x: 0, y: 1 };"
                            " let r = V { x: 1, y: 1 } / z; return r.y; }\n", panic="P0002", mode=mode)

    def test_operator_order_run(self):
        # R4c c7 slice 2: `< <= > >=` on a user type = `a.compare(&b).is_lt()` .. (ops::Order).
        body = (
            "struct K impl ops::Eq, ops::Order { n: i32; }\n"
            "fn K.eq(self: &K, other: &K): bool { return self.n == other.n; }\n"
            "fn K.compare(self: &K, other: &K): ops::Ordering {\n"
            "if (self.n < other.n) { return ops::Ordering.less; }\n"
            "if (self.n > other.n) { return ops::Ordering.greater; } return ops::Ordering.equal; }\n"
            # A borrowed operand dispatches on the pointee, like `==`.
            "fn lt(a: &K, b: &K): bool { return a < b; }\n"
            "fn main(): i32 { let a = K { n: 3 }; let b = K { n: 5 };\n"
            "if (!(a < b) || b < a || a < a) { return 1; }\n"
            "if (!(a <= b) || !(a <= a) || b <= a) { return 2; }\n"
            "if (!(b > a) || a > b || a > a) { return 3; }\n"
            "if (!(b >= a) || !(a >= a) || a >= b) { return 4; }\n"
            "if (!lt(&a, &b) || lt(&b, &a)) { return 5; }\n"
            "if (a.compare(&b) != ops::Ordering.less) { return 6; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.OPS_PRELUDE + body, 42, mode=mode)

    def test_operator_generic_bodies_run(self):
        # R4c c7 slice 3 (D735): builtin scalars meet std::ops bounds (ints: Eq Order arith bit,
        # floats: Eq + - * / Neg, bool: Eq); an operator on a type parameter dispatches through
        # its bound and lowers back to the built-in operator in a scalar instance.
        source = (
            "module main; import std::ops;\n"
            "struct V impl ops::Add, ops::Eq, ops::Order { x: i32; }\n"
            "type V.ops::Add.Output = V;\n"
            "fn V.add(self: V, rhs: V): V { return V { x: self.x + rhs.x }; }\n"
            "fn V.eq(self: &V, other: &V): bool { return self.x == other.x; }\n"
            "fn V.compare(self: &V, other: &V): ops::Ordering {\n"
            "if (self.x < other.x) { return ops::Ordering.less; }\n"
            "if (self.x > other.x) { return ops::Ordering.greater; } return ops::Ordering.equal; }\n"
            "fn sum<T: ops::Add + Copy>(a: T, b: T): T.Output { return a + b; }\n"
            "fn mul<T: ops::Mul + Copy>(a: T, b: T): T.Output { return a * b; }\n"
            "fn sub<T: ops::Sub + Copy>(a: T, b: T): T.Output { return a - b; }\n"
            "fn quo<T: ops::Div + Copy>(a: T, b: T): T.Output { return a / b; }\n"
            "fn rem<T: ops::Rem + Copy>(a: T, b: T): T.Output { return a % b; }\n"
            "fn mix<T: ops::BitAnd + ops::BitOr + ops::BitXor + Copy>(a: T, b: T): T.Output { return a & b; }\n"
            "fn sh<T: ops::Shl + Copy>(a: T, b: T): T.Output { return a << b; }\n"
            "fn neg<T: ops::Neg + Copy>(a: T): T.Output { return -a; }\n"
            "fn inv<T: ops::BitNot + Copy>(a: T): T.Output { return ~a; }\n"
            "fn same<T: ops::Eq>(a: T, b: T): bool { return a == b && !(a != b); }\n"
            "fn same_ref<T: ops::Eq>(a: &T, b: &T): bool { return a == b; }\n"
            "fn less<T: ops::Order + ops::Eq>(a: &T, b: &T): bool {\n"
            "return a < b && a <= b && !(a > b) && !(a >= b); }\n"
            "fn main(): i32 {\n"
            "if (sum(2, 3) != 5 || mul(6, 7) != 42 || sub(9, 4) != 5 || quo(9, 2) != 4 || rem(9, 4) != 1) { return 1; }\n"
            "let f: f32 = 1.5; let g = sum(f, f); let h = quo(3.0, 2.0);\n"
            "if (g != 3.0 || h != 1.5) { return 2; }\n"
            "if (sum(V { x: 1 }, V { x: 2 }).x != 3) { return 3; }\n"
            "if (mix(12, 10) != 8 || sh(1, 4) != 16 || neg(5) != -5 || inv(0 as u8) != 255 as u8) { return 4; }\n"
            "let n = neg(2.5); if (n != -2.5) { return 5; }\n"
            "if (!same(4, 4) || same(4, 5) || !same(true, true) || !same(1.5, 1.5) || !same(V { x: 1 }, V { x: 1 })) { return 6; }\n"
            "let a = 3; let b = 4; let p = V { x: 1 }; let q = V { x: 2 };\n"
            "if (!same_ref(&a, &a) || same_ref(&a, &b) || !less(&a, &b) || less(&b, &a) || !less(&p, &q)) { return 7; }\n"
            "let s = -3; let u: u8 = 250; let w: u8 = 251;\n"
            "if (!less(&s, &a) || !less(&u, &w)) { return 8; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(source, 42, mode=mode)

    def test_operator_generic_bounds_rejected(self):
        # D735: floats never Order (NaN, spec 11) and have no `%`; bool only Eq; Neg = signed.
        cases = {
            "float order": ("fn lt<T: ops::Order + ops::Eq>(a: &T, b: &T): bool { return a < b; }\n"
                            "fn main() { let x = 1.5; let r = lt(&x, &x); }", "E0414", "f64 does not implement Order"),
            "bool add": ("fn s<T: ops::Add + Copy>(a: T, b: T): T.Output { return a + b; }\n"
                         "fn main() { let r = s(true, false); }", "E0414", "bool does not implement Add"),
            "unsigned neg": ("fn n<T: ops::Neg + Copy>(a: T): T.Output { return -a; }\n"
                             "fn main() { let r = n(1 as u8); }", "E0414", "u8 does not implement Neg"),
            "float rem": ("fn n<T: ops::Rem + Copy>(a: T, b: T): T.Output { return a % b; }\n"
                          "fn main() { let r = n(1.5, 2.5); }", "E0414", "f64 does not implement Rem"),
            "no bound": ("fn s<T: Copy>(a: T, b: T): bool { return a == b; }\nfn main() {}",
                         "E0102", "needs T to implement ops::Eq"),
            "order no eq": ("fn s<T: ops::Order>(a: &T, b: &T): bool { return a < b; }\nfn main() {}",
                            "E0102", "Order requires Eq"),
            "no scalar impl": ("struct V { x: f32; }\nfn main() { let v = V { x: 1.0 }; let r = 2.0 * v; }",
                               "E0102", "needs f64 to implement ops::Mul"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(case=label):
                data = self.reject("module main; import std::ops;\n" + body + "\n", code, "error")
                self.assertIn(message, data["diagnostics"][0]["message"])

    def test_operator_bound_args_run(self):
        # R4c c7 slice 5 (D737): a bound writes interface args (`T: ops::Mul<f32>`) and is met
        # by the conformance with exactly those args; `T: ops::Mul` = `Mul<T>`. D740: the bound
        # implies Output = T (a W Output is E0420, test_operator_chains_on_t_rejected). D738: an
        # operator's hint is its method's result (`-v` is W), and an unhinted generic call
        # beside a float literal types the literal (`sum(f, f) != 4.0`).
        source = (
            "module main; import std::ops;\n"
            "struct V impl ops::Mul<f32>, ops::Mul<V>, ops::Neg, ops::Eq { x: f32; }\n"
            "struct W impl ops::Eq { x: f32; }\n"
            "type V.ops::Mul<f32>.Output = V; type V.ops::Mul<V>.Output = V; type V.ops::Neg.Output = W;\n"
            "fn V.ops::Mul<f32>.mul(self: V, rhs: f32): V { return V { x: self.x * rhs }; }\n"
            "fn V.ops::Mul<V>.mul(self: V, rhs: V): V { return V { x: self.x * rhs.x }; }\n"
            "fn V.neg(self: V): W { return W { x: -self.x }; }\n"
            "fn V.eq(self: &V, other: &V): bool { return self.x == other.x; }\n"
            "fn W.eq(self: &W, other: &W): bool { return self.x == other.x; }\n"
            "fn scale<T: ops::Mul<f32> + Copy>(a: T, k: f32): T.Output { return a * k; }\n"
            "fn square<T: ops::Mul + Copy>(a: T): T.Output { return a * a; }\n"
            "fn sum<T: ops::Add + Copy>(a: T, b: T): T.Output { return a + b; }\n"
            "fn main(): i32 {\n"
            "let v = V { x: 2.0 };\n"
            "if (scale(v, 3.0).x != 6.0) { return 1; }\n"
            "if (square(v).x != 4.0) { return 2; }\n"
            "let f: f32 = 2.0;\n"
            "if (scale(f, 4.0) != 8.0 || square(f) != 4.0) { return 3; }\n"
            "if (v * 3.0 != V { x: 6.0 } || v * v != V { x: 4.0 }) { return 4; }\n"
            "if (-v != W { x: -2.0 }) { return 5; }\n"
            "if (sum(f, f) != 4.0 || 4.0 != sum(f, f) || sum(2, 3) != 5) { return 6; }\n"
            # review: an operand whose literals only default later keeps the literal fallback.
            "if (!(1 + 2 == 3.0) || !(id(2) == 2.0) || !(3.0 == 1 + 2)) { return 7; }\n"
            "return 42; }\n")
        source = source.replace("fn main(): i32 {", "fn id<T: Copy>(x: T): T { return x; }\nfn main(): i32 {", 1)
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(source, 42, mode=mode)

    def test_operator_bound_args_rejected(self):
        # D737: a bound with args needs that exact conformance; D737 / spec 11: no `fails`.
        prelude = ("module main; import std::ops;\n"
                   "struct V impl ops::Mul<i32> { x: i32; } type V.ops::Mul<i32>.Output = V;\n"
                   "fn V.ops::Mul<i32>.mul(self: V, rhs: i32): V { return V { x: self.x * rhs }; }\n")
        cases = {
            "other args": ("fn s<T: ops::Mul<f32> + Copy>(a: T): T.Output { return a * 2.0; }\n"
                           "fn main() { let r = s(V { x: 1 }); }", "E0414", "does not implement Mul<f32>"),
            "default args": ("fn s<T: ops::Mul + Copy>(a: T): T.Output { return a * a; }\n"
                             "fn main() { let r = s(V { x: 1 }); }", "E0414", "does not implement Mul,"),
            "scalar other args": ("fn s<T: ops::Mul<f32> + Copy>(a: T): T.Output { return a * 2.0; }\n"
                                  "fn main() { let r = s(1); }", "E0414", "i32 does not implement Mul<f32>"),
            "too many": ("fn s<T: ops::Mul<f32, f32>>(a: T) {}\nfn main() {}", "E0102", "takes 1 type argument"),
            "parameter arg": ("fn s<T: ops::Mul<T>>(a: T) {}\nfn main() {}", "E0901", "naming a type parameter"),
            "fails": ("struct F impl ops::Neg { x: i32; } type F.ops::Neg.Output = F;\n"
                      "fn F.neg(self: F): F fails i32 { return F { x: -self.x }; }\nfn main() {}",
                      "E0413", "cannot declare `fails`"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(case=label):
                data = self.reject(prelude + body + "\n", code, "unsupported" if code == "E0901" else "error")
                self.assertIn(message, data["diagnostics"][0]["message"])

    def test_operator_scalar_left_run(self):
        # D735: `k * v` / `2.0 * v` with a scalar left operand calls the statement conformance
        # `f32 impl ops::Mul<V>;` (an untyped literal takes the statement's scalar type).
        source = (
            "module main; import std::ops;\n"
            "struct V impl ops::Mul<f32> { x: f32; }\n"
            "type V.ops::Mul<f32>.Output = V;\n"
            "fn V.ops::Mul<f32>.mul(self: V, rhs: f32): V { return V { x: self.x * rhs }; }\n"
            "f32 impl ops::Mul<V>;\n"
            "type f32.ops::Mul<V>.Output = V;\n"
            "pub fn f32.ops::Mul<V>.mul(self: f32, rhs: V): V { return V { x: self * rhs.x }; }\n"
            "fn main(): i32 { let k: f32 = 2.0; let v = V { x: 3.0 };\n"
            "let a = k * v; let b = v * k; let c = 3.0 * v; let d = k * 2.0;\n"
            "if (a.x != 6.0 || b.x != 6.0 || c.x != 9.0 || d != 4.0) { return 1; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(source, 42, mode=mode)

    def test_operator_scalar_statement_under_bound_args(self):
        # D737 review: a scalar's statement conformance (`f32 impl ops::Mul<V>;`) meets a bound
        # with args (`T: ops::Mul<V>`), not only the built-in `Mul<f32>`.
        source = (
            "module main; import std::ops;\n"
            "struct V { x: f32; }\n"
            "f32 impl ops::Mul<V>;\n"
            "type f32.ops::Mul<V>.Output = f32;\n"
            "pub fn f32.ops::Mul<V>.mul(self: f32, rhs: V): f32 { return self * rhs.x; }\n"
            # D740: `T: ops::Mul<V>` implies Output = T, so the statement's Output is f32.
            "fn scale<T: ops::Mul<V> + Copy>(k: T, v: V): T.Output { return k * v * v; }\n"
            "fn main(): i32 { let k: f32 = 2.0; let r: f32 = scale(k, V { x: 3.0 });\n"
            "if (r != 18.0) { return 1; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(source, 42, mode=mode)

    def test_operator_chains_on_t_run(self):
        # c7f (D740, user 2026-11-22): a bare std::ops bound implies Output = T in the generic
        # body, so chains `a + b + c`, `-a * b`, `v * 2.0 * 3.0` (bound args) type-check on T;
        # implementors: two structs, i32, f32, u32 (a `distinct` type never meets an ops bound,
        # D706). Fails on old: E0102 "expected T, found T.Output".
        source = (
            "module main; import std::ops;\n"
            "struct V impl ops::Add, ops::Mul, ops::Neg, ops::Mul<f32>, ops::Eq { x: f32; }\n"
            "type V.ops::Add.Output = V; type V.ops::Mul<V>.Output = V; type V.ops::Neg.Output = V;\n"
            "type V.ops::Mul<f32>.Output = V;\n"
            "fn V.add(self: V, rhs: V): V { return V { x: self.x + rhs.x }; }\n"
            "fn V.ops::Mul<V>.mul(self: V, rhs: V): V { return V { x: self.x * rhs.x }; }\n"
            "fn V.ops::Mul<f32>.mul(self: V, rhs: f32): V { return V { x: self.x * rhs }; }\n"
            "fn V.neg(self: V): V { return V { x: -self.x }; }\n"
            "fn V.eq(self: &V, other: &V): bool { return self.x == other.x; }\n"
            "struct N impl ops::Add, ops::BitXor, ops::Shl { n: u32; }\n"
            "type N.ops::Add.Output = N; type N.ops::BitXor.Output = N; type N.ops::Shl.Output = N;\n"
            "fn N.add(self: N, rhs: N): N { return N { n: self.n + rhs.n }; }\n"
            "fn N.bitxor(self: N, rhs: N): N { return N { n: self.n ^ rhs.n }; }\n"
            "fn N.shl(self: N, rhs: N): N { return N { n: self.n << rhs.n }; }\n"
            "fn sum3<T: ops::Add + Copy>(a: T, b: T, c: T): T { return a + b + c; }\n"
            "fn sum4<T: ops::Add + Copy>(a: T, b: T): T.Output { let s: T = a + b; return s + a + b; }\n"
            "fn negmul<T: ops::Neg + ops::Mul + Copy>(a: T, b: T): T { return -a * b; }\n"
            "fn scale<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0 * 3.0; }\n"
            "fn bits<T: ops::BitXor + ops::Shl + ops::Add + Copy>(a: T, b: T): T { return ((a ^ b) << b) + a; }\n"
            "fn main(): i32 {\n"
            "let v = V { x: 1.5 };\n"
            "let s3: V = sum3(v, v, v); let s4: V = sum4(v, v);\n"
            "if (s3 != V { x: 4.5 } || s4 != V { x: 6.0 }) { return 1; }\n"
            "let nm: V = negmul(v, V { x: 2.0 }); let sc: V = scale(v);\n"
            "if (nm != V { x: -3.0 } || sc != V { x: 9.0 }) { return 2; }\n"
            "if (sum3(1, 2, 3) != 6 || sum4(2, 3) != 10 || negmul(3, 4) != -12) { return 3; }\n"
            "let f: f32 = 0.5;\n"
            "if (sum3(f, f, f) != 1.5 || negmul(f, f) != -0.25 || scale(f) != 3.0) { return 4; }\n"
            "let a = N { n: 1 }; let b = N { n: 2 };\n"
            "if (bits(a, b).n != 13 || sum3(a, b, a).n != 4 || bits(1 as u32, 2 as u32) != 13 as u32) { return 5; }\n"
            "return 42; }\n")
        recheck = dict(os.environ, CRUX_INTERNAL_RECHECK_INSTANCES="1")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(source, 42, mode=mode)
        with self.subTest(mode="recheck"):
            fixture = self.fixture(source)
            executable = fixture.parent / "recheck.exe"
            result = self.invoke("build", fixture, "-o", executable, "--format", "json", env=recheck)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertEqual(subprocess.run([str(executable)]).returncode, 42)

    def test_operator_chains_on_t_rejected(self):
        # D740: a conformance whose Output is not Self still conforms, but standing for T under
        # a bare operator bound is E0420 at the instantiation site (fn call, generic struct,
        # scalar statement conformance).
        prelude = ("module main; import std::ops;\n"
                   "struct W { x: f32; }\n"
                   "struct V impl ops::Mul<f32>, ops::Neg { x: f32; }\n"
                   "type V.ops::Mul<f32>.Output = W; type V.ops::Neg.Output = W;\n"
                   "fn V.ops::Mul<f32>.mul(self: V, rhs: f32): W { return W { x: self.x * rhs }; }\n"
                   "fn V.neg(self: V): W { return W { x: -self.x }; }\n")
        cases = {
            "call": ("fn scale<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0; }\n"
                     "fn main() { let r = scale(V { x: 1.0 }); }",
                     "its Mul<f32>.Output is main::W, but the bound `T: ops::Mul<f32>` means Output = T"),
            "struct": ("struct Box<T: ops::Neg> { v: T; }\n"
                       "fn main() { let b = Box<V> { v: V { x: 1.0 } }; }", "its Neg.Output is main::W"),
            "statement": ("f32 impl ops::Mul<W>; type f32.ops::Mul<W>.Output = W;\n"
                          "pub fn f32.ops::Mul<W>.mul(self: f32, rhs: W): W { return W { x: self * rhs.x }; }\n"
                          "fn s<T: ops::Mul<W> + Copy>(k: T, w: W): T { return k * w; }\n"
                          "fn main() { let k: f32 = 2.0; let r = s(k, W { x: 1.0 }); }",
                          "type f32 cannot stand for 'T' in 's'"),
            # A parametric argument (`Wrap<U>` in generic `g`) is checked too: the generic body
            # of `scale` is checked once, so no per-instance E0420 would ever fire.
            "parametric": ("struct Wrap<U> impl ops::Mul<f32> { x: f32; }\n"
                           "type Wrap.ops::Mul<f32>.Output = W;\n"
                           "fn Wrap.ops::Mul<f32>.mul(self: Wrap<U>, rhs: f32): W { return W { x: rhs }; }\n"
                           "fn scale<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0; }\n"
                           "fn g<U: Copy>(w: Wrap<U>): Wrap<U> { return scale(w); }\n"
                           "fn main() { let r = g<i32>(Wrap<i32> { x: 1.0 }); }",
                           "cannot stand for 'T' in 'scale'"),
        }
        for label, (body, message) in cases.items():
            with self.subTest(case=label):
                data = self.reject(prelude + body + "\n", "E0420", "error")
                self.assertIn(message, data["diagnostics"][0]["message"])
        # A generic struct whose Output is itself passes through a generic fn.
        self.native("module main; import std::ops;\n"
                    "struct Wrap<U> impl ops::Mul<f32> { x: f32; }\n"
                    "type Wrap.ops::Mul<f32>.Output = Wrap<U>;\n"
                    "fn Wrap.ops::Mul<f32>.mul(self: Wrap<U>, rhs: f32): Wrap<U> { return Wrap<U> { x: self.x * rhs }; }\n"
                    "fn scale<T: ops::Mul<f32> + Copy>(v: T): T { return v * 2.0; }\n"
                    "fn g<U: Copy>(w: Wrap<U>): Wrap<U> { return scale(w); }\n"
                    "fn main(): i32 { let r = g<i32>(Wrap<i32> { x: 1.0 }); if (r.x != 2.0) { return 1; } return 42; }\n",
                    42)
        # Without a generic use the W Output conformance is fine (non-generic `v * 2.0` is W).
        self.accept(prelude + "fn main() { let w: W = V { x: 1.0 } * 2.0; let n: W = -V { x: 1.0 }; }\n")

    def test_operator_scalar_left_private_method(self):
        # D735 review: a private `fn f32.ops::Mul<V>.mul` of an imported module is E0111 for
        # `k * v`, like the impl_method path; the pub one works.
        files = {
            "vecs.cx": "module vecs; import std::ops;\n"
                       "pub struct V { pub x: f32; }\n"
                       "f32 impl ops::Mul<V>;\n"
                       "type f32.ops::Mul<V>.Output = V;\n"
                       "fn f32.ops::Mul<V>.mul(self: f32, rhs: V): V { return V { x: self * rhs.x }; }\n",
            "main.cx": "module app; import vecs; import std::ops;\n"
                       "fn main(): i32 { let k: f32 = 2.0; let v = vecs::V { x: 3.0 }; let a = k * v; return 0; }\n",
        }
        data = self.envelope(self.invoke("check", self.module_fixture(files), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0111" and "is private" in d["message"]
                            for d in data["diagnostics"]), data)
        public = dict(files, **{"vecs.cx": files["vecs.cx"].replace("fn f32.ops", "pub fn f32.ops")})
        data = self.envelope(self.invoke("check", self.module_fixture(public), "--format", "json"))
        self.assertEqual(data["diagnostics"], [], data)

    def test_operator_interface_symbol_imports(self):
        # D733: `import std::ops::Add;` (and `as` aliases) name interfaces unqualified in
        # conformances, qualified methods, associated types and bounds.
        source = (
            "module main; import std::ops::Add; import std::ops::Eq; import std::ops::Mul as Times;\n"
            "struct V impl Add, Eq, Times<i32> { x: i32; }\n"
            "type V.Add.Output = V; type V.Times<i32>.Output = V;\n"
            "fn V.add(self: V, rhs: V): V { return V { x: self.x + rhs.x }; }\n"
            "fn V.Times<i32>.mul(self: V, rhs: i32): V { return V { x: self.x * rhs }; }\n"
            "fn V.eq(self: &V, other: &V): bool { return self.x == other.x; }\n"
            "fn same<T: Eq>(a: &T, b: &T): bool { return a.eq(b); }\n"
            "fn main(): i32 { let a = V { x: 4 }; let b = a + V { x: 2 } * 3;\n"
            "if (b != V { x: 10 } || !same(&a, &a)) { return 1; } return b.x + 32; }\n")
        self.native(source, 42)
        data = self.reject("module main; import std::ops::Nope;\nfn main() {}\n", "E0110", "error")
        self.assertIn("declares no symbol 'Nope'", data["diagnostics"][0]["message"])

    INDEX_PRELUDE = (
        "module main; import std::ops;\n"
        "struct Buf impl ops::Index, ops::IndexMut { items: i32[4]; }\n"
        "type Buf.Output = i32;\n"
        "fn Buf.index(self: &Buf, i: usize): &i32 { return &self.items[i]; }\n"
        "fn Buf.index_mut(self: &mut Buf, i: usize): &mut i32 { return &mut self.items[i]; }\n"
        "fn buf(): Buf { return Buf { items: [1, 2, 3, 4] }; }\n")

    def test_operator_index_run(self):
        # R4c c7 slice 4 (D736): `a[i]` = `*a.index(i)`, `a[i] = v` / `a[i] += v` / `&mut a[i]`
        # / `a[i].f = v` = `*a.index_mut(i)`; nested user-in-user, through `&mut`, a generic body
        # bounded by ops::Index, an `Index<i32>` beside `Index<usize>`. Arrays keep the built-in path.
        body = (
            "struct P { x: i32; y: i32; }\n"
            "struct Ps impl ops::Index, ops::IndexMut { items: P[2]; }\n"
            "type Ps.Output = P;\n"
            "fn Ps.index(self: &Ps, i: usize): &P { return &self.items[i]; }\n"
            "fn Ps.index_mut(self: &mut Ps, i: usize): &mut P { return &mut self.items[i]; }\n"
            "struct Grid impl ops::Index, ops::IndexMut { rows: Buf[2]; }\n"
            "type Grid.Output = Buf;\n"
            "fn Grid.index(self: &Grid, i: usize): &Buf { return &self.rows[i]; }\n"
            "fn Grid.index_mut(self: &mut Grid, i: usize): &mut Buf { return &mut self.rows[i]; }\n"
            "struct Ring impl ops::Index, ops::Index<i32> { items: i32[3]; }\n"
            "type Ring.ops::Index.Output = i32; type Ring.ops::Index<i32>.Output = i32;\n"
            "fn Ring.ops::Index.index(self: &Ring, i: usize): &i32 { return &self.items[i]; }\n"
            "fn Ring.ops::Index<i32>.index(self: &Ring, i: i32): &i32 {\n"
            "return &self.items[((i % 3 + 3) % 3) as usize]; }\n"
            "fn bump(v: &mut i32) { *v += 1; }\n"
            "fn get<T: ops::Index>(t: &T, i: usize): &T.Output { return &t[i]; }\n"
            "fn put<T: ops::Index + ops::IndexMut>(t: &mut T, i: usize, v: T.Output) { t[i] = move v; }\n"
            "fn main(): i32 {\n"
            "var b = buf(); b[1] = 10; b[2] += 5; bump(&mut b[3]);\n"
            "let x = b[1]; if (x + b[2] + b[0] + b[3] != 24) { return 1; }\n"
            "var ps = Ps { items: [P { x: 1, y: 2 }, P { x: 3, y: 4 }] }; ps[1].y = 9;\n"
            "if (ps[1].y + ps[0].x != 10) { return 2; }\n"
            "var g = Grid { rows: [buf(), buf()] }; g[1][2] = 7; g[1][2] *= 6;\n"
            "if (g[1][2] != 42 || g[0][2] != 3) { return 3; }\n"
            "let r: &mut Buf = &mut b; r[0] = 5; if (b[0] != 5) { return 4; }\n"
            "let gv: i32 = *get(&b, 1); if (gv != 10) { return 5; }\n"
            "put(&mut b, 0, 40); if (b[0] != 40) { return 6; }\n"
            "let ring = Ring { items: [7, 8, 9] }; let k: i32 = -1;\n"
            "if (ring[k] != 9 || ring[1] != 8) { return 7; }\n"
            "let a: i32[2] = [1, 2]; if (a[1] != 2) { return 8; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.INDEX_PRELUDE + body, 42, mode=mode)

    def test_operator_index_operands_run(self):
        # D736 fix round: `a[i] = v` / `a[i] op= v` evaluate the right side and the index before
        # the `&mut a` receiver borrow (Rust's order), so they may read `a`; side effects run right
        # side first, then the index. `-1` picks the signed Index<i32> beside Index<usize>.
        body = (
            "struct P impl ops::Add { x: i32; y: i32; }\n"
            "type P.Output = P;\n"
            "fn P.add(self: P, o: P): P { return P { x: self.x + o.x, y: self.y + o.y }; }\n"
            "struct Grid impl ops::Index, ops::IndexMut { rows: Buf[2]; }\n"
            "type Grid.Output = Buf;\n"
            "fn Grid.index(self: &Grid, i: usize): &Buf { return &self.rows[i]; }\n"
            "fn Grid.index_mut(self: &mut Grid, i: usize): &mut Buf { return &mut self.rows[i]; }\n"
            "struct Ps impl ops::Index, ops::IndexMut { items: P[2]; }\n"
            "type Ps.Output = P;\n"
            "fn Ps.index(self: &Ps, i: usize): &P { return &self.items[i]; }\n"
            "fn Ps.index_mut(self: &mut Ps, i: usize): &mut P { return &mut self.items[i]; }\n"
            "struct Ring impl ops::Index, ops::Index<i32> { items: i32[3]; }\n"
            "type Ring.ops::Index.Output = i32; type Ring.ops::Index<i32>.Output = i32;\n"
            "fn Ring.ops::Index.index(self: &Ring, i: usize): &i32 { return &self.items[i]; }\n"
            "fn Ring.ops::Index<i32>.index(self: &Ring, i: i32): &i32 {\n"
            "return &self.items[((i % 3 + 3) % 3) as usize]; }\n"
            "fn put<T: ops::Index + ops::IndexMut>(t: &mut T, i: usize, v: T.Output) { t[i] = move v; }\n"
            "fn tick(c: &mut i32): i32 { *c += 1; return *c; }\n"
            "fn zero(b: &mut Buf): i32 { b.items[3] = 77; return 5; }\n"
            "fn main(): i32 {\n"
            "var b = buf();\n"
            "b[0] = b[1]; if (b[0] != 2) { return 1; }\n"
            "b[0] += b[1]; if (b[0] != 4) { return 2; }\n"
            "b[3] = 9; b[b[0] as usize - 3] = 7; if (b[1] != 7) { return 3; }\n"
            "b[b[1] as usize - 6] += b[2]; if (b[1] != 10) { return 4; }\n"
            "var g = Grid { rows: [buf(), buf()] };\n"
            "g[1][2] = g[0][0] + g[1][1]; if (g[1][2] != 3) { return 5; }\n"
            "g[g[0][0] as usize][g[0][1] as usize] += g[1][2]; if (g[1][2] != 6) { return 6; }\n"
            "var ps = Ps { items: [P { x: 1, y: 2 }, P { x: 3, y: 4 }] };\n"
            "ps[0].x = ps[1].y; if (ps[0].x != 4) { return 7; }\n"
            "ps[0] += ps[1]; if (ps[0].x != 7 || ps[0].y != 6) { return 8; }\n"
            "let ring = Ring { items: [7, 8, 9] };\n"
            "if (ring[-1] != 9 || ring[1] != 8) { return 9; }\n"
            "let t2 = b[2]; put(&mut b, 0, t2); if (b[0] != 3) { return 10; }\n"
            "var h = buf(); var c = 0;\n"
            "h[tick(&mut c) as usize] = tick(&mut c); if (h[2] != 1 || c != 2) { return 11; }\n"
            "h[0] = zero(&mut h); if (h[0] != 5 || h[3] != 77) { return 12; }\n"
            "c = 0; h[tick(&mut c) as usize] += tick(&mut c); if (h[2] != 2 || c != 2) { return 13; }\n"
            "return 42; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.INDEX_PRELUDE + body, 42, mode=mode)

    def test_operator_index_cross_module(self):
        # D736 across modules: the container's module implements Index / IndexMut, the user
        # imports it (also with `as`) and the interfaces by symbol.
        self.import_program({
            "main.cx": "module app; import store; import store::Store as S;\n"
                       "fn main(): i32 { var s = store::make(); s[0] = 30; s[1] += 12;\n"
                       "let t: S = store::make(); return s[0] + s[1] + t[1] - 0; }\n",
            "store.cx": "module store; import std::ops::Index; import std::ops::IndexMut;\n"
                        "pub struct Store impl Index, IndexMut { items: i32[2]; }\n"
                        "type Store.Output = i32;\n"
                        "pub fn Store.index(self: &Store, i: usize): &i32 { return &self.items[i]; }\n"
                        "pub fn Store.index_mut(self: &mut Store, i: usize): &mut i32 { return &mut self.items[i]; }\n"
                        "pub fn make(): Store { return Store { items: [0, 0] }; }\n"}, exit_code=42)

    def test_operator_index_rejected(self):
        # The result borrows `a` (shared for a read, exclusive for a write): no aliasing holes.
        cases = {
            "write while read borrow": ("fn main() { var b = buf(); let r = &b[0]; b[1] = 3; let z = *r; }",
                                        "E0202", "conflicts with shared loan"),
            "mut borrow while read borrow": ("fn bump(v: &mut i32) {}\n"
                                             "fn main() { var b = buf(); let r = &b[0]; bump(&mut b[1]); let z = *r; }",
                                             "E0202", "conflicts with shared loan"),
            "write reading a, earlier borrow live": (
                "fn main() { var b = buf(); let r = &b[0]; b[1] = b[2]; let z = *r; }",
                "E0202", "conflicts with"),
            "read while mut borrow": ("fn main() { var b = buf(); let m = &mut b[0]; let z = b[1]; *m = 1; }",
                                      "E0202", "conflicts with"),
            "immutable base": ("fn main() { let b = buf(); b[0] = 1; }", "E0104", "immutable place"),
            "shared ref base": ("fn f(p: &Buf) { p[0] = 1; }\nfn main() {}", "E0104", "immutable place"),
            "no index": ("struct W { n: i32; }\nfn main() { let w = W { n: 1 }; let z = w[0]; }",
                         "E0102", "to implement ops::Index"),
            "no index_mut": ("struct R impl ops::Index { n: i32; }\ntype R.Output = i32;\n"
                             "fn R.index(self: &R, i: usize): &i32 { return &self.n; }\n"
                             "fn main() { var r = R { n: 1 }; r[0] = 2; }", "E0104", "not ops::IndexMut"),
            "index type": ("fn main() { let b = buf(); let z = b[true]; }", "E0102", ""),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(case=label):
                data = self.reject(self.INDEX_PRELUDE + body + "\n", code, "error")
                self.assertIn(message, " ".join(d["message"] for d in data["diagnostics"]))

    def test_operator_interfaces_rejected(self):
        cases = {
            # Not overloadable (spec 11 Operators): logical / wrapping operators.
            "&&": ("fn f(a: V, b: V): bool { return a && b; }", "E0102", "cannot be overloaded"),
            "+%": ("fn f(a: V, b: V): V { return a +% b; }", "E0102", "cannot be overloaded"),
            # No conformance for the operator / for the right operand type.
            "missing": ("struct W { n: i32; } fn f(a: W): W { return a + a; }", "E0102",
                        "to implement ops::Add"),
            "rhs type": ("fn f(a: V): V { return a * true; }", "E0102", "takes this right operand"),
            "order": ("fn f(a: V, b: V): bool { return a < b; }", "E0102", "to implement ops::Order"),
            # Spec 11: Order requires Eq (D732).
            "order needs eq": ("struct K impl ops::Order { n: i32; }\n"
                               "fn K.compare(self: &K, other: &K): ops::Ordering { return ops::Ordering.equal; }\n"
                               "fn f(a: K, b: K): bool { return a <= b; }", "E0102", "Order requires Eq"),
            "default on fn": ("fn f<T = i32>(x: T) {}", "E0102", "cannot have a default"),
            # Compound assignment needs a copyable left operand.
            "compound": ("struct H impl ops::Add { p: own i32; } type H.ops::Add.Output = H;\n"
                         "fn H.add(self: H, rhs: H): H { return self; }\n"
                         "fn f(var a: H, b: H) { a += b; }", "E0102", "needs a copyable"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(case=label):
                data = self.reject(self.OPS_PRELUDE + body + "\nfn main() {}\n", code,
                                   "unsupported" if code == "E0901" else "error")
                self.assertIn(message, data["diagnostics"][0]["message"])

    def test_interface_is1_statement_rules(self):
        # IS1 A3: placement (D700 / D702), duplicates (E0418), visibility, import (D569).
        files = self.IS1_STATEMENT_FILES
        def codes(variant):
            data = self.envelope(self.invoke("check", self.module_fixture(variant), "--format", "json"))
            return [(d["code"], d["message"]) for d in data["diagnostics"]]
        third = dict(files, **{"main.cx": "module app; import squares as q; import shapes as s;\n"
                                          "q::Sq impl s::Shape;\npub fn q::Sq.area(self: &q::Sq): i32 { return 1; }\n"
                                          "fn main() {}\n"})
        own = dict(files, **{"squares.cx": files["squares.cx"] + "interface Local { fn l(self: &Self); }\n"
                                                                 "Sq impl Local;\nfn Sq.l(self: &Sq) {}\n"})
        twice = dict(files, **{"shapes.cx": files["shapes.cx"] + "u32 impl Shape;\n"})
        # IS1 A5: a legacy `impl` block beside the statement is E0701.
        with_impl = dict(files, **{"shapes.cx": files["shapes.cx"] +
                                   "interface Two { fn two(self: &Self): i32; }\nu32 impl Two;\npub fn u32.two(self: &u32): i32 { return 2; }\n"
                                   "impl Two for u32 { fn two(self: &u32): i32 { return 2; } }\n"})
        missing = dict(files, **{"shapes.cx": files["shapes.cx"].replace("pub fn u32.area(self: &Self): i32 { return 1; }\n", "")})
        private = dict(files, **{"shapes.cx": files["shapes.cx"].replace("pub fn q::Sq.area", "fn q::Sq.area")})
        unimported = dict(files, **{"main.cx": "module app; import squares as q; import shapes as s; import other as o; fn main(): i32 { return 0; }",
                                    "other.cx": "module other; import squares as q; pub fn f(v: &q::Sq): i32 { return v.area(); }"})
        no_statement = dict(files, **{"shapes.cx": files["shapes.cx"] + "pub fn q::Sq.extra(self: &q::Sq) {}\n"})
        cases = {
            "third module": (third, "E0415", "one of its parts"),
            "own module": (own, "E0415", "list it on the declaration"),
            "twice": (twice, "E0418", "already"),
            "statement + impl": (with_impl, "E0701", "legacy implementation-block syntax"),
            "missing": (missing, "E0412", "u32 impl Shape is missing method 'area'"),  # D715 wording
            "private": (private, "E0417", "must be 'pub'"),
            "unimported": (unimported, "E0102", "import shapes"),
            "no statement names it": (no_statement, "E0413", "not a requirement"),
        }
        for name, (variant, code, message) in cases.items():
            with self.subTest(name=name):
                found = codes(variant)
                self.assertTrue(any(c == code and message in m for c, m in found), (name, found))
        # is1-a2 review nit: balanced `(..)` / `[..]` in the target's args reach the statement
        # path. is1-a7 (D725, was E0901): a generic instance target is E0102 pointing at the
        # bare template (a conformance covers every instance; no specialization).
        for target in ("Holder<u8[4]>", "Holder<Holder<u8[2]>>", "Holder<u8>"):
            with self.subTest(target=target):
                data = self.reject("module tests::is1; interface I {} struct Holder<T> { a: T; }\n" +
                                   target + " impl I;\nfn main() {}\n", "E0102")
                # is1-a7 review: a local template lists it on its declaration (D702).
                self.assertIn("`struct Holder<T> impl I { .. }`", data["diagnostics"][0]["message"])
                self.assertNotIn("E0901", [d["code"] for d in data["diagnostics"]])

    def test_interface_is1_a4_review_fixes(self):
        # is1-a4 review SHOULD 1: one `fn bool.score` meets the same-named requirement of every
        # statement for bool (was E0412 on the second); native O0 + O2.
        text = ("module tests::is1;\n"
                "interface Score { fn score(self: &Self): i32; }\n"
                "interface Other { fn score(self: &Self): i32; }\n"
                "bool impl Score;\nbool impl Other;\n"
                "fn bool.score(self: &bool): i32 { if (*self) { return 3; } return 1; }\n"
                "fn a<T: Score>(x: &T): i32 { return x.score(); }\n"
                "fn b<T: Other>(x: &T): i32 { return x.score(); }\n"
                "fn main(): i32 { let t = true; let f = false; return a(&t) + b(&t) + b(&f); }\n")
        self.native(text, exit_code=7)
        self.native(text, exit_code=7, mode="release")
        # SHOULD 2: a generic `fn S.get<T>` cannot meet a non-generic requirement (E0413 at the
        # conformance, was accepted at check, E0901 at build).
        data = self.reject("module tests::is1;\ninterface Get { fn get(self: &Self): i32; }\n"
                           "struct S impl Get { v: i32; }\nfn S.get<T>(self: &S): i32 { return 1; }\n"
                           "fn main() {}\n", "E0413")
        self.assertIn("does not match", data["diagnostics"][0]["message"])
        # Nit: `impl Plain` refused in the statement form too (E0832), local or primitive target.
        for target in ("Pad", "u8"):
            with self.subTest(target=target):
                self.reject("module tests::is1;\nstruct Pad { a: u8; }\n" + target +
                            " impl Plain;\nfn main() {}\n", "E0832")

    IS1_QUALIFIED_HEAD = (
        "module tests::is1;\n"
        "interface Mul<R> { type Output; fn mul(self: Self, rhs: R): Self.Output; }\n"
        "struct Vec3 impl Mul<f32>, Mul<Vec3> { x: f32; }\n"
        "type Vec3.Mul<f32>.Output = Vec3;\ntype Vec3.Mul<Vec3>.Output = f32;\n"
        "fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): Vec3 { return Vec3 { x: self.x * rhs }; }\n"
        "fn Vec3.Mul<Vec3>.mul(self: Vec3, rhs: Vec3): f32 { return self.x * rhs.x; }\n")

    def test_interface_is1_qualified_members(self):
        # IS1 A6 slice 1 (D701): two conformances of one interface each met by a qualified
        # member (declared as name + qualifier, linked apart); a sole qualified candidate
        # answers `v.m()` (native O0 + O2); two -> E0416 naming the qualified call.
        head = self.IS1_QUALIFIED_HEAD
        self.accept(head + "fn main() {}\n")
        single = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                  "struct Sq impl Score { v: i32; }\n"
                  "fn Sq.Score.score(self: &Sq): i32 { return self.v + 4; }\n"
                  "fn main(): i32 { let s = Sq { v: 3 }; return s.score(); }\n")
        self.native(single, exit_code=7)
        self.native(single, exit_code=7, mode="release")
        data = self.reject(head + "fn main() { let v = Vec3 { x: 1.0 }; let w = v.mul(2.0); }\n", "E0416")
        self.assertIn("call Vec3.Mul<f32>.mul(..)", data["diagnostics"][0]["message"])
        # Bad qualifier (is1-a1 nit): not an interface -> E0003; an interface T does not
        # conform to (or with other args) -> E0413.
        self.reject(head + "fn Vec3.Nope.mul(self: Vec3, rhs: f32): Vec3 { return self; }\nfn main() {}\n", "E0003")
        self.reject(head + "fn Vec3.Mul<u8>.mul(self: Vec3, rhs: u8): Vec3 { return self; }\nfn main() {}\n", "E0413")
        # A qualified member with the wrong signature for its conformance -> E0413.
        self.reject(head.replace("rhs: f32): Vec3 { return Vec3 { x: self.x * rhs }; }",
                                 "rhs: i32): Vec3 { return self; }"), "E0413")

    def test_interface_is1_a6_review_fixes(self):
        # is1-a6 review SHOULD (BUG): an enum's sole qualified member answers `E.a.score()`
        # like a struct's (old: E0102 'has no method'); two -> E0416 (native O0 + O2).
        enum = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                "enum Coin impl Score { heads, tails }\n"
                "fn Coin.Score.score(self: &Coin): i32 { return 9; }\n"
                "fn main(): i32 { let c = Coin.tails; return c.score(); }\n")
        self.native(enum, exit_code=9)
        self.native(enum, exit_code=9, mode="release")
        two = ("module tests::is1;\ninterface Mul<R> { fn mul(self: Self, rhs: R): i32; }\n"
               "enum Coin impl Mul<i32>, Mul<u8> { heads }\n"
               "fn Coin.Mul<i32>.mul(self: Coin, rhs: i32): i32 { return rhs; }\n"
               "fn Coin.Mul<u8>.mul(self: Coin, rhs: u8): i32 { return 1; }\n"
               "fn main() { let c = Coin.heads; let x = c.mul(2); }\n")
        data = self.reject(two, "E0416")
        self.assertIn("call Coin.Mul<i32>.mul(..) or Coin.Mul<u8>.mul(..)",
                      data["diagnostics"][0]["message"])
        # nit: a duplicate qualified member -> E0101 only, no follow-on E0416 listing it twice.
        dup = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
               "struct Sq impl Score { v: i32; }\n"
               "fn Sq.Score.score(self: &Sq): i32 { return 1; }\n"
               "fn Sq.Score.score(self: &Sq): i32 { return 2; }\n"
               "fn main() { let s = Sq { v: 1 }; let x = s.score(); }\n")
        data = self.reject(dup, "E0101")
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0101"], data)

    def test_interface_is1_qualified_bound_dispatch(self):
        # IS1 A6 slice 2: a bound call `x.score()` on `T: Score` reaches the conformance's
        # method through Program::conformance_methods, so a sole qualified member (no `Sq.score`
        # link name) dispatches (old: E0901 'no method for a bound call'); native O0 + O2.
        text = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                "struct Sq impl Score { v: i32; }\n"
                "enum Coin impl Score { heads, tails }\n"
                "fn Sq.Score.score(self: &Sq): i32 { return self.v * 2; }\n"
                "fn Coin.Score.score(self: &Coin): i32 { return 1; }\n"
                "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
                "fn main(): i32 { let s = Sq { v: 20 }; let c = Coin.heads; return total(&s) + total(&c); }\n")
        self.native(text, exit_code=41)
        self.native(text, exit_code=41, mode="release")

    def test_interface_is1_qualified_member_interface_hash(self):
        # IS1 A6 slice 2: a pub member turning qualified changes its link name, so the public
        # interface text (deep hash, crux-deep-5) must change too, or dependents keep linking
        # the old `Sq.score` (old: same fingerprint).
        api = ("module api;pub interface Score{fn score(self:&Self):i32;}"
               "pub struct Sq impl Score{pub v:i32;}pub fn Sq.QUALscore(self:&Sq):i32{return self.v;}")
        source = self.module_fixture({
            "main.cx": "module main;import api;fn main():i32{let s=api::Sq{v:7};return s.score();}",
            "api.cx": api.replace("QUAL", ""),
        })
        output = source.parent / ("qualified-hash.exe" if os.name == "nt" else "qualified-hash")
        def build():
            result = self.invoke("build", source, "-o", output, "--format", "json")
            self.assertEqual(result.returncode, 0, self.envelope(result))
            self.assertEqual(subprocess.run([str(output)]).returncode, 7)
            for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json"):
                data = json.loads(path.read_text())
                if data["output"] == str(output):
                    return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"] == "api")
            self.fail("missing api interface")
        plain = build()
        (source.parent / "api.cx").write_text(api.replace("QUAL", "Score."))
        self.assertNotEqual(build(), plain)

    def test_interface_is1_qualified_call_syntax(self):
        # IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member; the two
        # members of one interface link apart (is1-a6 review nit; native O0 + O2), and the
        # E0416 suggestion for an ambiguous `v.mul(x)` is a call that compiles.
        head = self.IS1_QUALIFIED_HEAD
        two = head + ("fn main(): i32 { let v = Vec3 { x: 2.0 }; let w = Vec3.Mul<f32>.mul(v, 3.0);\n"
                      "  let d = Vec3.Mul<Vec3>.mul(w, v); return d as i32; }\n")
        self.native(two, exit_code=12)
        self.native(two, exit_code=12, mode="release")
        data = self.reject(head + "fn main() { let v = Vec3 { x: 1.0 }; let w = v.mul(2.0); }\n", "E0416")
        message = data["diagnostics"][0]["message"]
        suggested = message[message.index("call ") + 5:message.index("(..)")]
        self.accept(head + "fn main() { let v = Vec3 { x: 1.0 }; let w = " + suggested + "(v, 2.0); }\n")
        # Non-generic qualifier, struct + enum, borrowed receiver.
        self.native("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                    "struct Sq impl Score { v: i32; }\nenum Coin impl Score { heads }\n"
                    "fn Sq.Score.score(self: &Sq): i32 { return self.v; }\n"
                    "fn Coin.Score.score(self: &Coin): i32 { return 2; }\n"
                    "fn main(): i32 { let s = Sq { v: 5 }; let c = Coin.heads;\n"
                    "  return Sq.Score.score(&s) + Coin.Score.score(&c); }\n", exit_code=7)
        # Wrong args on the qualifier: no such member -> not a qualified call (E0901 generic path).
        self.reject(head + "fn main() { let v = Vec3 { x: 1.0 }; let w = Vec3.Mul<u8>.mul(v, 2); }\n",
                    "E0901", status="unsupported")
        # Cascade (debt :858): a conformance failing first (missing type) reports once, with
        # no follow-on E0413 for its qualified member.
        data = self.reject(head.replace("type Vec3.Mul<f32>.Output = Vec3;\n", "") + "fn main() {}\n", "E0412")
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0412"], data)
        # `<` stays a comparison elsewhere.
        self.native("module tests::is1;\nstruct P { b: i32; }\n"
                    "fn main(): i32 { let a = 1; let b = 2; let p = P { b: 3 };\n"
                    "  if (a < b && p.b < 4) { return 9; } return 0; }\n", exit_code=9)

    def test_interface_is1_qualified_alias_spellings(self):
        # IS1 A7 slice 2 (D726, was D720 / D721 written spelling only): a qualified call or a
        # statement-target qualifier read through a type alias, a module path or an import
        # alias reaches the member (old: E0901 / E0413). Native O0 + O2.
        head = self.IS1_QUALIFIED_HEAD
        alias_arg = head + ("type F = f32;\n"
                            "fn main(): i32 { let v = Vec3 { x: 2.0 }; let w = Vec3.Mul<F>.mul(v, 3.0); return w.x as i32; }\n")
        statement_alias = ("module tests::is1;\ninterface Mul<R> { fn mul(self: Self, r: R): i32; }\n"
                           "type V = f32;\nu32 impl Mul<V>;\nu32 impl Mul<u8>;\n"
                           "fn u32.Mul<f32>.mul(self: u32, r: f32): i32 { return 5; }\n"
                           "fn u32.Mul<u8>.mul(self: u32, r: u8): i32 { return 2; }\n"
                           "fn main(): i32 { let n: u32 = 1;\n"
                           "  return u32.Mul<V>.mul(n, 1.0) + u32.Mul<f32>.mul(n, 1.0) + u32.Mul<u8>.mul(n, 1 as u8); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(alias_arg, exit_code=6, mode=mode)
                self.native(statement_alias, exit_code=12, mode=mode)
        # Module path owner: `m::Vec3.Mul<f32>.mul` calls a member of another module.
        vec = "module vec;\npub " + head.split("\n", 1)[1].replace("struct Vec3 impl Mul<f32>, Mul<Vec3> { x: f32; }",
                                                                  "pub struct Vec3 impl Mul<f32>, Mul<Vec3> { pub x: f32; }").replace(
            "fn Vec3.Mul<", "pub fn Vec3.Mul<")
        self.import_program({
            "main.cx": "module app; import vec as m;\n"
                       "fn main(): i32 { let v = m::Vec3 { x: 2.0 }; let w = m::Vec3.Mul<f32>.mul(v, 3.0);\n"
                       "  let d = m::Vec3.Mul<m::Vec3>.mul(w, v); return d as i32; }\n",
            "vec.cx": vec}, exit_code=12)
        # Statement through an import alias, member qualifier through a type alias.
        self.import_program({
            "main.cx": "module app; import ops as o;\npub struct Vec3 { x: i32; }\ntype W = Vec3;\n"
                       "u32 impl o::Mul<Vec3>;\n"
                       "pub fn u32.o::Mul<W>.mul(self: u32, r: W): i32 { return r.x + 1; }\n"
                       "fn main(): i32 { let n: u32 = 1; return n.mul(Vec3 { x: 4 }); }\n",
            "ops.cx": "module ops;\npub interface Mul<R> { fn mul(self: Self, r: R): i32; }\n"}, exit_code=5)
        # Other args still name no member / statement.
        self.reject(head + "type F = u8;\nfn main() { let v = Vec3 { x: 1.0 }; let w = Vec3.Mul<F>.mul(v, 2); }\n",
                    "E0901", status="unsupported")
        data = self.reject(statement_alias.replace("u32 impl Mul<V>;\n", "u32 impl Mul<i64>;\n"), "E0413",
                           status="unsupported")
        self.assertIn("u32.Mul<f32>.mul", data["diagnostics"][0]["message"])

    def test_interface_is1_qualified_call_caller_interface_shadows(self):
        # is1-a7b review SHOULD (D726): the caller's own `interface Mul` names the qualifier;
        # the owner's module reads it only when the caller names none (old: silently bound to
        # vec::Mul's member).
        vec = ("module vec;\npub interface Mul<R> { fn mul(self: Self, rhs: R): i32; }\n"
               "pub struct Vec3 impl Mul<f32> { pub x: f32; }\n"
               "pub fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): i32 { return 7; }\n")
        call = "fn main(): i32 { let v = m::Vec3 { x: 2.0 }; return m::Vec3.Mul<f32>.mul(v, 3.0); }\n"
        self.import_program({"main.cx": "module app; import vec as m;\n" + call, "vec.cx": vec}, exit_code=7)
        source = self.module_fixture({
            "main.cx": "module app; import vec as m;\ninterface Mul<A> { fn mul(self: Self, a: A): i32; }\n" + call,
            "vec.cx": vec})
        result = self.invoke("check", source, "--format", "json")
        data = self.envelope(result)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("E0901", [d["code"] for d in data["diagnostics"]], data)

    def test_interface_is1_explicit_owner_params_one_spelling(self):
        # IS1 A8 (D727, user 2026-11-22): one spelling for a generic owner's members, params
        # implicit (`type Holder.I<A>.Name`, `fn Holder.I<A>.m`, D476); written owner args are
        # E0419 naming the owner's declaration (old: E0003 'expected ...').
        head = ("module tests::is1;\ninterface Get<A> { type Out; fn get(self: &Self, a: A): i32; }\n"
                "struct Holder<T> impl Get<i32> { v: T; }\n")
        good_type = "type Holder.Get<i32>.Out = T;\n"
        good_fn = "fn Holder.Get<i32>.get(self: &Holder<T>, a: i32): i32 { return a; }\n"
        tail = "fn main(): i32 { let h = Holder<u8> { v: 1 }; return h.get(5); }\n"
        self.native(head + good_type + good_fn + tail, exit_code=5)
        cases = (
            (good_type.replace("Holder.", "Holder<T>.") + good_fn, "`type Holder.Get<i32>.Out`"),
            (good_type + good_fn.replace("fn Holder.", "fn Holder<T>."), "`fn Holder.Get<i32>.get`"),
            (good_type + good_fn.replace("fn Holder.", "fn Holder<Holder<Holder<u8>>>."), "`fn Holder.Get<i32>.get`"))
        for i, (body, suggestion) in enumerate(cases):
            with self.subTest(case=i):
                data = self.reject(head + body + tail, "E0419")
                self.assertEqual(data["diagnostics"][0]["message"],
                                 "parameters come from `struct Holder<T>`; write " + suggestion)
        data = self.reject("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                           "struct Sq impl Score { v: i32; }\n"
                           "fn Sq<u8>.Score.score(self: &Sq): i32 { return 1; }\nfn main() {}\n", "E0419")
        self.assertIn("`Sq` takes no parameters here; write `fn Sq.Score.score`", data["diagnostics"][0]["message"])
        # Foreign owner: the owner's declaration read in its module.
        source = self.module_fixture({
            "main.cx": "module app; import q;\ninterface Get<A> { type Out; fn get(self: &Self, a: A): i32; }\n"
                       "q::Holder impl Get<i32>;\ntype q::Holder<V>.Get<i32>.Out = i32;\nfn main() {}\n",
            "q.cx": "module q;\npub struct Holder<T, U> { v: T; u: U; }\n"})
        data = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual(data["diagnostics"][0]["code"], "E0419", data)
        self.assertEqual(data["diagnostics"][0]["message"],
                         "parameters come from `struct q::Holder<T, U>`; write `type q::Holder.Get<i32>.Out`")
        # is1-a8 review nits: the suggestion keeps the source's token gaps (old: `&muti32`); a
        # generic alias owner names its own params (old: "`Twin` takes no parameters").
        data = self.reject(head + "fn Holder<T>.Get<&mut  i32>.get(self: &Holder<T>, a: i32): i32 { return a; }\n"
                           + tail, "E0419")
        self.assertEqual(data["diagnostics"][0]["message"],
                         "parameters come from `struct Holder<T>`; write `fn Holder.Get<&mut i32>.get`")
        data = self.reject(head + "type Twin<T> = Holder<T>;\n"
                           "fn Twin<T>.Get<i32>.get(self: &Holder<T>, a: i32): i32 { return a; }\n" + tail, "E0419")
        self.assertEqual(data["diagnostics"][0]["message"],
                         "parameters come from `type Twin<T>`; write `fn Holder.Get<i32>.get`")
        # The suggested form (the alias's target as owner) compiles: members on a generic alias
        # owner never get the alias's params (hardening-debt), so the target is the fix.
        self.native(head + good_type + good_fn + "type Twin<T> = Holder<T>;\n" + tail, exit_code=5)
        # Recovery is bounded: nesting past 64 levels is left to the declaration parser (E0003).
        deep = "Holder<" * 70 + "u8" + ">" * 70
        self.reject(head + good_type + good_fn.replace("fn Holder.", "fn " + deep + ".") + tail, "E0003")

    def test_interface_is1_a6b_review_fixes(self):
        # is1-a6b review SHOULD: `Holder<i32>.Score.score(&h)` puts the args on the owner type
        # (old: E0901 'explicit type arguments'); nit: a bound call on a generic instance
        # reaches its sole qualified member (conformance keyed by the template); native O0 + O2.
        text = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                "struct Holder<T> impl Score { v: T; }\n"
                "fn Holder.Score.score(self: &Holder<T>): i32 { return 8; }\n"
                "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
                "fn main(): i32 { let h = Holder<i32> { v: 1 };\n"
                "  return Holder<i32>.Score.score(&h) + Holder.Score.score(&h) + total(&h); }\n")
        self.accept(text)
        self.native(text, exit_code=24)
        self.native(text, exit_code=24, mode="release")

    def test_interface_is1_statement_qualified_members(self):
        # IS1 A6 slice 3 (D721): `fn u32.Score.score` / `fn q::Sq.Shape.area` belong to the
        # statement whose interface reads like the qualifier; bound dispatch reaches them by key
        # (statements fill conformance_methods); two `Mul<A>` statements both reachable through
        # qualified calls; native O0 + O2 (old: E0111 / E0901).
        head = ("module tests::is1;\ninterface Score { fn score(self: &Self): i32; }\n"
                "interface Mul<R> { fn mul(self: Self, rhs: R): i32; }\n"
                "u32 impl Score;\nu32 impl Mul<f32>;\nu32 impl Mul<u8>;\n"
                "fn u32.Score.score(self: &u32): i32 { return 5; }\n"
                "fn u32.Mul<f32>.mul(self: u32, rhs: f32): i32 { return 10; }\n")
        mul_u8 = "fn u32.Mul<u8>.mul(self: u32, rhs: u8): i32 { return 20; }\n"
        total = "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
        run = (head + mul_u8 + total + "fn main(): i32 { let n: u32 = 3;\n"
               "  return n.score() + total(&n) + u32.Mul<f32>.mul(n, 1.0) + u32.Mul<u8>.mul(n, 2 as u8); }\n")
        self.native(run, exit_code=40)
        self.native(run, exit_code=40, mode="release")
        data = self.reject(head + mul_u8 + "fn main() { let n: u32 = 3; let m = n.mul(1.0); }\n", "E0416")
        self.assertIn("call u32.Mul<f32>.mul(..) or u32.Mul<u8>.mul(..)", data["diagnostics"][0]["message"])
        data = self.reject(head.replace("u32 impl Mul<u8>;\n", "") + mul_u8 + "fn main() {}\n", "E0413")
        self.assertIn("u32.Mul<u8>.mul", data["diagnostics"][0]["message"])
        data = self.reject(head + mul_u8 + "fn u32.score(self: &u32): i32 { return 1; }\nfn main() {}\n", "E0416")
        self.assertIn("already met by a qualified member", data["diagnostics"][0]["message"])
        # Foreign struct / enum / primitive receivers + a generic interface across modules.
        files = dict(self.IS1_STATEMENT_FILES)
        files["shapes.cx"] = (files["shapes.cx"].replace("pub fn q::Sq.area(", "pub fn q::Sq.Shape.area(")
                              .replace("pub fn u32.area(", "pub fn u32.Shape.area(")
                              .replace("pub fn q::Coin.area(", "pub fn q::Coin.Shape.area("))
        files["vec.cx"] = files["vec.cx"].replace("pub fn f32.mul(", "pub fn f32.o::Mul<Vec3>.mul(")
        stray = dict(files, **{"shapes.cx": files["shapes.cx"] + "pub fn q::Sq.Other.area(self: &q::Sq): i32 { return 0; }\n"})
        data = self.envelope(self.invoke("check", self.module_fixture(stray), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0413" and "q::Sq.Other.area" in d["message"]
                            for d in data["diagnostics"]), data)
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                source = self.module_fixture(files)
                executable = source.parent / ("is1sq.exe" if os.name == "nt" else "is1sq")
                args = ["build", source, "-o", executable, "--format", "json"] + (["--release"] if mode == "release" else [])
                result = self.invoke(*args)
                self.assertEqual(result.returncode, 0, self.envelope(result))
                self.assertEqual(subprocess.run([str(executable)]).returncode, 53)
        # Foreign struct, two statements of one interface: both qualified members link apart.
        self.import_program({
            "main.cx": "module app; import sq as q;\ninterface Mul<R> { fn mul(self: &Self, rhs: R): i32; }\n"
                       "q::Sq impl Mul<f32>;\nq::Sq impl Mul<u8>;\n"
                       "fn q::Sq.Mul<f32>.mul(self: &q::Sq, rhs: f32): i32 { return 10; }\n"
                       "fn q::Sq.Mul<u8>.mul(self: &q::Sq, rhs: u8): i32 { return 32; }\n"
                       "fn main(): i32 { let s = q::Sq { v: 1 };\n"
                       "  return q::Sq.Mul<f32>.mul(&s, 1.0) + q::Sq.Mul<u8>.mul(&s, 2 as u8); }\n",
            "sq.cx": "module sq; pub struct Sq { pub v: i32; }\n"}, exit_code=42)

    def test_interface_is1_foreign_qualified_ambiguous(self):
        # is1-a7 (debt :893): a foreign struct with two statement qualified members of one name
        # -> `s.mul(..)` is E0416 naming each qualified call (old: E0102 / E0100 no method).
        mul = ("module mul; import sq as q;\npub interface Mul<R> { fn mul(self: &Self, r: R): i32; }\n"
               "q::Sq impl Mul<f32>;\nq::Sq impl Mul<u8>;\n"
               "pub fn q::Sq.Mul<f32>.mul(self: &q::Sq, r: f32): i32 { return 1; }\n"
               "pub fn q::Sq.Mul<u8>.mul(self: &q::Sq, r: u8): i32 { return 2; }\n")
        files = {"main.cx": "module app; import sq as q; import mul;\n"
                            "fn main(): i32 { let s = q::Sq { v: 2 }; return s.mul(3.0); }\n",
                 "sq.cx": "module sq; pub struct Sq { pub v: i32; }\n", "mul.cx": mul}
        data = self.envelope(self.invoke("check", self.module_fixture(files), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0416" and "q::Sq.Mul<f32>.mul(..) or q::Sq.Mul<u8>.mul(..)"
                            in d["message"] for d in data["diagnostics"]), data)
        # Same-named structs of two modules, each a statement target with a qualified member of
        # one name: no clash, each call reaches its own (O0 + O2).
        self.import_program({
            "main.cx": "module app; import a; import b; import m;\n"
                       "fn main(): i32 { let x = a::Sq { v: 2 }; let y = b::Sq { v: 3 };"
                       " return x.mul(1.0) + y.mul(1.0); }\n",
            "a.cx": "module a; pub struct Sq { pub v: i32; }\n",
            "b.cx": "module b; pub struct Sq { pub v: i32; }\n",
            "m.cx": "module m; import a; import b;\npub interface Mul<R> { fn mul(self: &Self, r: R): i32; }\n"
                    "a::Sq impl Mul<f32>;\nb::Sq impl Mul<f32>;\n"
                    "pub fn a::Sq.Mul<f32>.mul(self: &a::Sq, r: f32): i32 { return self.v; }\n"
                    "pub fn b::Sq.Mul<f32>.mul(self: &b::Sq, r: f32): i32 { return self.v * 10; }\n"},
            exit_code=32)

    def test_interface_is1_qualified_self_name(self):
        # IS1 A6 slice 3 (D722, debt :839): a qualified member reads `Self.Output` from its own
        # `type T.I<A>.Output` (old: E0100); elsewhere a Name only qualified defs give for two
        # interfaces is ambiguous -> E0416.
        head = ("module tests::is1;\n"
                "interface Mul<R> { type Output; fn mul(self: Self, rhs: R): Self.Output; }\n"
                "struct Vec3 impl Mul<f32>, Mul<Vec3> { x: f32; }\n"
                "type Vec3.Mul<f32>.Output = Vec3;\ntype Vec3.Mul<Vec3>.Output = f32;\n"
                "fn Vec3.Mul<f32>.mul(self: Vec3, rhs: f32): Self.Output { return Vec3 { x: self.x * rhs }; }\n"
                "fn Vec3.Mul<Vec3>.mul(self: Vec3, rhs: Vec3): Self.Output { return self.x * rhs.x; }\n")
        run = head + ("fn main(): i32 { let v = Vec3 { x: 2.0 }; let w = Vec3.Mul<f32>.mul(v, 3.0);\n"
                      "  let d = Vec3.Mul<Vec3>.mul(w, v); return d as i32; }\n")
        self.native(run, exit_code=12)
        self.native(run, exit_code=12, mode="release")
        data = self.reject(head + "fn Vec3.other(self: Vec3): Self.Output { return self.x; }\nfn main() {}\n", "E0416")
        self.assertIn("'Self.Output' is ambiguous", data["diagnostics"][0]["message"])

    def test_interface_is1_owner_params_in_list_args(self):
        # is1-c3b (debt :884): `struct Wrap<T> impl Tag<T>` / `enum Opt<T> impl Mark<T>, Tag<T>`
        # -> the declaration's own parameters resolve in a list item's arguments (old: E0100);
        # the requirement's `T` meets the method's; native O0 + O2.
        text = ("module tests::is1;\n"
                "interface Tag<T> { fn tag(self: &Self, x: &T): i32; }\ninterface Mark<T> { }\n"
                "struct Wrap<T> impl Tag<T> { v: T; n: i32; }\n"
                "fn Wrap.tag(self: &Wrap<T>, x: &T): i32 { return self.n; }\n"
                "enum Opt<T> impl Mark<T>, Tag<T> { some { v: T }, none }\n"
                "fn Opt.tag(self: &Opt<T>, x: &T): i32 { return 2; }\n")
        run = text + ("fn main(): i32 { let w = Wrap<u8> { v: 1, n: 40 }; let o = Opt<bool>.none;\n"
                      "  let b: u8 = 3; let t = true; return w.tag(&b) + o.tag(&t); }\n")
        self.native(run, exit_code=42)
        self.native(run, exit_code=42, mode="release")
        bad = run.replace("fn Wrap.tag(self: &Wrap<T>, x: &T)", "fn Wrap.tag(self: &Wrap<T>, x: &u8)")
        data = self.reject(bad, "E0413")
        self.assertIn("does not match the signature Tag requires", data["diagnostics"][0]["message"])

    def test_interface_is1_a6c_review_fixes(self):
        # is1-a6c review SHOULD: a foreign struct's qualified member declared before the plain
        # `fn q::Sq.mul` (old: E0416 'already defined' + E0102; swapped order built) -> both
        # orders build, O0 + O2.
        qualified = "fn q::Sq.Mul<f32>.mul(self: &q::Sq, rhs: f32): i32 { return 10; }\n"
        plain = "fn q::Sq.mul(self: &q::Sq, rhs: u8): i32 { return 32; }\n"
        for first, second in ((qualified, plain), (plain, qualified)):
            with self.subTest(qualified_first=first is qualified):
                self.import_program({
                    "main.cx": "module app; import sq as q;\ninterface Mul<R> { fn mul(self: &Self, rhs: R): i32; }\n"
                               "q::Sq impl Mul<f32>;\nq::Sq impl Mul<u8>;\n" + first + second +
                               "fn main(): i32 { let s = q::Sq { v: 1 };\n"
                               "  return q::Sq.Mul<f32>.mul(&s, 1.0) + s.mul(2 as u8); }\n",
                    "sq.cx": "module sq; pub struct Sq { pub v: i32; }\n"}, exit_code=42)
        # is1-a6c review nit: a qualified member without its own `type T.I<A>.Name` is told to
        # define that, not to become a qualified member.
        head = ("module tests::is1;\n"
                "interface Mul<R> { type Output; fn mul(self: Self, rhs: R): Self.Output; }\n"
                "struct W impl Mul<f32>, Mul<u8>, Mul<i32> { x: f32; }\n"
                "type W.Mul<u8>.Output = f32;\ntype W.Mul<f32>.Output = f32;\n"
                "fn W.Mul<i32>.mul(self: W, rhs: f32): Self.Output { return self.x; }\nfn main() {}\n")
        data = self.reject(head, "E0416")
        self.assertIn("define 'type W.Mul<i32>.Output = ..;'", data["diagnostics"][0]["message"])

    def test_interface_is1_later_words_keep_e0901(self):
        # is1-a1 review SHOULD: the statement branch needs `T [args] impl`, so a `later`
        # declaration word (non-reserved `c` included) keeps its E0901, not E0003.
        # `distinct` left the list in H3.1c (the declaration is implemented).
        for word in ("c", "extern", "export", "async", "reflect"):
            with self.subTest(word=word):
                data = self.reject("module tests::is1;\n" + word + " fn f() {}\nfn main() {}\n",
                                   "E0901", status="unsupported")
                self.assertIn("declaration feature '" + word + "'",
                              data["diagnostics"][0]["message"])
        data = self.reject("module tests::is1;\nfoo bar;\nfn main() {}\n", "E0003")
        self.assertIn("expected function or constant declaration", data["diagnostics"][0]["message"])

    def test_interface_impl_concrete(self):
        # R4c c2 slice 1 (IS1 A4 form): conformance on a concrete struct; methods resolve through
        # the ordinary method lookup, Self / Self.Name substitute the conforming type.
        self.native(
            "module tests::iface;\n"
            "interface Shape { type Unit; fn area(self: &Self): Self.Unit; fn scaled(self: &Self, k: i32): Self; }\n"
            "struct Square impl Shape { side: i32; }\n"
            "type Square.Unit = i32;\n"
            "fn Square.area(self: &Square): i32 { return self.side * self.side; }\n"
            "fn Square.scaled(self: &Self, k: i32): Self { return Square { side: self.side * k }; }\n"
            "fn main(): i32 { let s = Square { side: 3 }; let t = s.scaled(2); return s.area() + t.area(); }\n",
            exit_code=45)

    def test_interface_self_in_impl_body(self):
        # c2 slice 2: `Self` in a conformance method body names the target (literal, static call, type).
        self.native(
            "module tests::iface;\n"
            "interface Make { type Unit; fn make(k: i32): Self; fn unit(self: &Self): Self.Unit; }\n"
            "struct Sq impl Make { side: i32; }\n"
            "type Sq.Unit = i32;\n"
            "fn Sq.make(k: i32): Self { let s: Self = Self { side: k }; return s; }\n"
            "fn Sq.unit(self: &Self): Self.Unit { let t = Self.make(self.side + 1); let u: Self.Unit = t.side; return u; }\n"
            "fn main(): i32 { let s = Sq.make(41); return s.unit(); }\n",
            exit_code=42)

    def test_interface_impl_rules(self):
        # IS1 A4: conformance-list form (`struct Sq impl Shape` + `fn Sq.m` / `type Sq.Unit`).
        head = "module tests::iface;\ninterface Shape { type Unit; fn area(self: &Self): i32; }\n"
        sq = "struct Sq impl Shape { side: i32; }\n"
        ok = "type Sq.Unit = i32; fn Sq.area(self: &Sq): i32 { return 1; }"
        # Spec 11 rule -> (code, message); D568: the E041x block.
        cases = {
            "missing": (sq + "type Sq.Unit = i32;", "E0412", "missing method 'area'"),
            "missing type": (sq + "fn Sq.area(self: &Sq): i32 { return 1; }", "E0412", "missing associated type 'Unit'"),
            "mismatch": (sq + "type Sq.Unit = i32; fn Sq.area(self: &Sq): i64 { return 1; }", "E0413", "does not match"),
            "receiver": (sq + "type Sq.Unit = i32; fn Sq.area(self: &mut Sq): i32 { return 1; }", "E0413", "does not match"),
            "duplicate": ("struct Sq impl Shape, Shape { side: i32; }\n" + ok, "E0418", "already"),
            "unknown": ("struct Sq impl Nope { side: i32; }\n" + ok, "E0102", "unknown interface"),
            # Spec 11: conformance through an alias or a self-qualified path is unsupported.
            "alias": ("struct Sq { side: i32; }\ntype Al = Sq; Al impl Shape; " + ok, "E0111", "through an alias is"),
            "self path": ("struct Sq { side: i32; }\ntests::iface::Sq impl Shape; " + ok, "E0111", "through a qualified path"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(head + body + "\nfn main() {}\n", code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        self.accept(head + sq + ok + "\nfn main() {}\n")
        # IS1 A4: an extra inherent method is no error, and an inherent `fn Sq.area` IS the
        # implementation (the old `extra` E0413 / `clash` E0416 cases now accept).
        self.accept(head + sq + ok + " fn Sq.other(self: &Sq) {}\nfn main() {}\n")
        # IS1 A5: the legacy `impl` block is E0701.
        self.reject(head + "struct Sq { side: i32; }\nimpl Shape for Sq { type Unit = i32; fn area(self: &Sq): i32 { return 1; } }\nfn main() {}\n", "E0701")
        # c2 slice 3: requirement types resolve without any conformance.
        for body, code, message in [("interface Bad { fn f(self: &Self, x: Nope); }", "E0100", "unknown type 'Nope'"),
                                    ("interface Bad { fn f(self: &Self): Self.Missing; }", "E0102", "no associated type 'Missing'")]:
            with self.subTest(requirement=body):
                data = self.reject("module tests::iface;\n" + body + "\nfn main() {}\n", code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # c2 slice 4: an unknown requirement type reports once, even with a method to compare.
        data = self.reject("module tests::iface;\ninterface Bad { fn f(self: &Self, x: Nope); }\nstruct Sq impl Bad { side: i32; }\n"
                           "fn Sq.f(self: &Sq, x: i32) {}\nfn main() {}\n", "E0100")
        self.assertEqual(sum("Nope" in d["message"] for d in data["diagnostics"]), 1, data)
        # c2 slice 3: the implicit returned-borrow source (receiver) compares with an explicit one.
        pick = "module tests::iface;\ninterface Pick { fn pick(self: &Self, o: &i32): &i32; }\nstruct Sq impl Pick { side: i32; }\n"
        self.accept(pick + "fn Sq.pick(self: &Sq, o: &i32): &i32 from self { return &self.side; }\nfn main() {}\n")
        self.accept(pick + "fn Sq.pick(self: &Sq, o: &i32): &i32 { return &self.side; }\nfn main() {}\n")
        data = self.reject(pick + "fn Sq.pick(self: &Sq, o: &i32): &i32 from o { return o; }\nfn main() {}\n", "E0413")
        self.assertTrue(any("does not match" in d["message"] for d in data["diagnostics"]), data)
        # Public interface + public type: the conforming method must be `pub`.
        data = self.reject("module tests::iface;\npub interface Shape { fn area(self: &Self): i32; }\n"
                           "pub struct Sq impl Shape { side: i32; }\nfn Sq.area(self: &Sq): i32 { return 1; }\n"
                           "fn main() {}\n", "E0417")
        self.assertTrue(any("must be 'pub'" in d["message"] for d in data["diagnostics"]), data)

    def test_interface_impl_coherence(self):
        # Spec 11 coherence (D700): a conformance lives in a module owning one of its parts (E0415, D568).
        source = self.module_fixture({
            "main.cx": "module app; import shapes as s; import squares as q; q::Sq impl s::Shape; pub fn q::Sq.area(self: &q::Sq): i32 { return 1; } fn main() {}",
            "shapes.cx": "module shapes; pub interface Shape { fn area(self: &Self): i32; }",
            "squares.cx": "module squares; pub struct Sq { pub side: i32; }",
        })
        data = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertTrue(any(d["code"] == "E0415" and "one of its parts" in d["message"]
                            for d in data["diagnostics"]), data)
        # The type's module may implement a foreign interface; callers elsewhere see the method.
        source = self.module_fixture({
            "main.cx": "module app; import shapes as s; import squares as q; fn main(): i32 { let v = q::make(); return v.area(); }",
            "shapes.cx": "module shapes; pub interface Shape { fn area(self: &Self): i32; }",
            "squares.cx": "module squares; import shapes as s; pub struct Sq impl s::Shape { pub side: i32; } pub fn Sq.area(self: &Sq): i32 { return self.side + 40; } pub fn make(): Sq { return Sq { side: 2 }; }",
        })
        executable = source.parent / ("iface.exe" if os.name == "nt" else "iface")
        result = self.invoke("build", source, "-o", executable, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)

    def test_interface_impl_enum_primitive(self):
        # c2 slice 4 (D570, IS1 A4 form): an enum list and a primitive statement; their methods are `fn T.m`.
        self.native(
            "module tests::iface;\n"
            "interface Score { fn score(self: &Self): i32; fn make(k: i32): Self; }\n"
            "enum Color impl Score { red, green }\n"
            "fn Color.score(self: &Color): i32 { let c = *self; return match c { .red => 30, .green => 2, }; }\n"
            "fn Color.make(k: i32): Self { return Color.green; }\n"
            "i32 impl Score;\n"
            "fn i32.score(self: &i32): i32 { return *self + 1; } fn i32.make(k: i32): Self { return k; }\n"
            "fn main(): i32 { let c = Color.red; let n: i32 = 9; let g = Color.make(0); return c.score() + n.score() + g.score(); }\n",
            exit_code=42)
        head = "module tests::iface;\ninterface Score { fn score(self: &Self): i32; }\n"
        cases = {
            "no impl": ("enum E { a } fn main() { let e = E.a; let x = e.score(); }", "E0102", "has no method 'score'"),
            "alias": ("type Int = i32; Int impl Score; fn i32.score(self: &i32): i32 { return 1; } fn main() {}", "E0111", "through an alias"),
            "composite": ("i32? impl Score; fn main() {}", "E0003", "expected function or constant declaration"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(head + body + "\n", code, "unsupported" if code == "E0901" else "error")
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # IS1 A4: the old `twice` E0416 now accepts: one `fn E.score` meets both same-named requirements.
        self.native(head + "interface Other { fn score(self: &Self): i32; }\nenum E impl Score, Other { a }\n"
                    "fn E.score(self: &E): i32 { return 7; }\nfn other<T: Other>(x: &T): i32 { return x.score(); }\n"
                    "fn main(): i32 { let e = E.a; return other(&e); }\n", exit_code=7)
        # Coherence (spec 11): a primitive has no module, so only the interface's module declares it.
        source = self.module_fixture({
            "main.cx": "module app; import shapes as s; i32 impl s::Shape; pub fn i32.area(self: &i32): i32 { return 1; } fn main() {}",
            "shapes.cx": "module shapes; pub interface Shape { fn area(self: &Self): i32; }",
        })
        data = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertTrue(any(d["code"] == "E0415" and "a primitive has no module" in d["message"]
                            for d in data["diagnostics"]), data)
        # The interface's module impls for a primitive and for a foreign enum; an importer calls both.
        source = self.module_fixture({
            "main.cx": "module app; import shapes as s; import colors as c; fn main(): i32 { let n: i32 = 30; let k = c::Color.blue; return n.area() + k.area(); }",
            "shapes.cx": "module shapes; import colors as c; pub interface Shape { fn area(self: &Self): i32; } "
                         "i32 impl Shape; pub fn i32.area(self: &i32): i32 { return *self + 2; } "
                         "c::Color impl Shape; pub fn c::Color.area(self: &c::Color): i32 { return 10; }",
            "colors.cx": "module colors; pub enum Color { blue }",
        })
        executable = source.parent / ("iface.exe" if os.name == "nt" else "iface")
        result = self.invoke("build", source, "-o", executable, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)

    def test_interface_generic_impl(self):
        # c2 slice 4 (D571, IS1 A4 form): `interface I<T>` + `struct S impl I<u32>` substitute T per conformance.
        head = ("module tests::iface;\n"
                "interface Conv<T> { fn conv(self: &Self): T; fn both(self: &Self, x: T): T?; }\n")
        self.native(head + "struct S impl Conv<u32> { v: u32; }\nfn S.conv(self: &S): u32 { return self.v; } "
                    "fn S.both(self: &S, x: u32): u32? { return x + self.v; }\n"
                    "fn main(): i32 { let s = S { v: 20 }; let k = s.both(2); return (s.conv() + 20) as i32 + 2; }\n",
                    exit_code=42)
        ok = "fn S.conv(self: &S): u32 { return 1; } fn S.both(self: &S, x: u32): u32? { return x; }"
        cases = {
            "mismatch": ("struct S impl Conv<u64> { v: u32; } " + ok, "E0413", "does not match"),
            "arity": ("struct S impl Conv { v: u32; } " + ok, "E0102", "takes 1 type argument"),
            "extra args": ("interface Plain { fn p(self: &Self); } struct S impl Plain<u32> { v: u32; } fn S.p(self: &S) {}", "E0102", "takes 0 type argument"),
            "duplicate param": ("interface Two<T, T> { fn p(self: &Self); }", "E0101", "duplicate type parameter"),
            "bounded param": ("interface Bad<T: Conv> { fn p(self: &Self); }", "E0901", "not checked yet"),
            "unknown arg": ("struct S impl Conv<Nope> { v: u32; } " + ok, "E0100", "unknown type 'Nope'"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(head + body + "\nfn main() {}\n", code, "unsupported" if code == "E0901" else "error")
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # c2 slice 4 review nit: composite type arguments are distinct instances (the old key
        # used the bare name, so `Tag<i32?>` / `Tag<u8?>` reported E0101 duplicate).
        tags = "module tests::iface;\ninterface Tag<T> { type Unit; }\n"
        args = ["i32?", "u8?", "&i32", "i32", "i32[2]", "i32[3]"]
        self.accept(tags + "struct S impl " + ", ".join("Tag<" + a + ">" for a in args) + " { v: u32; }\n" +
                    "".join("type S.Tag<" + a + ">.Unit = i32;\n" for a in args) + "fn main() {}\n")
        self.reject(tags + "struct S impl Tag<i32?>, Tag<i32?> { v: u32; }\ntype S.Tag<i32?>.Unit = i32;\nfn main() {}\n", "E0418")
        # Spec 11 operator coherence (D700): a primitive statement may live in a type argument's module.
        source = self.module_fixture({
            "main.cx": "module app; import ops as o; struct V { x: i32; } i32 impl o::Scale<V>; pub fn i32.scale(self: &i32, v: V): i32 { return *self * v.x; } "
                       "fn main(): i32 { let k: i32 = 6; return k.scale(V { x: 7 }); }",
            "ops.cx": "module ops; pub interface Scale<T> { fn scale(self: &Self, v: T): i32; }",
        })
        executable = source.parent / ("iface.exe" if os.name == "nt" else "iface")
        result = self.invoke("build", source, "-o", executable, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)

    def test_interface_impl_for_foreign_type(self):
        # Spec 11 coherence, c2 slice 2 (IS1 A4 form): the interface's module declares the statement
        # `q::Sq impl Shape;` for a foreign struct; a third module calls the method through the value.
        files = {
            "main.cx": "module app; import squares as q; import shapes as s; fn main(): i32 { let v = q::make(); return v.area() + s::twice(&v); }",
            "shapes.cx": "module shapes; import squares as q; pub interface Shape { fn area(self: &Self): i32; } q::Sq impl Shape; pub fn q::Sq.area(self: &q::Sq): i32 { return self.side + 10; } pub fn twice(v: &q::Sq): i32 { return v.area() * 2; }",
            "squares.cx": "module squares; pub struct Sq { pub side: i32; } pub fn make(): Sq { return Sq { side: 4 }; }",
        }
        source = self.module_fixture(files)
        executable = source.parent / ("ifacef.exe" if os.name == "nt" else "ifacef")
        result = self.invoke("build", source, "-o", executable, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
        # Two `Sq.area` definitions (inherent in squares, statement method in shapes) clash (E0416).
        clash = dict(files, **{"squares.cx": files["squares.cx"] + " pub fn Sq.area(self: &Sq): i32 { return 1; }"})
        data = self.envelope(self.invoke("check", self.module_fixture(clash), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0416" and "already defined for" in d["message"]
                            for d in data["diagnostics"]), data)
        # A private impl method is not callable from a third module (E0111).
        private = dict(files, **{"shapes.cx": files["shapes.cx"].replace("pub fn q::Sq.area", "fn q::Sq.area")})
        data = self.envelope(self.invoke("check", self.module_fixture(private), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0111" and "is private" in d["message"]
                            for d in data["diagnostics"]), data)
        # D569: a caller must import the impl's module (its cache key then covers the impl).
        unimported = dict(files, **{"main.cx": "module app; import squares as q; import shapes as s; import other as o; fn main(): i32 { return 0; }",
                                    "other.cx": "module other; import squares as q; pub fn f(v: &q::Sq): i32 { return v.area(); }"})
        data = self.envelope(self.invoke("check", self.module_fixture(unimported), "--format", "json"))
        self.assertTrue(any(d["code"] == "E0102" and "import shapes" in d["message"]
                            for d in data["diagnostics"]), data)
        # Spec 11: a foreign target through a local or qualified alias is unsupported (E0111).
        impl = "q::Sq impl Shape;"
        aliased = {
            "local": dict(files, **{"shapes.cx": files["shapes.cx"].replace(impl, "type Al = q::Sq; Al impl Shape;")}),
            "qualified": dict(files, **{"shapes.cx": files["shapes.cx"].replace(impl, "q::Al impl Shape;"),
                                        "squares.cx": files["squares.cx"] + " pub type Al = Sq;"}),
        }
        for label, variant in aliased.items():
            with self.subTest(alias=label):
                self.assertNotEqual(variant["shapes.cx"], files["shapes.cx"])
                data = self.envelope(self.invoke("check", self.module_fixture(variant), "--format", "json"))
                self.assertTrue(any(d["code"] == "E0111" and "through an alias" in d["message"]
                                    for d in data["diagnostics"]), data)

    def test_generics_parse_then_refused(self):
        # R4c c1 (D114): generic declarations and type arguments parse; the checker refuses each
        # use with E0901 (never a crash) until generics are checked. c3 slice 1 checks free generic
        # fns (test_generic_fn_checked_once); const params, impl methods with type params stay E0901 (D468).
        # c5 slice 1 checks generic structs / enums (test_generic_types); args on a non-generic type stay E0901.
        refused = [
            "fn id<const N: usize>(x: i32): i32 { return x; } fn main() {}",
            "type Bytes<const N: usize> = u8[N]; fn main() {}",
            "struct Holder { x: i32; } fn f(b: &Map<u8, Holder>) {} fn main() {}",
            "fn f(m: Mat<3, -4>) {} fn main() {}",
            "struct Pair { a: u8; } fn main() { let p = new Pair<u8> { a: 1 }; }",
            "struct Pair { a: u8; } fn main() { let p: Pair<u8> = { a: 1 }; }",
            "struct Pair { a: u8; } fn main() { let p = Pair<u8>.make(); }",
            # Every other checker site that resolves a written type (c1 review nit).
            "fn main() { let x = 1 as i32<u8>; }",
            "fn f(): void<u8> {} fn main() {}",
            "fn f(): (i32<u8>)? { return null; } fn main() {}",
            "fn f(): i32<u8>[2] { return [1, 2]; } fn main() {}",
            "fn f(x: &mut Vec<u8>) {} fn main() {}",
            "struct S { a: Vec<u8>; } fn main() {}",
            "const C: i32<u8> = 1; fn main() {}",
            "type A = Vec<u8>; fn main() {}",
            "enum E { A { v: Vec<u8> } } fn main() {}",
            "enum Err { Bad } fn f(): i32 fails Err<u8> { return 1; } fn main() {}",
            "fn main() { var x: i32<u8> = 1; }",
        ]
        for body in refused:
            with self.subTest(body=body):
                self.reject("module tests::generic;\n" + body, "E0901", "unsupported")
        # IS1 A5 (was a legacy impl block, E0901): a generic `fn S.get<T>` meeting a non-generic
        # requirement is a signature mismatch.
        self.reject("module tests::generic;\ninterface I { fn get(self: &Self): i32; } struct S impl I { a: i32; }"
                    " fn S.get<T>(self: &S): i32 { return self.a; } fn main() {}", "E0413")

    def test_generic_fn_checked_once(self):
        # R4c c3 slice 1 (D115): a free generic fn's body is checked (and borrow-checked) once at
        # its definition; type parameters are opaque, only bounds give methods. Calls stay E0901.
        head = ("module tests::gen;\n"
                "interface Shape { fn area(self: &Self): i32; fn scaled(self: &Self, k: i32): Self; }\n"
                "interface Named { fn label(self: &Self): i32; }\n"
                "interface Sized2 { fn area(self: &Self): i32; }\n"
                "struct Sq impl Shape { side: i32; }\n"
                "fn Sq.area(self: &Sq): i32 { return self.side * self.side; }"
                " fn Sq.scaled(self: &Sq, k: i32): Sq { return Sq { side: self.side * k }; }\n")
        good = ("fn total<T: Shape + Named, U>(a: &T, b: &T, u: U): U {"
                " let c = a.scaled(2); let n = a.area() + b.area() + c.area() + a.label(); return move u; }\n")
        self.accept(head + good + "fn main() {}\n")
        # Defined, never called: the executable builds and runs (instances come with c4).
        self.native(head + good + "fn main(): i32 { let s = Sq { side: 3 }; return s.area(); }\n",
                    exit_code=9)
        cases = {
            "unbounded method": ("fn f<T>(x: &T): i32 { return x.area(); }", "E0102", "has no method 'area'"),
            "missing bound": ("fn f<T: Named>(x: &T): i32 { return x.area(); }", "E0102", "add a bound"),
            "unknown bound": ("fn f<T: Nope>(x: &T) {}", "E0102", "unknown interface 'Nope'"),
            "duplicate bound": ("fn f<T: Shape + Shape>(x: &T) {}", "E0101", "duplicate bound"),
            "two bounds, one name": ("fn f<T: Shape + Sized2>(x: &T): i32 { return x.area(); }", "E0101", "more than once"),
            "duplicate param": ("fn f<T, T>(x: &T) {}", "E0101", "duplicate type parameter"),
            "builtin name": ("fn f<i32>(x: i32) {}", "E0102", "shadows a builtin"),
            "opaque arithmetic": ("fn f<T>(x: T, y: T) { let z = x + y; }", "E0102", ""),
            "opaque mismatch": ("fn f<T, U>(x: T): U { return move x; }", "E0102", ""),
            "wrong method arity": ("fn f<T: Shape>(x: &T): T { return x.scaled(); }", "E0102", "wrong argument count"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(head + body + "\nfn main() {}\n", code,
                                   "unsupported" if code == "E0901" else "error")
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # An executable's main cannot be generic (E0107, build only: check is library-shaped).
        source = self.fixture(head + "fn main<T>() {}\n")
        data = self.envelope(self.invoke("build", source, "-o", source.parent / "m.exe", "--format", "json"))
        self.assertIn("E0107", [d["code"] for d in data["diagnostics"]], data)
        # Opaque = not Copy: a second use after a move is the borrow checker's, run on the body.
        self.reject(head + "fn f<T>(x: T): T { let a = move x; return move x; }\nfn main() {}\n", "E0201")
        # Body errors are reported once, at the definition, however many calls there are (the
        # calls themselves check: c3 slice 2).
        text = head + ("fn f<T>(x: &T): i32 { return x.area(); }\n"
                       "fn g(s: &Sq) { let a = f(s); }\nfn h(s: &Sq) { let b = f(s); }\nfn main() {}\n")
        data = self.reject(text, "E0102")
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0102"], data)

    def test_generic_call_checked(self):
        # R4c c3 slice 2 (D115, D458-D461): a call binds each type parameter from explicit
        # `f<..>` args, the expected type, then the arguments; bindings must meet their bounds
        # (a checked impl, `Copy` = copyable). `check` accepts; a build stays E0901 until c4.
        head = ("module tests::call;\n"
                "interface Shape { fn area(self: &Self): i32; }\n"
                "struct Sq impl Shape { side: i32; }\nstruct Blob { n: i32; }\n"
                "fn Sq.area(self: &Sq): i32 { return self.side * self.side; }\n"
                "fn id<T>(x: T): T { return move x; }\n"
                "fn area_of<T: Shape>(x: &T): i32 { return x.area(); }\n"
                "fn pair<T: Copy>(x: T): T { let a = x; let b = x; return b; }\n"
                "fn first<T, U>(x: T, y: U): T { return move x; }\n"
                "fn make<T>(): T? { return null; }\n"
                "fn pick_or<T>(x: T?, y: T): T { return move y; }\n"
                "fn relay<T: Shape>(x: &T): i32 { return area_of(x); }\n")
        good = ("fn use_all(s: &Sq) {"
                " let a: i32 = id(3); let b: i64 = id(4); let c = id<u8>(5);"
                " let d = area_of(s) + relay(s); let e: u16 = pair(7);"
                " let f = first(true, Sq { side: 1 }); let g: bool = f;"
                " let h = make<i32>(); let i: i32? = make();"
                " let j = id(make<i32>()); let k = pick_or(make(), 3); }\n")
        self.accept(head + good + "fn main() {}\n")
        cases = {
            "inference fail": ("fn g() { let x = make(); }", "cannot infer type parameter 'T'"),
            "nested inference fail": ("fn g() { let x = id(make()); }", "cannot infer type parameter"),
            "wrong arity": ("fn g() { let x = id<i32, i32>(1); }", "takes 1 type argument, got 2"),
            "unsatisfied bound": ("fn g(b: &Blob) { let x = area_of(b); }", "does not implement Shape"),
            "unsatisfied Copy": ("fn g() { var n = 1; let x = pair(&mut n); }", "does not implement Copy"),
            "explicit arg mismatch": ("fn g() { let x = id<bool>(1); }", ""),
            "bound not forwarded": ("fn g<T>(x: &T): i32 { return area_of(x); }", "does not implement Shape"),
            "argument shape": ("fn g() { let x = area_of(3); }", "does not fit"),
            "not generic": ("fn k(x: i32) {} fn g() { k<i32>(1); }", "is not generic"),
            "linear + Copy": ("fn g<linear T: Copy>(x: T) {}", "both linear and Copy"),
            # D-C130: the old bound spelling is an error naming the prefix fix.
            "old Linear bound": ("fn g<T: Linear>(x: T) {}", "write the prefix `<linear T>`"),
        }
        for label, (body, message) in cases.items():
            with self.subTest(rule=label):
                # An unmet interface bound is E0414 (no declared conformance); Copy stays E0102.
                code = "E0414" if "Shape" in message else "E0102"
                data = self.reject(head + body + "\nfn main() {}\n", code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # Without `Copy` the same body as `pair` needs explicit moves (E0205, D458).
        self.reject(head + "fn twice<T>(x: T) { let a = x; let b = x; }\nfn main() {}\n", "E0205")
        # Copy belongs to the parameter, not its spelling: `T?` of an unbounded T elsewhere stays
        # noncopyable (composites intern per parameter leaf).
        copy_opt = "fn c<T: Copy>(x: T?) { let y = x; let z = x; }\n"
        self.accept(head + copy_opt + "fn main() {}\n")
        data = self.reject(head + copy_opt + "fn d<T>(x: T?) { let y = x; let z = x; }\nfn main() {}\n", "E0205")
        self.assertEqual(len(data["diagnostics"]), 1, data)
        # R4c c4: a checked call in an executable now builds (instances lowered).
        self.native(head + "fn main(): i32 { return id(3); }\n", exit_code=3)

    def test_generic_instances_lowered(self):
        # R4c c4 slice 1 (D116, D117): free generic fns called from non-generic code build and
        # run at O0 and O2: worklist from call sites, nested instances, bound methods resolved
        # on the concrete type, `instances` counted in timings.
        text = ("module tests::inst;\n"
                "interface Shape { fn area(self: &Self): i32; }\n"
                "struct Sq impl Shape { side: i32; }\n"
                "fn Sq.area(self: &Sq): i32 { return self.side * self.side; }\n"
                "fn id<T>(x: T): T { return move x; }\n"
                "fn area_of<T: Shape>(x: &T): i32 { return x.area(); }\n"
                "fn twice<T: Shape>(x: &T): i32 { return area_of(x) + area_of(x); }\n"
                "fn pick<T: Copy>(a: T, b: T, first: bool): T { if (first) { return a; } return b; }\n"
                "fn main(): i32 {\n let s = Sq { side: 3 };\n let a = id(4);\n let b: u8 = id(5);\n"
                " let c = pick(10, 20, false);\n let d = pick(true, false, true);\n"
                " if (!d) { return 1; }\n return a + (b as i32) + c + twice(&s) - area_of(&s);\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=38, mode=mode)
        source = self.fixture(text)
        timing = source.parent / "t.json"
        result = self.invoke("build", source, "-o", source.parent / "m.exe", "--timings", timing, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stderr)
        # id<i32>, id<u8>, pick<i32>, pick<bool>, twice<Sq>, area_of<Sq> (shared with twice's).
        self.assertEqual(json.loads(timing.read_text())["counters"]["instances"], 6)
        # O0 IR: instances are linkonce_odr hidden in a comdat, named base + $g + 32 hex.
        executable = source.parent / "ir.exe"
        ir = self.invoke("build", source, "-o", executable, "--emit-llvm", "--format", "json")
        self.assertEqual(ir.returncode, 0, ir.stderr)
        slots = [path.parent for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                 if json.loads(path.read_text())["output"] == str(executable)]
        text_ir = "".join(p.read_text() for slot in slots for p in (slot / "ir").glob("*.ll"))
        self.assertRegex(text_ir, r"define linkonce_odr hidden i32 @\"?crux_fn_tests\.inst\$id\$g[0-9a-f]{32}\"?\(.*comdat")
        # Polymorphic recursion (an expanding cycle, D117): E0002 at once, not after 4096 clones.
        poly = ("module tests::poly;\n"
                "fn f<T: Copy>(x: T, n: i32): i32 { if (n == 0) { return 0; } let a: T[1] = [x; 1]; return f(a, n - 1); }\n"
                "fn main(): i32 { return f(1, 3); }\n")
        source = self.fixture(poly)
        started = time.monotonic()
        data = self.envelope(self.invoke("build", source, "-o", source.parent / "p.exe", "--format", "json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0002"], data)
        self.assertLess(time.monotonic() - started, 10 * SCALE)

    def test_generic_instances_cleanup(self):
        # c4 slice 2 (D465): instances over types with cleanup (owners, aggregates holding them)
        # move and drop by the substituted types: every allocation freed once, in order, O0 + O2;
        # under ASan (when this build captured its runtime) the same program runs clean.
        body = ("struct Item{value:i32;} struct Pair{a:own Item;b:own Item;}"
                "fn id<T>(x:T):T{return move x;} fn sink<T>(x:T){}"
                "fn keep<T>(a:T,b:T,first:bool):T{if(first){return move a;}return move b;}"
                "fn peek<T>(x:&T,y:&T):bool{return true;}"
                "fn main():i32{let p=new Item{value:30};let q=id(move p);sink(new Item{value:7});"
                "let r=keep(new Item{value:1},new Item{value:2},false);"
                "let pair=id(Pair{a:new Item{value:4},b:new Item{value:6}});sink(move pair.a);"
                "if(!peek(&q,&r)){return 1;}return q.value+r.value+pair.b.value+4;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.resources(body, frees=[2, 3, 5, 6, 4, 1], mode=mode)
        source = self.fixture("module resources; " + body)
        executable = source.parent / "asan.exe"
        data = self.envelope(self.invoke("build", source, "-o", executable, "--sanitize=address", "--format", "json"))
        if data["diagnostics"] and data["diagnostics"][0]["code"] == "E0816":
            return  # no ASan runtime captured by this build
        self.assertEqual(data["diagnostics"], [], data)
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=30 * SCALE)
        self.assertEqual(run.returncode, 42, run.stderr)

    def test_sanitize_address_sinks_agree_on_glue(self):
        # h2-6d (D689): `sanitize_address` comes from lowering, so the TextSink prints it on every
        # definition the LlvmSink builds: generic drop glue (`Holder<own Item>`, an aggregate of
        # owners), instance bodies and the `main` shim. The old LLVM-module-only pass left the
        # text without it -> sink check E9000 on `crux_drop$...`.
        source = self.fixture("module resources;\nstruct Item { value: i32; }\n"
                              "struct Holder<T> { item: T; }\nstruct Pair { a: own Item; b: own Item; }\n"
                              "fn wrap<T>(x: T): Holder<T> { return Holder { item: move x }; }\n"
                              "fn main(): i32 { let h = wrap(new Item { value: 40 });"
                              " let p = wrap(Pair { a: new Item { value: 1 }, b: new Item { value: 1 } });"
                              " return h.item.value + p.item.a.value + p.item.b.value; }\n")
        executable = source.parent / "glue.exe"
        checked = dict(os.environ, CRUX_INTERNAL_SINK_CHECK="1")
        data = self.envelope(self.invoke("build", source, "-o", executable, "--sanitize=address",
                                         "--format", "json", env=checked))
        if data["diagnostics"] and data["diagnostics"][0]["code"] == "E0816":
            return  # no ASan runtime captured by this build
        self.assertEqual(data["diagnostics"], [], data)
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=30 * SCALE)
        self.assertEqual(run.returncode, 42, run.stderr)

    def test_generic_instance_recheck(self):
        # D115 / D466: CRUX_INTERNAL_RECHECK_INSTANCES=1 rechecks every instance (substitution
        # complete + borrow check) and a correct program still builds and runs; `fault` keeps the
        # first instance's result unsubstituted and the recheck reports E9000.
        source = self.fixture("module tests::recheck;\nstruct B { v: i32; }\n"
                              "fn id<T>(x: T): T { return move x; }\n"
                              "fn first<T>(a: &T, b: &T): &T from a { return a; }\n"
                              "fn main(): i32 { let p = new B { v: 5 }; let q = id(move p);"
                              " let r = new B { v: 1 }; let f = first(&q, &r); return f.v + id(2); }\n")
        executable = source.parent / "recheck.exe"
        on = dict(os.environ, CRUX_INTERNAL_RECHECK_INSTANCES="1")
        result = self.invoke("build", source, "-o", executable, "--format", "json", env=on)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(subprocess.run([str(executable)]).returncode, 7)
        fault = dict(os.environ, CRUX_INTERNAL_RECHECK_INSTANCES="fault")
        data = self.envelope(self.invoke("build", source, "-o", source.parent / "fault.exe", "--format", "json", env=fault))
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E9000"], data)
        self.assertIn("keeps a type parameter", data["diagnostics"][0]["message"])

    def test_generic_methods(self):
        # c3 slice 3 (D468): inherent methods with type params check once and lower through
        # c4: inferred from args, explicit `S.m<T>()` / `v.m<T>()`, bound calls with params,
        # qualified `m::f<T>()` across modules. O0 + O2.
        head = ("module tests::gm;\n"
                "interface Shape { fn area(self: &Self): i32; fn scaled(self: &Self, k: i32): i32; }\n"
                "struct Sq impl Shape { side: i32; }\n"
                "fn Sq.area(self: &Sq): i32 { return self.side * self.side; }"
                " fn Sq.scaled(self: &Sq, k: i32): i32 { return self.side * k; }\n"
                "struct Holder { n: i32; }\n"
                "fn Holder.add<T: Shape>(self: &Holder, x: &T): i32 { return self.n + x.area() + x.scaled(2); }\n"
                "fn Holder.pick<T>(a: T, b: T, first: bool): T { if (first) { return move a; } return move b; }\n"
                "fn Holder.plain(self: &Holder): i32 { return self.n; }\n")
        main = ("fn main(): i32 { let b = Holder { n: 1 }; let s = Sq { side: 3 };"
                " let z = Holder.pick<i64>(1, 2, true); let w = b.add<Sq>(&s);"
                " return b.add(&s) + Holder.pick(4, 5, false) + (z as i32) + w - 16; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(head + main, exit_code=22, mode=mode)
                # Called from a generic body, and over an owner (cleanup type).
                self.native("module tests::nest;\nstruct Holder { n: i32; }\n"
                            "fn Holder.pick<T>(self: &Holder, a: T, b: T, first: bool): T { if (first) { return move a; } return move b; }\n"
                            "fn relay<T: Copy>(b: &Holder, x: T, y: T): T { return b.pick(x, y, false); }\n"
                            "fn main(): i32 { let b = Holder { n: 1 }; let o = b.pick(new Holder { n: 4 }, new Holder { n: 7 }, true);"
                            " return relay(&b, 3, 9) + o.n; }\n", exit_code=13, mode=mode)
        cases = {
            "binding clash": ("fn g() { let x = Holder.pick(1, true, false); }", "expected i32, found bool", "E0102"),
            "unsatisfied bound": ("fn g(b: &Holder) { let x = b.add(&b); }", "does not implement Shape", "E0414"),
            "not generic": ("fn g(b: &Holder) { let x = b.plain<i32>(); }", "is not generic", "E0102"),
            "wrong arity": ("fn g() { let x = Holder.pick<i32, i32>(1, 2, true); }", "takes 1 type argument", "E0102"),
            # Builtin array / StringView methods are not generic either (was accepted silently).
            "builtin len": ("fn g() { let a: i32[3] = [1, 2, 3]; let n = a.len<i32>(); }", "is not generic", "E0102"),
            "builtin byte_len": ("fn g(s: std::string::StringView) { let n = s.byte_len<u8>(); }", "is not generic", "E0102"),
        }
        for label, (body, message, code) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(head + body + "\nfn main() {}\n", code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        self.import_program({
            "main.cx": "module app; import sc; fn main(): i32 { let b = sc::Bag { n: 2 };"
                       " return sc::id<i32>(3) + (b.put<i64>(4) as i32) + (sc::Bag.make<u8>(5) as i32) + b.put(b.n); }",
            "sc.cx": "module sc; pub fn id<T>(x: T): T { return move x; } pub struct Bag { pub n: i32; }"
                     " pub fn Bag.put<T>(self: &Bag, x: T): T { return move x; }"
                     " pub fn Bag.make<T>(x: T): T { return move x; }"}, exit_code=14)

    def test_generic_member_on_call_result(self):
        # Debt BUG (c3 slice 3): a member on a generic call result (`first(&q, &r).v`) took the
        # hint's unsubstituted `&T` and reported E0102 "type 'T' has no fields".
        self.native("module tests::mem;\nstruct B { v: i32; }\n"
                    "fn first<T>(a: &T, b: &T): &T from a { return a; }\n"
                    "fn main(): i32 { let q = new B { v: 5 }; let r = new B { v: 1 };"
                    " let x = first(&q, &r).v; return x + first(&r, &q).v; }\n", exit_code=6)

    def test_generic_instance_foreign_impl(self):
        # c4 slice 1 fix: a bound call on a type whose impl of the interface is written in the
        # interface's module (not the type's) links `crux_fn_<interface module>$T.m`; O0 and O2.
        self.import_program({
            "main.cx": "module app; import geo; import shp; fn main(): i32 { let s = geo::Sq { side: 3 }; return shp::area_of(&s); }",
            "geo.cx": "module geo; pub struct Sq { pub side: i32; }",
            "shp.cx": "module shp; import geo; pub interface Shape { fn area(self: &Self): i32; }"
                      " geo::Sq impl Shape; pub fn geo::Sq.area(self: &geo::Sq): i32 { return self.side + 7; }"
                      " pub fn area_of<T: Shape>(x: &T): i32 { return x.area(); }"}, exit_code=10)

    def test_generic_instance_impl_bound(self):
        # c4 slice 2 (D467): a bound call in an instance over an enum or a primitive links that
        # type's impl method (was E0901), O0 + O2.
        text = ("module tests::em;\ninterface Score { fn score(self: &Self): i32; }\n"
                "enum Color impl Score { red, green, }\n"
                "fn Color.score(self: &Color): i32 { return match *self { .red => 3, .green => 4, }; }\n"
                "i32 impl Score;\nfn i32.score(self: &i32): i32 { return *self + 1; }\n"
                "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
                "fn main(): i32 { let c = Color.green; let n: i32 = 10; return total(&c) + total(&n); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=15, mode=mode)
        # Enum declared in one module, its impl in the interface's module.
        self.import_program({
            "main.cx": "module app; import col; import sc; fn main(): i32 { let c = col::Color.green; return sc::total(&c); }",
            "col.cx": "module col; pub enum Color { red, green, }",
            "sc.cx": "module sc; import col; pub interface Score { fn score(self: &Self): i32; }"
                     " col::Color impl Score; pub fn col::Color.score(self: &col::Color): i32 { return match *self { .red => 3, .green => 9, }; }"
                     " pub fn total<T: Score>(x: &T): i32 { return x.score(); }"}, exit_code=9)

    def test_generic_instance_cache(self):
        # D116: an instance lives in the CGU that uses it, and that CGU's key folds the
        # provider's source: editing only the generic body (interface unchanged) rebuilds both
        # CGUs and the result changes (with the fold removed, main's stale object returned 1).
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { return dep::pick(1, 2); }",
            "dep.cx": "module dep; pub fn pick<T: Copy>(a: T, b: T): T { if (first()) { return a; } return b; }"
                      " fn first(): bool { return true; }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gen.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)
        dep.write_text(dep.read_text().replace("return a; } return b;", "return b; } return a;"))
        counters = build()
        self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (2, 0))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 2)

    def test_generic_types(self):
        # R4c c5 slice 1 (D471-D473): generic structs / enums check once with opaque fields;
        # each `Pair<u8, u64>` is its own nominal instance (fields re-resolved with the args):
        # literals with args or an expected instance, variant paths with args, contextual
        # variants, match on payloads, nested instances, generic fns over instances (inferred
        # through `&Pair<T, u8>`, instances made per substituted args), O0 + O2.
        text = ("module tests::gtypes;\n"
                "struct Pair<A, B> { a: A; b: B; }\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "struct Wrap<T> { inner: Opt<T>; n: u32; }\n"
                "fn get(o: Opt<u8>): i32 { match (o) { .some { v } => { return v as i32; } .none => { return 0; } } }\n"
                "fn second<T>(p: &Pair<T, u8>): u8 { return p.b; }\n"
                "fn wrap<T>(x: T): Opt<T> { return .some { v: move x }; }\n"
                "fn unwrap_or<T>(o: Opt<T>, d: T): T { match (move o) { .some { v } => { return move v; } .none => { return move d; } } }\n"
                "fn main(): i32 {\n"
                " let p = Pair<u8, u64> { a: 3, b: 40 };\n"
                " let q: Pair<i32, bool> = { a: 5, b: true };\n"
                " let r: Pair<i32, bool> = Pair { a: 1, b: false };\n"
                " let o = Opt<u8>.some { v: 7 };\n"
                " let n: Opt<u8> = Opt.none;\n"
                " let w = Wrap<u8> { inner: Opt<u8>.some { v: 2 }, n: 1 };\n"
                " let nested = Pair<Opt<u8>, u32> { a: .some { v: 9 }, b: 10 };\n"
                " let s = Pair<i32, u8> { a: 0, b: 6 };\n"
                " if (!q.b) { return 1; }\n if (r.b) { return 2; }\n"
                " let g = unwrap_or(wrap(4), 0) + (second(&s) as i32);\n"
                " return (p.a as i32) + (p.b as i32) + q.a + r.a + get(o) + get(n) + get(w.inner)"
                " + (w.n as i32) + get(nested.a) + (nested.b as i32) + g;\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=88, mode=mode)
        # Lowered instance types are the literals tests/layout_probe.cpp pins to clang.
        source = self.fixture(text)
        executable = source.parent / "ir.exe"
        ir = self.invoke("build", source, "-o", executable, "--emit-llvm", "--format", "json")
        self.assertEqual(ir.returncode, 0, ir.stderr)
        slots = [path.parent for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                 if json.loads(path.read_text())["output"] == str(executable)]
        text_ir = "".join(p.read_text() for slot in slots for p in (slot / "ir").glob("*.ll"))
        # H2.6b: an instance name holds `<`, `>`, `,` and a space, so text IR quotes it.
        self.assertIn('%"crux_user_tests.gtypes.Pair<u8, u64>" = type {i8, i64}\n', text_ir)
        self.assertIn('%"crux_user_tests.gtypes.Pair<tests.gtypes.Opt<u8>, u32>" = type '
                      '{%"crux_user_tests.gtypes.Opt<u8>", i32}\n', text_ir)
        self.assertIn('%"crux_user_tests.gtypes.Opt<u8>" = type { i32, {i8}, {} }\n', text_ir)
        # An instance's fn clone uses the instance made for its substituted args.
        self.assertIn('getelementptr %"crux_user_tests.gtypes.Pair<i32, u8>", ptr %v0, i32 0, i32 1', text_ir)

    def test_generic_types_cleanup(self):
        # c5 (D471): instances get copy / cleanup traits per arguments: `Pair<own Item, own Item>`
        # and `Opt<own Item>` drop their payloads once, in order (drop glue per instance), and
        # a generic fn moving an `Opt<T>` instance frees what it consumed; O0 + O2.
        body = ("struct Item{value:i32;} struct Pair<A,B>{a:A;b:B;} enum Opt<T>{some{v:T},none}"
                "fn take<T>(o:Opt<T>,d:T):T{match(move o){.some{v}=>{return move v;}.none=>{return move d;}}}"
                "fn main():i32{let p=Pair<own Item, own Item>{a:new Item{value:1},b:new Item{value:2}};"
                "let o=Opt<own Item>.some{v:new Item{value:30}};"
                "let n:Opt<own Item>=Opt.none;"
                "let x=take(move o,new Item{value:3});let y=take(move n,new Item{value:6});"
                "return p.a.value+p.b.value+x.value+y.value+3;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.resources(body, frees=[4, 5, 3, 2, 1], mode=mode)

    def test_generic_types_rejected(self):
        # c5 slice 1: one rejection per rule (arity, bare template, uninferable variant, copy
        # trait per instance, field type per instance); bounds / const params on types wait.
        prelude = "module tests::gbad; struct Pair<A, B> { a: A; b: B; } enum Opt<T> { some { v: T }, none } struct Item { v: i32; }\n"
        cases = {
            "arity": ("fn main() { let p = Pair<u8> { a: 1, b: 2 }; }", "E0102"),
            "bare type": ("fn f(p: Pair) {} fn main() {}", "E0102"),
            "bare variant": ("fn main() { let o = Opt.none; }", "E0102"),
            "field type": ("fn main() { let p = Pair<u8, bool> { a: 1, b: 2 }; }", "E0102"),
            "instance not copy": ("fn main() { let p = Pair<own Item, u8> { a: new Item { v: 1 }, b: 2 }; let q = p; let r = p; }", "E0205"),
            "borrowed arg": ("fn main() { let x = 1; let p = Pair<&i32, u8> { a: &x, b: 2 }; }", "E0204"),
        }
        for name, (body, code) in cases.items():
            with self.subTest(case=name):
                self.reject(prelude + body, code)
        # Bounds on struct params check since c5 slice 3 (test_generic_type_bounds); const params
        # on struct / enum types since c5 slice 7 (test_generic_type_const_params); methods on
        # a const-generic type wait for c6.
        for body in ("struct S<const N: usize> { a: u8; } fn S.m(self: &Self) {} fn main() {}",
                     "struct Holder { a: u8; } fn main() { let b = new Holder<u8> { a: 1 }; }"):
            with self.subTest(body=body):
                self.reject("module tests::gbad;\n" + body, "E0901", "unsupported")

    def test_generic_aliases(self):
        # c5 slice 2 (D474): `type Twin<T> = Pair<T, T>;` checks its target once with T opaque and
        # expands per use with the args bound: `Twin<u8>` is the instance `Pair<u8, u8>` (same
        # type as the spelled instance), aliases of aliases, a bare-parameter target, a generic fn
        # over `&Flip<T, u8>` (parametric shape), O0 + O2.
        text = ("module tests::galias;\n"
                "struct Pair<A, B> { a: A; b: B; }\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "type Twin<T> = Pair<T, T>;\n"
                "type Flip<A, B> = Pair<B, A>;\n"
                "type Maybe<T> = Opt<T>;\n"
                "type Id<T> = T;\n"
                "type TwinOf<T> = Twin<Id<T>>;\n"
                "fn sum(p: Twin<u8>): i32 { return (p.a as i32) + (p.b as i32); }\n"
                "fn front<T>(p: &Flip<T, u8>): u8 { return p.a; }\n"
                "fn get(o: Maybe<u8>): i32 { match (o) { .some { v } => { return v as i32; } .none => { return 0; } } }\n"
                "fn main(): i32 {\n"
                " let t: Twin<u8> = { a: 1, b: 2 };\n"
                " let same: Pair<u8, u8> = t;\n"
                " let f: Flip<bool, u8> = Pair<u8, bool> { a: 5, b: true };\n"
                " let m: Maybe<u8> = .some { v: 7 };\n"
                " let i: Id<i32> = 10;\n"
                " let w: TwinOf<u16> = Pair<u16, u16> { a: 30, b: 33 };\n"
                " if (!f.b) { return 1; }\n"
                " return sum(same) + (front(&f) as i32) + get(m) + i + (w.a as i32) + (w.b as i32);\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=88, mode=mode)
        prelude = "module tests::galiasbad; struct Pair<A, B> { a: A; b: B; } type Twin<T> = Pair<T, T>;\n"
        cases = {
            "arity": ("fn f(p: Twin<u8, u8>) {} fn main() {}", "E0102"),
            "bare": ("fn f(p: Twin) {} fn main() {}", "E0102"),
            "unknown in target": ("type Bad<T> = Pair<T, Nope>; fn main() {}", "E0100"),
            "cycle": ("type C<T> = own C<T>?; fn main() {}", "E0102"),
            "field per use": ("fn main() { let t: Twin<bool> = { a: 1, b: true }; }", "E0102"),
            "param leak": ("type V<T> = own W?; type W = T; fn take(w: W): i32 { return 0; } fn main(): i32 { return 0; }", "E0100"),
        }
        for name, (body, code) in cases.items():
            with self.subTest(case=name):
                self.reject(prelude + body, code)

    def test_generic_associated_types(self):
        # c5 slice 2 (D475): `T.Name` in a generic fn names associated type Name of a bound of T,
        # opaque in the body (`Self.Item` of a bound method is `T.Item`); a call / instance maps
        # it through the argument's impl (`u8` for Bytes, `i64` for Wide), also through a generic
        # body calling another generic fn and as a parameter type; O0 + O2.
        text = ("module tests::gassoc;\n"
                "interface Source { type Item; fn get(self: &Self): Self.Item; }\n"
                "struct Bytes impl Source { v: u8; }\n"
                "struct Wide impl Source { v: i64; }\n"
                "type Bytes.Item = u8; fn Bytes.get(self: &Bytes): u8 { return self.v; }\n"
                "type Wide.Item = i64; fn Wide.get(self: &Wide): i64 { return self.v; }\n"
                "fn pull<T: Source>(s: &T): T.Item { let x: T.Item = s.get(); return move x; }\n"
                "fn twice<T: Source>(s: &T): T.Item { return pull(s); }\n"
                "fn keep<T: Source>(s: &T, x: T.Item): T.Item { return move x; }\n"
                "fn main(): i32 {\n"
                " let b = Bytes { v: 7 }; let w = Wide { v: 30 };\n"
                " let x: u8 = pull(&b);\n"
                " let y = twice(&w);\n"
                " let z: u8 = keep(&b, 5);\n"
                " return (x as i32) + (y as i32) + (z as i32);\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=42, mode=mode)
        prelude = ("module tests::gassocbad; interface Source { type Item; fn get(self: &Self): Self.Item; }"
                   " struct Bytes impl Source { v: u8; } type Bytes.Item = u8; fn Bytes.get(self: &Bytes): u8 { return self.v; }"
                   " fn pull<T: Source>(s: &T): T.Item { return s.get(); }\n")
        cases = {
            "unknown name": ("fn f<T: Source>(x: T.Nope) {} fn main() {}", "E0100"),
            "no bound": ("fn f<T>(x: T.Item) {} fn main() {}", "E0100"),
            "opaque in body": ("fn f<T: Source>(s: &T): u8 { return s.get(); } fn main() {}", "E0102"),
            "mapped per instance": ("fn main() { let b = Bytes { v: 1 }; let q: i64 = pull(&b); }", "E0102"),
        }
        for name, (body, code) in cases.items():
            with self.subTest(case=name):
                self.reject(prelude + body, code)
        # c-fmt-generics2: a requirement's `<T>` leaves scope with its signature.
        self.reject(prelude + "interface Keep { fn keep<T>(x: T); } struct S { a: T.Item; } fn main() {}",
                    "E0003", status="unsupported")

    def test_generic_types_first_made_in_body(self):
        # c5 fix: self-referential instances (`own L<T>?`, a tree enum) first made inside a body,
        # after the traits fixpoint, build and run at O0 + O2 (their layout waits for the whole
        # group; the old path looked an unlaid-out instance up and died with E9000).
        text = ("module tests::gbody;\n"
                "struct L<T> { v: T; next: own L<T>?; }\n"
                "enum Tree<T> { leaf, node { v: T, left: own Tree<T>?, right: own Tree<T>? } }\n"
                "fn main(): i32 {\n"
                " let l = L<u8> { v: 3, next: new L<u8> { v: 4, next: null } };\n"
                " let t = Tree<u8>.node { v: 9, left: null, right: null };\n"
                " var n = 0;\n"
                " match (move t) { .leaf => { n = 1; } .node { v } => { n = v as i32; } }\n"
                " return (l.v as i32) + n;\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=12, mode=mode)

    def test_generic_types_body_made_refusals(self):
        # c5 fix: instances made in a body get the same diagnostics as the layouts pass: a by-value
        # cycle is E0102 (not an internal error), polymorphic recursion ends in E0002 (a doubling
        # argument at the instance name budget, a linear one at the type nesting limit) and does
        # not hang, and a later use of the failed instance stays silent (D201).
        prelude = "module tests::gbodybad;\nstruct Pair<A, B> { a: A; b: B; }\nstruct Holder<A> { a: A; }\n"
        self.reject(prelude + "struct S<T> { v: T; inner: S<T>; }\n"
                    "fn main(): i32 { let s: S<u8>? = null; let t: S<u8>? = null; return 0; }", "E0102")
        for name, field in (("doubling", "Pair<T, T>"), ("linear", "Holder<T>")):
            with self.subTest(growth=name):
                data = self.reject(prelude + "struct S<T> { v: T; next: own S<" + field + ">?; }\n"
                                   "fn main(): i32 { let s = S<u8> { v: 1, next: null }; return 0; }", "E0002")
                self.assertEqual([d["code"] for d in data["diagnostics"]].count("E9000"), 0, data)

    def test_generic_type_cache(self):
        # c5 (D471): an instance's layout comes from its template's module: editing the
        # template's field order in the provider rebuilds the user's CGU (interface text
        # carries the template), and the program sees the new layout.
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { let p = dep::Pair<u8, i32> { a: 1, b: 2 }; return dep::pick(&p); }",
            "dep.cx": "module dep; pub struct Pair<A, B> { pub a: A; pub b: B; }"
                      " pub fn pick(p: &Pair<u8, i32>): i32 { return p.a as i32; }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gen.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)
        dep.write_text(dep.read_text().replace("pub a: A; pub b: B;", "pub b: B; pub a: A;").replace("p.a as i32", "p.b"))
        counters = build()
        self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (2, 0))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 2)

    def test_generic_alias_cache(self):
        # c5 slice 2 (D474): `pub type Flip<A, B> = Pair<B, A>` -> `Flip<B, A>` resolves to the
        # same parametric `Pair<B, A>` but expands the other way: the interface text spells the
        # alias's params, so the user's CGU rebuilds and sees the swapped instance (RED without
        # `generic_names` in interface_text: main's CGU is reused and still exits 300).
        # `p.a * 100` is 300 with `a: i32` and overflows (panics) with `a: u8`.
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { let p: dep::Flip<u8, i32> = { a: 3, b: 2 }; return (p.a * 100) as i32; }",
            "dep.cx": "module dep; pub struct Pair<A, B> { pub a: A; pub b: B; } pub type Flip<A, B> = Pair<B, A>;"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gal.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)], capture_output=True).returncode, 300)
        dep.write_text(dep.read_text().replace("Flip<A, B>", "Flip<B, A>"))
        counters = build()
        self.assertEqual(counters["cgus_reused"], 0, counters)
        run = subprocess.run([str(executable)], capture_output=True, text=True)
        self.assertNotIn(run.returncode, (0, 300), run.stderr)
        self.assertIn("overflow", run.stderr)

    def test_generic_associated_type_cache(self):
        # c5 slice 2 (D475): main's instance `dep::pull<Bytes>` maps `T.Item` through dep's impl;
        # changing the impl's `type Item` rebuilds main's CGU and the program sees `u16`
        # (`x + 100` overflows a u8 200, fits a u16).
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { let b = dep::Bytes { v: 200 }; let x = dep::pull(&b); return (x + 100) as i32; }",
            "dep.cx": "module dep; pub interface Source { type Item; fn get(self: &Self): Self.Item; }"
                      " pub struct Bytes impl Source { pub v: u8; }"
                      " type Bytes.Item = u8; pub fn Bytes.get(self: &Bytes): Self.Item { return self.v; }"
                      " pub fn pull<T: Source>(s: &T): T.Item { return s.get(); }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gat.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        run = subprocess.run([str(executable)], capture_output=True, text=True)
        self.assertNotIn(run.returncode, (0, 300), run.stderr)
        self.assertIn("overflow", run.stderr)
        dep.write_text(dep.read_text().replace("type Bytes.Item = u8;", "type Bytes.Item = u16;").replace("return self.v;", "return self.v as u16;"))
        counters = build()
        self.assertEqual(counters["cgus_reused"], 0, counters)
        self.assertEqual(subprocess.run([str(executable)]).returncode, 300)

    def test_generic_type_methods(self):
        # c5 slice 3 (D476-D477): methods on a generic struct take its params (`Self` =
        # `Pair<A, B>`): receiver inference `p.m()`, args on the type `Pair<i32, u8>.make()`,
        # inference from args `Pair.make(..)`, the method's own params `p.pick<i64>()`,
        # method -> method in a template body, alias literal / variant paths; O0 + O2.
        text = ("module tests::gm;\n"
                "struct Pair<A, B> { a: A; b: B; }\n"
                "type Twin<T> = Pair<T, T>;\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "type OptA<T> = Opt<T>;\n"
                "fn Pair.first(self: &Pair<A, B>): &A { return &self.a; }\n"
                "fn Pair.second(self: &Self): &B { return &self.b; }\n"
                "fn Pair.make(a: A, b: B): Self { return Pair<A, B> { a: move a, b: move b }; }\n"
                "fn Pair.swap(self: Self): Pair<B, A> { return Pair<B, A> { a: move self.b, b: move self.a }; }\n"
                "fn Pair.pick<C>(self: &Self, c: C): C { return move c; }\n"
                "fn Pair.both(self: &Self): i32 { return self.first_n() + 1; }\n"
                "fn Pair.first_n(self: &Self): i32 { return 3; }\n"
                "fn get(o: Opt<u8>): i32 { match (o) { .some { v } => { return v as i32; } .none => { return 0; } } }\n"
                "fn main(): i32 {\n"
                " let p = Pair<u8, u64> { a: 3, b: 40 };\n"
                " let q = Pair<i32, u8>.make(5, 6);\n"
                " let r = Pair.make(true, 7);\n"
                " let t = Twin<u8> { a: 1, b: 2 };\n"
                " let o = OptA<u8>.some { v: 9 };\n"
                " let n = OptA<u8>.none;\n"
                " let w = q.swap();\n"
                " let k = p.pick(11);\n"
                " let k2 = p.pick<i64>(12);\n"
                " if (!r.a) { return 1; }\n"
                " return ((*p.first()) as i32) + ((*p.second()) as i32) + q.a + ((*q.second()) as i32) + r.b"
                " + (t.a as i32) + (t.b as i32) + get(o) + get(n) + (w.a as i32) + w.b + k + (k2 as i32) + p.both();\n}\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=111, mode=mode)
        prelude = ("module tests::gmbad; struct Pair<A, B> { a: A; b: B; } type Twin<T> = Pair<T, T>;\n"
                   "fn Pair.make(a: A, b: B): Self { return Pair<A, B> { a: move a, b: move b }; }\n"
                   "fn Pair.zero(): i32 { return 0; }\n")
        cases = {
            "type arity": ("fn main() { let q = Pair<u8>.make(1, 2); }", "takes 2 type arguments on its type", "E0102"),
            "uninferable": ("fn main() { let z = Pair.zero(); }", "cannot infer type parameter 'A'", "E0102"),
            "arg clash": ("fn main() { let q = Pair<u8, bool>.make(1, 2); }", "", "E0102"),
            "own args": ("fn main() { let q = Pair.make<u8>(1, 2); }", "takes 0 type arguments", "E0102"),
            "alias field": ("fn main() { let t = Twin<u8> { a: 1, b: true }; }", "", "E0102"),
            "duplicate param": ("fn Pair.dup<A>(self: &Self): i32 { return 0; } fn main() {}", "duplicate type parameter", "E0101"),
        }
        for label, (body, message, code) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + body, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # Across modules: `dep::Pair<..>.make()`, receiver inference on an imported instance.
        self.import_program({
            "main.cx": "module app; import dep; fn main(): i32 { let p = dep::Pair<i32, u8>.make(4, 5);"
                       " let q = dep::Pair.make(1, 2); return p.sum() + q.sum(); }",
            "dep.cx": "module dep; pub struct Pair<A, B> { pub a: A; pub b: B; }"
                      " pub fn Pair.make(a: A, b: B): Self { return Pair<A, B> { a: move a, b: move b }; }"
                      " pub fn Pair.sum(self: &Self): i32 { return 9; }"}, exit_code=18)

    def test_generic_enum_methods(self):
        # c5 slice 4 fix (slice 3 review): inherent methods on enums, generic (`fn Opt.get` on
        # `enum Opt<T>`: receiver inference, `Opt<i32>.wrap(..)`) and plain; O0 + O2. Old
        # code: E0111 "methods must be defined on a type in its defining module".
        text = ("module tests::gem;\n"
                "enum C { a, b }\n"
                "fn C.n(self: &C): i32 { return 4; }\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "fn Opt.get(self: Self, d: T): T { match (move self) { .some { v } => { return move v; } .none => { return move d; } } }\n"
                "fn Opt.is(self: &Opt<T>): bool { return true; }\n"
                "fn Opt.wrap(v: T): Self { return Opt<T>.some { v: move v }; }\n"
                "fn main(): i32 { let c = C.a; let o = Opt<i32>.some { v: 5 }; let n = Opt<i32>.none;"
                " if (!o.is()) { return 1; } let w = Opt<i32>.wrap(9); return c.n() + o.get(0) + n.get(7) + w.get(0); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=25, mode=mode)
        data = self.reject("module tests::gembad; enum Opt<T> { some { v: T }, none }\n"
                           "fn Opt.z(): i32 { return 0; } fn main() { let z = Opt<u8, u8>.z(); }", "E0102")
        self.assertTrue(any("takes 1 type argument on its type" in d["message"] for d in data["diagnostics"]), data)
        self.import_program({
            "main.cx": "module app; import dep; fn main(): i32 { let o = dep::Opt<i32>.wrap(4); return o.get(); }",
            "dep.cx": "module dep; pub enum Opt<T> { some { v: T }, none }"
                      " pub fn Opt.wrap(v: T): Self { return Opt<T>.some { v: move v }; }"
                      " pub fn Opt.get(self: &Self): i32 { return 6; }"}, exit_code=6)

    def test_generic_type_impls(self):
        # c5 slice 4 (D479, IS1 A4 form): `struct Holder<T> impl I` on a generic struct / enum (every instance):
        # direct calls, dispatch through a bounded generic fn, a bounded template param used in
        # the impl body, an instance as the arg of a bounded template; O0 + O2.
        text = ("module tests::gi;\n"
                "interface Score { fn score(self: &Self): i32; }\n"
                "struct Sq impl Score { side: i32; }\n"
                "fn Sq.score(self: &Sq): i32 { return self.side; }\n"
                "struct Holder<T> impl Score { item: T; n: i32; }\n"
                "fn Holder.score(self: &Self): i32 { return self.n + 1; }\n"
                "struct Deep<T: Score> impl Score { inner: T; }\n"
                "fn Deep.score(self: &Deep<T>): i32 { return self.inner.score() * 2; }\n"
                "enum Opt<T> impl Score { some { v: T }, none }\n"
                "fn Opt.score(self: &Opt<T>): i32 { return 10; }\n"
                "fn total<T: Score>(x: &T): i32 { return x.score(); }\n"
                "fn main(): i32 { let b = Holder<u8> { item: 1, n: 4 }; let o = Opt<bool>.none;"
                " let d = Deep<Holder<u8>> { inner: Holder<u8> { item: 2, n: 1 } }; let s = Deep<Sq> { inner: Sq { side: 3 } };"
                " return b.score() + total(&b) + o.score() + total(&o) + total(&d) + s.score(); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=40, mode=mode)
        prelude = ("module tests::gibad; interface Score { fn score(self: &Self): i32; }\n"
                   "struct Holder<T> { item: T; } struct Need<T: Score> { v: T; }\n")
        cases = {
            # is1-a7 D725 (was E0901 'generic instance'): one instance cannot conform alone.
            "instance target": ("Holder<u8> impl Score; fn main() {}", "covers every instance", "E0102"),
            "bare template type": ("fn f(b: &Holder): i32 { return 0; } fn main() {}", "needs type arguments", "E0102"),
            # c5 slice 4 review nit: only a written `Self` means `Holder<T>`; a bare `Holder` in a
            # conformance method is the bare template (old code silently read it as the instance).
            "bare target in method": ("struct H2<T> impl Score { item: T; } fn H2.score(self: &H2): i32 { return 1; } fn main() {}",
                                      "needs type arguments", "E0102"),
            "missing method": ("interface Two { fn a(self: &Self): i32; fn b(self: &Self): i32; }"
                               " struct H2<T> impl Two { item: T; } fn H2.a(self: &Self): i32 { return 1; } fn main() {}",
                               "missing method 'b'", "E0412"),
            "no impl": ("fn main() { let n = Need<Holder<u8>> { v: Holder<u8> { item: 1 } }; }", "does not implement Score", "E0414"),
        }
        for label, (body, message, code) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + body, code, *(("unsupported",) if code == "E0901" else ()))
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # A conformance method body edit rebuilds the dependent CGU (the method is generic, D116).
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn total<T: dep::Score>(x: &T): i32 { return x.score(); }"
                       " fn main(): i32 { let b = dep::Holder<i32> { v: 1 }; return total(&b); }",
            "dep.cx": "module dep; pub interface Score { fn score(self: &Self): i32; } pub struct Holder<T> impl Score { pub v: T; }"
                      " pub fn Holder.score(self: &Self): i32 { return 1; }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gti.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)
        dep.write_text(dep.read_text().replace("return 1;", "return 2;"))
        counters = build()
        self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (2, 0))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 2)

    def test_generic_type_destructors(self):
        # c5 slice 5: `drop fn Holder(self: &mut Self)` on a generic struct: drop glue per
        # instance (a local, a generic fn's moved param, a field of another instance); O0 + O2.
        body = ("struct Marker {} struct Holder<T> { item: T; n: i32; }\n"
                "drop fn Holder(self: &mut Self) { new Marker {}; }\n"
                "struct Wrap<B> { a: i32; b: Holder<B>; }\n"
                "fn keep<T>(b: Holder<T>): i32 { return b.n; }\n"
                "fn main(): i32 { let a = Holder<u8> { item: 1, n: 2 }; let b = Holder<bool> { item: true, n: 3 };"
                " let p = Wrap<u64> { a: 4, b: Holder<u64> { item: 5, n: 6 } }; return a.n + keep(move b) + p.b.n + 31; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.resources(body, frees=[1, 2, 3], mode=mode,
                               drops=["Holder<bool>", "Wrap<u64>", "Holder<u64>", "Holder<u8>"])
        prelude = "module tests::gdbad; struct Holder<T> { item: T; }\n"
        cases = {
            "instance receiver": ("drop fn Holder(self: &mut Holder<u8>) {} fn main() {}", "a destructor requires", "E0102"),
            "copy": ("drop fn Holder(self: &mut Self) {} fn f<T: Copy>(x: T) {} fn main() { let b = Holder<u8> { item: 1 }; f(move b); }",
                     "Copy", "E0102"),
        }
        for label, (text, message, code) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + text, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # Review fix: a partial move out of an instance would skip the template's destructor (E0206).
        moves = ("module tests::gdmove; struct Res { v: i32; } drop fn Res(self: &mut Res) {}\n"
                 "struct Holder<T> { item: T; n: i32; } drop fn Holder(self: &mut Self) {}\n")
        cases = {
            "concrete instance": "fn main() { let b = Holder<Res> { item: Res { v: 1 }, n: 2 }; let r = move b.item; }",
            "parametric instance": "fn f<T>(b: Holder<T>) { let r = move b.item; } fn main() {}",
        }
        for label, text in cases.items():
            with self.subTest(rule="partial move " + label):
                data = self.reject(moves + text, "E0206")
                self.assertTrue(any("custom destructor" in d["message"] for d in data["diagnostics"]), data)
        # A destructor body edit rebuilds the CGU whose drop glue calls its instance.
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { let b = dep::Holder<i32> { v: 1 }; return b.v; }",
            "dep.cx": "module dep; pub struct Holder<T> { pub v: T; } struct M {} drop fn Holder(self: &mut Self) { new M {}; }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gtd.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)
        dep.write_text(dep.read_text().replace("new M {};", "new M {}; new M {};"))
        counters = build()
        self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (2, 0))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)

    def test_enum_destructors(self):
        # c5 slice 7 (D486): `drop fn Res(..)` on an enum and `drop fn Opt(self: &mut Self)` on a
        # generic enum run before the payload drops (a local, a moved param, an instance field);
        # an owned variant match would skip it (E0206); instances are not Copy; O0 + O2.
        body = ("struct Marker {}\nenum Res { open { id: i32 }, closed }\n"
                "drop fn Res(self: &mut Res) { new Marker {}; }\n"
                "enum Opt<T> { some { v: T }, none }\ndrop fn Opt(self: &mut Self) { new Marker {}; }\n"
                "struct Outer { o: Opt<u16>; }\n"
                "fn take(o: Opt<i32>): i32 { return 1; }\n"
                "fn main(): i32 { let r = Res.open { id: 1 }; let c = Res.closed; let a = Opt<u8>.some { v: 2 };"
                " let b = Opt.some { v: 5 }; var k = take(move b); let w = Outer { o: Opt<u16>.none };\n"
                " match (&a) { .some { v } => { k = k + ((*v) as i32); } .none => {} } return k + 39; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.resources(body, frees=[1, 2, 3, 4, 5], mode=mode,
                               drops=["Opt<i32>", "Outer", "Opt<u16>", "Opt<u8>", "Res", "Res"])
        prelude = ("module tests::gedbad; enum Opt<T> { some { v: T }, none } drop fn Opt(self: &mut Self) {}\n"
                   "enum Res { open, closed } drop fn Res(self: &mut Res) {}\n")
        cases = {
            "owned match": ("fn main() { let o = Opt<u8>.some { v: 1 }; match (move o) { .some { v } => {} .none => {} } }",
                            "E0206", "cannot match 'Opt' by value"),
            "owned unit arm": ("fn main() { let r = Res.open; match (move r) { .open => {} _ => {} } }",
                               "E0206", "cannot match 'Res' by value"),
            "instance receiver": ("enum E<T> { a { v: T } } drop fn E(self: &mut E<u8>) {} fn main() {}",
                                  "E0102", "a destructor requires"),
            "copy": ("fn f<T: Copy>(x: T) {} fn main() { let r = Res.open; f(move r); }", "E0102", "Copy"),
        }
        for label, (text, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + text, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # A wildcard-only owned match drops the whole value (destructor included).
        self.resources("struct Marker {} enum Res { open, closed } drop fn Res(self: &mut Res) { new Marker {}; }\n"
                       "fn main(): i32 { let r = Res.open; match (move r) { _ => {} } return 42; }\n",
                       frees=[1], drops=["Res"])

    def test_generic_type_destructors_in_generic_bodies(self):
        # c5 fix: a destructor-bearing instance first made while instantiating a generic fn
        # (no concrete literal anywhere else) still gets its destructor instance: direct, two
        # generic calls deep, as a field of another generic struct, as an enum payload; O0 + O2.
        prelude = ("struct Marker {} struct Holder<T> { item: T; n: i32; }\n"
                   "drop fn Holder(self: &mut Self) { new Marker {}; }\n")
        cases = {
            "direct": ("fn wrap<T>(x: T): i32 { let b = Holder<T> { item: move x, n: 1 }; return b.n; }\n"
                       "fn main(): i32 { let a: u8 = 5; return wrap(a) + 41; }\n", 42, ["Holder<u8>"]),
            "nested": ("fn wrap2<T>(x: T): i32 { let b = Holder<T> { item: move x, n: 2 }; return b.n; }\n"
                       "fn wrap<T>(x: T): i32 { return wrap2(move x) + 1; }\n"
                       "fn main(): i32 { let a: u16 = 5; return wrap(a) + 39; }\n", 42, ["Holder<u16>"]),
            "field": ("struct Outer<T> { b: Holder<T>; k: i32; }\n"
                      "fn wrap<T>(x: T): i32 { let o = Outer<T> { b: Holder<T> { item: move x, n: 3 }, k: 4 };"
                      " return o.b.n + o.k; }\n"
                      "fn main(): i32 { let a: u32 = 5; return wrap(a) + 35; }\n", 42,
                      ["Outer<u32>", "Holder<u32>"]),
            "enum payload": ("enum Opt<T> { some { v: Holder<T> }, none }\n"
                             "fn wrap<T>(x: T): i32 { let o = Opt<T>.some { v: Holder<T> { item: move x, n: 5 } };"
                             " match (move o) { .some { v } => { return v.n; } .none => { return 0; } } }\n"
                             "fn main(): i32 { let a: i64 = 5; return wrap(a) + 37; }\n", 42,
                             ["Holder<i64>"]),
        }
        for label, (text, code, drops) in cases.items():
            for mode in ("debug", "release"):
                with self.subTest(case=label, mode=mode):
                    _, _, run = self.resources(prelude + text, exit_code=code, mode=mode, drops=drops)
                    allocs = [e for e in run.stderr.splitlines() if e.startswith("crux.alloc")]
                    self.assertEqual(len(allocs), 1, run.stderr)  # the one destructor ran once

    def test_generic_literal_call_argument(self):
        # c5 slice 6 fix: a generic struct literal with args as a generic call's argument
        # (`g(Holder<u8> { .. })`) hinted its bare template -> E0102 "needs type arguments".
        text = ("module tests::glarg;\n"
                "struct Holder<T> { item: T; } enum Opt<T> { some { v: T }, none }\n"
                "drop fn Holder(self: &mut Self) {}\n"
                "fn f<T>(b: Holder<T>): i32 { return 3; } fn g<T>(x: T): i32 { return 4; }\n"
                "fn main(): i32 { return f(Holder<u8> { item: 1 }) + g(Holder<u16> { item: 2 })"
                " + g(Holder<Holder<u8>> { item: Holder<u8> { item: 1 } }) + g(Opt<u8>.some { v: 3 }) + 27; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=42, mode=mode)

    def test_generic_self_in_bodies(self):
        # c5 slice 6 (D482, D483): `Self` in a generic struct / enum method's body is the
        # parametric instance (annotations, literals, static calls, variant paths); a generic
        # alias names its target's instance on a static call (`Twin<u8>.make()`); O0 + O2.
        text = ("module tests::gself;\n"
                "struct Pair<A, B> { a: A; b: B; n: i32; }\ntype Twin<T> = Pair<T, T>;\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "fn Pair.make(a: A, b: B): Self { let p: Self = Self { a: move a, b: move b, n: 1 }; return move p; }\n"
                "fn Pair.twice(a: A, b: B): i32 { let p = Self.make(move a, move b); return p.n * 2; }\n"
                "fn Opt.wrap(v: T): Self { return Self.some { v: move v }; }\n"
                "fn Opt.empty(): Self { let e: Self = Self.none; return move e; }\n"
                "fn main(): i32 { let p = Pair<u8, u16>.make(1, 2); let t = Twin<u8>.make(3, 4);"
                " let o = Opt<u8>.wrap(5); let z = Opt<u8>.empty(); var k = 0;\n"
                " match (o) { .some { v } => { k = v as i32; } .none => {} }\n"
                " match (z) { .some { v } => { k = 100; } .none => {} }\n"
                " return (p.a as i32) + (t.b as i32) + Pair<u8, bool>.twice(1, true) + k + Twin<i32>.twice(1, 2); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=14, mode=mode)
        cases = {
            "alias arity": ("struct Pair<A, B> { a: A; b: B; } type Twin<T> = Pair<T, T>;\n"
                            "fn Pair.make(a: A, b: B): Self { return Self { a: move a, b: move b }; }\n"
                            "fn main() { let t = Twin<u8, u8>.make(3, 4); }", "E0102", "takes 1 type argument"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject("module tests::gselfbad;\n" + body, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)
        # IS1 A2 (plan): `Self` in a non-generic `fn T.m` names T (was E0100 unknown 'Self').
        self.accept("module tests::gselfbad;\nstruct P { a: i32; } fn P.make(): P { let p: Self = P { a: 1 }; return p; }\n"
                    "fn main() {}")

    def test_generic_self_in_impl_bodies(self):
        # c5 slice 7: `Self` in an impl method body on a generic type is the parametric
        # instance like in an inherent method (old: the parser's bare target -> E0102
        # "cannot infer type parameter 'T' of 'Holder.count'"); O0 + O2.
        text = ("module tests::gimplself;\n"
                "interface Get { fn get(self: &Self): i32; }\n"
                "struct Holder<T: Copy> impl Get { item: T; n: i32; }\n"
                "fn Holder.get(self: &Self): i32 {"
                " let y = Self.count(); let w: Self = Self { item: self.item, n: 4 };"
                " let z = Self.make(self.item, 2); return y + w.n + z.n; }\n"
                "fn Holder.count(): i32 { return 7; }\n"
                "fn Holder.make(item: T, n: i32): Self { return Self { item: item, n: n }; }\n"
                "fn main(): i32 { let h = Holder<u8> { item: 1, n: 3 }; return h.get(); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=13, mode=mode)

    def test_generic_type_const_params(self):
        # c5 slice 7 (D484): `const N: usize` on a generic struct / enum: `T[N]` fields, nested
        # `Buf<T, N>` in another template, per-instance layout (size_of / offset_of), distinct
        # instances per value; kind / range / type mismatches E0102; O0 + O2.
        text = ("module tests::gconst; import std::memory;\n"
                "struct Buf<T, const N: usize> { items: T[N]; used: usize; }\n"
                "struct Wrap<T, const N: usize> { inner: Buf<T, N>; tag: u8; }\n"
                "enum Opt<const N: usize> { some { v: u8[N] }, none }\n"
                "fn main(): i32 { let a = Buf<u8, 4> { items: [1, 2, 3, 4], used: 4 };"
                " let b = Buf<u8, 5> { items: [0; 5], used: 0 };"
                " let w = Wrap<u16, 3> { inner: Buf<u16, 3> { items: [7, 8, 9], used: 3 }, tag: 1 };"
                " let o = Opt<2>.some { v: [5, 6] }; var k: i32 = 0;\n"
                " match (o) { .some { v } => { k = v[1] as i32; } .none => {} }\n"
                " let s4 = memory::size_of<Buf<u8, 4>>() as i32; let s9 = memory::size_of<Buf<u8, 9>>() as i32;"
                " let off = memory::offset_of<Buf<u32, 3>>(.used) as i32;\n"
                " return (a.items[3] as i32) + (b.items[4] as i32) + (w.inner.items[2] as i32) + k + s4 + s9 + off; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=75, mode=mode)
        prelude = "module tests::gcbad; struct Buf<T, const N: usize> { items: T[N]; }\n"
        cases = {
            "type for const": ("fn main() { let b: Buf<u8, u8>? = null; }", "E0102", "takes an integer constant, not a type"),
            "const for type": ("fn main() { let b: Buf<4, 4>? = null; }", "E0102", "takes a type, not a constant"),
            "non-integer type": ("struct S<const N: bool> { a: u8; } fn main() {}", "E0102", "needs an integer type"),
            "negative": ("fn main() { let b: Buf<u8, -1>? = null; }", "E0102", "-1 is out of range for 'N: usize'"),
            "u8 range": ("struct S<const N: u8> { a: u8[N]; } fn main() { let s: S<300>? = null; }", "E0102", "300 is out of range"),
            "enclosing type": ("struct S<const N: u8> { b: Buf<u8, N>; } fn main() {}", "E0102", "has type usize, got 'N' of type u8"),
            "distinct": ("fn main() { let a = Buf<u8, 4> { items: [1, 2, 3, 4] }; let c: Buf<u8, 5> = a; }", "E0102",
                         "expected tests::gcbad::Buf<u8, 5>, found tests::gcbad::Buf<u8, 4>"),
            "alias": ("type A<const N: usize> = Buf<u8, N>; fn main() {}", "E0901", "generic aliases"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + body, code, "unsupported" if code == "E0901" else "error")
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)

    def test_generic_const_param_length_arithmetic(self):
        # c5 slice 7 review: arithmetic over a template's own const param (`u8[N - 2]`) is
        # folded per instance, not on the template's placeholder (was a false E0501).
        text = ("module tests::gcarith; import std::memory;\n"
                "struct T2<const N: usize> { a: u8[N - 2]; b: u8[N * 2 + 1]; }\n"
                "fn main(): i32 { return memory::size_of<T2<5>>() as i32; }\n")
        self.native(text, exit_code=14)
        data = self.reject(text.replace("T2<5>", "T2<1>"), "E0501")
        self.assertTrue(any("negative result" in d["message"] for d in data["diagnostics"]), data)

    def test_generic_literal_field_inference(self):
        # c5 slice 7 (D485): a bare generic literal / variant payload with no expected instance
        # infers the template's args from its field values (typed values first, then `2` ->
        # i32); nested literals, call args; uninferable / conflict / borrow errors; O0 + O2.
        text = ("module tests::ginfer;\n"
                "struct Pair<A, B> { a: A; b: B; }\nstruct Holder<T> { item: T; n: i32; }\n"
                "enum Opt<T> { some { v: T }, none }\n"
                "fn first(p: Pair<u8, i32>): i32 { return p.a as i32; }\n"
                "fn main(): i32 { let p = Pair { a: 1 as u8, b: 2 }; let x: u16 = 7;"
                " let q = Pair { b: x, a: true }; let h = Holder { item: Pair { a: 3 as u8, b: 4 as u64 }, n: 5 };"
                " let k: Pair<u8, i32> = p; var s = first(Pair { a: 6 as u8, b: 1 });"
                " if (q.a) { s = s + (q.b as i32); }\n"
                " let o = Opt.some { v: 3 as u8 }; let w = Opt.some { v: Pair { a: 4 as u16, b: true } };\n"
                " match (o) { .some { v } => { s = s + (v as i32); } .none => {} }\n"
                " match (w) { .some { v } => { s = s + (v.a as i32); } .none => {} }\n"
                " return (k.a as i32) + k.b + (h.item.b as i32) + h.n + s; }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=32, mode=mode)
        prelude = ("module tests::gibad; struct Pair<A, B> { a: A; b: B; } struct Same<T> { a: T; b: T; }\n"
                   "struct Holder<T> { item: T; n: i32; } enum Opt<T> { some { v: T }, none }\n")
        cases = {
            "uninferable": ("fn main() { let p = Pair { a: 1 as u8 }; }", "E0102", "cannot infer type parameter 'B' of 'Pair'"),
            "conflict": ("fn main() { let p = Same { a: 1 as u8, b: true }; }", "E0102", "expected u8, found bool"),
            "borrow": ("fn main() { let x = 1; let h = Holder { item: &x, n: 1 }; }", "E0204", "cannot be borrowed"),
            "bare unit variant": ("fn main() { let o = Opt.none; }", "E0102", "needs type arguments here"),
        }
        for label, (body, code, message) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + body, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)

    def test_generic_instance_depth_limit(self):
        # c5 slice 6 (D481): self-growing instantiation through struct args (a generic fn
        # calling itself with `Holder<T>`, a destructor making `Holder<Tag<T>>`) stops at the
        # instance nesting limit with E0002 fast, not at the name budget (old: 4 s / 20 s).
        prelude = "module tests::gdepth; struct Tag<T> { item: i32; } struct Holder<T> { item: T; }\n"
        cases = {
            "generic fn": "fn f<T>(x: T): i32 { let b = Holder<T> { item: move x }; return f(move b); }\n"
                          "fn main(): i32 { let a: u8 = 1; return f(a); }\n",
            "destructor": "drop fn Holder(self: &mut Self) { let t = Holder<Tag<T>> { item: Tag<T> { item: 1 } }; }\n"
                          "fn main() { let b = Holder<u8> { item: 1 }; }\n",
        }
        for label, text in cases.items():
            with self.subTest(case=label):
                source = self.fixture(prelude + text)
                result = self.invoke("build", source, "-o", source.parent / "gd.exe", "--format", "json")
                self.assertLess(self.last_cpu, 2.0)
                data = self.envelope(result)
                self.assertIn("E0002", [d["code"] for d in data["diagnostics"]], data)
                self.assertTrue(any("nests more than 256 levels" in d["message"]
                                    for d in data["diagnostics"]), data)

    def test_generic_type_bounds(self):
        # c5 slice 3 (D478): bounds on a generic struct's params: a method calls the bound's
        # method, a generic fn over `&Keeper<T>` dispatches through it, instances check their
        # args (E0414 interface / E0102 Copy, also one written before the impl, and a param
        # arg without the bound); O0 + O2.
        text = ("module tests::gb;\n"
                "interface Score { fn score(self: &Self): i32; }\n"
                "struct Sq impl Score { side: i32; }\n"
                "struct Holder { h: Keeper<Sq>; }\n"
                "fn Sq.score(self: &Sq): i32 { return self.side * 2; }\n"
                "struct Keeper<T: Score> { item: T; n: i32; }\n"
                "fn Keeper.total(self: &Self): i32 { return self.item.score() + self.n; }\n"
                "struct Cp<T: Copy> { v: T; }\n"
                "fn Cp.twice(self: &Self): T { let a = self.v; return a; }\n"
                "fn sum<T: Score>(b: &Keeper<T>): i32 { return b.total(); }\n"
                "fn main(): i32 { let b = Keeper<Sq> { item: Sq { side: 4 }, n: 1 }; let c = Cp<i32> { v: 5 };"
                " let h = Holder { h: Keeper<Sq> { item: Sq { side: 1 }, n: 0 } };"
                " return b.total() + sum(&b) + c.twice() + h.h.total(); }\n")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, exit_code=25, mode=mode)
        prelude = ("module tests::gbbad; interface Score { fn score(self: &Self): i32; } struct Item { v: i32; }\n"
                   "struct Keeper<T: Score> { item: T; } struct Cp<T: Copy> { v: T; }\n")
        cases = {
            "interface": ("fn main() { let b = Keeper<i32> { item: 3 }; }", "does not implement Score", "E0414"),
            "copy before impls": ("struct W { c: Cp<own Item>; } fn main() {}", "does not implement Copy", "E0102"),
            "param without bound": ("fn bad<T>(b: &Keeper<T>): i32 { return 0; } fn main() {}", "type T does not implement Score", "E0414"),
            "unknown bound": ("struct S<T: Nope> { a: T; } fn main() {}", "unknown interface", "E0102"),
        }
        for label, (body, message, code) in cases.items():
            with self.subTest(rule=label):
                data = self.reject(prelude + body, code)
                self.assertTrue(any(message in d["message"] for d in data["diagnostics"]), data)

    def test_generic_type_method_cache(self):
        # c5 slice 3 (D476): main's instance of `dep::Pair.get` clones the template method's
        # body; editing only that body (interface unchanged) rebuilds main's CGU too.
        source = self.module_fixture({
            "main.cx": "module app; import dep; fn main(): i32 { let p = dep::Pair<i32, u8> { a: 1, b: 2 }; return p.get(); }",
            "dep.cx": "module dep; pub struct Pair<A, B> { pub a: A; pub b: B; }"
                      " pub fn Pair.get(self: &Self): i32 { return 1; }"})
        dep = source.parent / "dep.cx"; executable = source.parent / "gtm.exe"; timing = source.parent / "t.json"
        def build():
            result = self.invoke("build", source, "-o", executable, "--timings", timing, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(timing.read_text())["counters"]
        build()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 1)
        dep.write_text(dep.read_text().replace("return 1;", "return 2;"))
        counters = build()
        self.assertEqual((counters["cgus_built"], counters["cgus_reused"]), (2, 0))
        self.assertEqual(subprocess.run([str(executable)]).returncode, 2)

    def test_generic_expression_rule(self):
        # Spec section 11 (D560): after a name, `<` starts type arguments when the list parses and
        # its `>` is followed by `(`, `.`, `::` or `{`; otherwise `<` is less-than. One case per
        # ambiguous form: generic forms reach the checker's E0901, comparisons type-check.
        prelude = "module tests::rule; struct Pair { a: u8; } fn f(x: bool, y: bool) {} fn g(x: bool) {}"
        generic = {
            "call": "let n = size_of<i32>();",
            "member": "let n = Pair<u8>.make();",
            "initializer": "let n = Pair<u8> { a: 1 };",
            "nested >>": "let n = make<Pair<Pair<u8>>>();",
            "const arg": "let n = make<3, -4>();",
            # By the rule `a<b, c>(a)` is one generic call, so `g` gets one argument.
            "two args read as one list": "let a = 1; let b = 2; let c = 3; g(a < b, c > (a));",
        }
        for form, body in generic.items():
            with self.subTest(form=form):
                self.reject(prelude + " fn main() { " + body + " }", "E0901", "unsupported")
        less = {
            "plain": "let a = 1; let b = 2; let c = a < b;",
            "two comparisons": "let a = 1; let b = 2; let c = 3; f(a < b, c > a);",
            "condition": "var i = 0; let n = 3; while (i < n) { i += 1; } if (i < n) { return; }",
            "shift closes no list": "let a = 1; let b = 2; let c = 3; g(a < b >> (c));",
            "logical between": "let a = 1; let b = 2; g(a < b && b > (a));",
            "call inside": "let a = 1; g(a < h(a) > (a));",
        }
        for form, body in less.items():
            with self.subTest(form=form):
                text = prelude + " fn h(x: i32): i32 { return x; } fn main() { " + body + " }"
                if form == "call inside":
                    # `h(a)` is no type argument: `a < h(a) > a` stays a (refused) comparison chain.
                    self.reject(text, "E0004")
                else:
                    self.accept(text)
        # `>=` never closes a list: `a < b >= (a)` is a comparison chain, not a generic call.
        self.reject(prelude + " fn main() { let a = 1; let b = 2; let c = a < b >= (a); }", "E0004")

    def test_generic_rule_scan_linear(self):
        # c1 review: the D560 scan from each `<` ran to the first token no type argument holds,
        # so `[a < b, a < b, ...]` (and comparison chains) cost one O(n) scan per `<`. One scan
        # now decides every `<` it passes. CRUX_INTERNAL_TYPE_SCAN=1 prints the tokens visited.
        env = dict(os.environ, CRUX_INTERNAL_TYPE_SCAN="1")
        forms = {
            "list": lambda n: "let c = [" + ", ".join(["a < b"] * n) + "];",
            "chain": lambda n: "let c = a" + " < b" * n + ";",
            "nested": lambda n: "let c = [" + ", ".join(["a < f(b)"] * n) + "];",
        }
        for form, make in forms.items():
            def visited(n):
                source = self.fixture("module scan; fn f(x: i32): i32 { return x; } fn main() { "
                                      "let a = 1; let b = 2; " + make(n) + " }", f"scan_{form}_{n}")
                result = self.invoke("check", source, "--format", "json", env=env)
                lines = [l for l in result.stderr.splitlines() if l.startswith("type-scan ")]
                self.assertEqual(len(lines), 1, result.stderr[-2000:])
                return int(lines[0].split()[1])
            with self.subTest(form=form):
                small, large = visited(2000), visited(8000)
                self.assertGreater(small, 0)
                self.assertLessEqual(large / small, 4.4)

    def test_interface_is1_statement_head_scan_linear(self):
        # IS1 phase-end security review: recover() asks conformance_statement_start at every
        # skipped token, and each ask rescanned its `<` group / `a::b` path -> quadratic on
        # `a<a<..` (4 KB took 0.44 s, 1 MB hours). Groups + paths are memoized now; the
        # `statement-scan` line counts the tokens those scans visit (old: ratio ~16).
        env = dict(os.environ, CRUX_INTERNAL_TYPE_SCAN="1")
        forms = {
            "angles": lambda n: "a<" * n,
            "paths": lambda n: "a::" * n + "a",
            "brackets": lambda n: "; a<[" * n,
            "mixed": lambda n: "a<(b, [c; a<d>>], " * n,
        }
        for form, make in forms.items():
            def visited(n):
                source = self.fixture("module scan;\nfn main() {}\n@@ " + make(n) + "\n", f"stmt_scan_{form}_{n}")
                result = self.invoke("check", source, "--format", "json", env=env)
                self.assertNotEqual(result.returncode, 0)
                lines = [l for l in result.stderr.splitlines() if l.startswith("statement-scan ")]
                self.assertEqual(len(lines), 1, result.stderr[-2000:])
                return int(lines[0].split()[1])
            with self.subTest(form=form):
                small, large = visited(2000), visited(8000)
                self.assertGreater(small, 0)
                self.assertLessEqual(large / small, 4.4)
        # Memoized heads still resync recovery at a later statement (a second error reports).
        data = self.reject("module scan;\ninterface I { fn m(self: &Self): i32; }\nstruct S<T> { v: T; }\n"
                           "@@ a<[b; 2]> x\nS<u8[4]> impl I;\n@@\nfn main() {}\n", "E0003")
        self.assertEqual([d["primary_span"]["start_line"] for d in data["diagnostics"]][:2], [4, 6], data)

    def test_raw_pointer_types(self):
        # H2.1a (raw-memory.md Types): `T*` / `const T*` / `T*?` parse, resolve, copy, compare as
        # addresses (icmp on ptr, unsigned order) and lower to `ptr` with no attributes (D582).
        # Old compilers refused every `T*` with E0901.
        program = ("module main; struct Node{next:Node*?; data:(const u8*)?; raw:void*?;}"
                   "fn same(a:i32*,b:i32*):bool{let c=a;return a==c&&!(a!=b)||a<b||a>=b;}"
                   "fn deep(p:const u8**,r:u8*[4]*,s:u8[4]*,t:&i32*):i32{let q=p;return 0;}"
                   "fn main():i32{let n=Node{next:null,data:null,raw:null};var m=n;m.next=null;"
                   "let x:u64=3;let y=x as u64*2;"
                   "if(n.next==null&&m.data==null&&n.raw==null&&y==6){return 42;}return 1;}")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        source = self.fixture(program)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        body = function_body(slot_ir(records[0].parent), "crux_fn_main$same")
        self.assertIn("(ptr %arg0, ptr %arg1)", body)
        for compare in ("icmp eq ptr", "icmp ne ptr", "icmp ult ptr", "icmp uge ptr"):
            self.assertIn(compare, body)
        # Type round trip: every spelling comes back unchanged in diagnostics.
        for spelling in ["u8*", "const u8*", "const u8**", "(const u8*)?", "u8*?", "u8*[4]*",
                         "u8[4]*", "&i32*", "(&i32)*", "void*?", "const (u8*)*"]:
            with self.subTest(spelling=spelling):
                data = self.reject("module main; fn f(p:" + spelling + "){let x:i32=p;} fn main(){}",
                                   "E0102")
                self.assertIn("found " + spelling, data["diagnostics"][0]["message"])
        # Spec 15 Raw memory rule 10: no pointer operators.
        for body in ["return p+1;", "return 1+p;", "let d=p-p;return p;", "var q=p;q+=1;return q;",
                     "let v=p[0];return p;"]:
            with self.subTest(body=body):
                data = self.reject("module main; fn f(p:i32*):i32*{" + body + "} fn main(){}", "E0830")
                self.assertIn("use `p.add(n)`", data["diagnostics"][0]["message"])
        for bad in ["fn f(p:const u8*?){}", "fn f(p:const u8){}"]:
            with self.subTest(bad=bad):
                self.reject("module main; " + bad + " fn main(){}", "E0003")
        # H2.1a review carries: `*=` right after a type splits into the suffix + `=`; a failed
        # cast type restores the cast flag (one diagnostic, later `u8*` still a pointer); a
        # parenthesized cast type takes `*`, so the checker refusal fires, not a parse error.
        self.native("module main; fn f(p:i32*):i32*{let q:i32*=p;return q;}"
                    "fn g(p:const i32*):const i32*{var q:const i32*=p;return q;}"
                    "fn main():i32{return 0;}", 0)
        data = self.reject("module main; fn f(x:u64){let y=x as ;} fn g(p:u8*){} fn main(){}",
                           "E0003")
        self.assertEqual(len(data["diagnostics"]), 1, data["diagnostics"])
        data = self.reject("module main; fn f(x:u64){let y=x as (u8*);} fn main(){}", "E0102")
        self.assertEqual(len(data["diagnostics"]), 1, data["diagnostics"])
        self.assertIn("'as' requires numeric types", data["diagnostics"][0]["message"])

    def test_raw_pointer_address(self):
        # H2.1b (raw-memory.md Borrow interplay, D579, D595): `&raw place` -> `const T*`,
        # `&raw mut place` -> `T*`; no loan (accepted under a live `&mut`), move state checked,
        # `T*` widens to `const T*`, pointer compare runs at O0 + O2 (H2.1a debt). Old compilers
        # had no `&raw` (parse error E0003).
        program = ("module main; struct Big{a:i64;b:i64;c:i64;d:i64;e:i64;}"
                   "fn keep(b:Big):const i64*{return &raw b.c;}"
                   "fn plain(b:Big):i64{return b.a;}"
                   "fn same(a:const i32*,b:const i32*):bool{return a==b;}"
                   "fn through(r:&i32):const i32*{return &raw *r;}"
                   "fn main():i32{var x:i32=5;var y:i32=6;let r=&mut x;let p=&raw mut x;"
                   "let q:const i32*=&raw x;*r=7;let w:const i32*=p;"
                   "let arr:i32[3]=[1,2,3];let e0=&raw arr[0];let e1=&raw arr[1];"
                   "if(!same(q,w)||same(q,&raw y)||!same(through(&y),&raw y)){return 1;}"
                   "if(!(e0<e1)||e1==e0||e1<=e0){return 2;}"
                   "let big=Big{a:1,b:2,c:3,d:4,e:5};let k=keep(big);if(plain(big)!=1){return 3;}"
                   "let raw=3;let z=&raw;return 39+*z;}")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        # Catalogue A23: `&raw` of an immutable Indirect parameter drops `captures(none)` (the
        # address may escape), keeps `readonly`; an untouched one keeps both.
        source = self.fixture(program)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = slot_ir(records[0].parent)
        keep = re.search(r"define [^\n]*@crux_fn_main\$keep\(([^\n]*)", ir)
        plain = re.search(r"define [^\n]*@crux_fn_main\$plain\(([^\n]*)", ir)
        self.assertTrue(keep and plain, ir[:2000])
        self.assertIn("readonly", keep.group(1))
        self.assertNotIn("captures(none)", keep.group(1))
        self.assertIn("readonly captures(none)", plain.group(1))
        partial = "module main; " + self.PARTIAL
        for body, code in [
            # E0836: the operand is not a place.
            ("fn main(){let p=&raw 5;}", "E0836"),
            ("fn f():i32{return 1;} fn main(){let p=&raw f();}", "E0836"),
            # `&raw mut` needs a mutable place.
            ("fn main(){let x=1;let p=&raw mut x;}", "E0104"),
            ("fn f(r:&i32){let p=&raw mut *r;} fn main(){}", "E0104"),
            # `const T*` never narrows to `T*`; widening is one level only.
            ("fn f(p:const i32*):i32*{return p;} fn main(){}", "E0102"),
            ("fn f(p:i32**):const i32**{return p;} fn main(){}", "E0102"),
        ]:
            with self.subTest(body=body):
                self.reject("module main; " + body, code)
        # D579: moved / partly moved places are refused like any use.
        for body, code in [
            ("fn main(){let i=new Item{value:1};take(move i);let r=&raw i;}", "E0201"),
            ("fn main(){let p=pair(1,2);take(move p.a);let r=&raw p.a;}", "E0201"),
            ("fn main(){let p=pair(1,2);take(move p.a);let r=&raw p;}", "E0206"),
        ]:
            with self.subTest(body=body):
                self.reject(partial + body, code)
        # H2.1b review carries (D595): a keyword that cannot start an operand leaves `raw` a
        # name (`&raw else` = borrow of `raw`, then the statement error); operand keywords still
        # start one (`&raw true` = E0836). `&raw` of a constant works in a body; in a global
        # initializer it is refused (no pointer constants), not a crash.
        data = self.reject("module main; fn f(raw:i32){let r=&raw else;} fn main(){}", "E0003")
        self.assertIn("';'", data["diagnostics"][0]["message"])
        self.reject("module main; fn main(){let p=&raw true;}", "E0836")
        self.native("module main; const G:i32=4;"
                    "fn main():i32{let p=&raw G;if(p==&raw G){return 42;}return 1;}", 42)
        self.reject("module main; const G:i32=4; const P:const i32*=&raw G; fn main(){}", "E0901",
                    "unsupported")

    def test_raw_pointer_deref(self):
        # H2.1c (raw-memory.md Unsafe operations rows 1-2, catalogue A6 / A12): `*p` on `T*` /
        # `const T*` is a place only inside `unsafe { }`; `&raw *p` stays safe; unsafe methods
        # in interfaces / impls. Old compilers refused `*p` on a pointer with E0102.
        program = ("module main; interface I{unsafe fn get(self:&Self):i32;} struct S impl I{v:i32;}"
                   "unsafe fn S.get(self:&S):i32{return self.v;}"
                   "struct P{a:i32;b:i32;}"
                   "fn generic<T:I>(t:&T):i32{unsafe{return t.get();}}"
                   "fn bump(p:i32*){unsafe{*p=*p+1;}}"
                   "fn read(p:const i32*):i32{unsafe{return *p;}}"
                   "fn main():i32{"
                   # A6: write through `&raw mut x` while `&mut x` is live, then use the loan.
                   "var x:i32=5;let r=&mut x;let p=&raw mut x;unsafe{*p=9;}if(*r!=9){return 1;}"
                   # A12: address-taken var written via the pointer, read directly.
                   "var y:i32=1;let q=&raw mut y;unsafe{*q=7;}if(y!=7){return 2;}"
                   "bump(q);if(y!=8){return 3;}"
                   "var pr=P{a:1,b:2};let pp=&raw mut pr;let pb=&raw *pp;unsafe{(*pp).a=30;}"
                   "let arr:i32[3]=[1,2,3];let pa=&raw arr;let e=read(&raw arr[2]);let s=S{v:3};"
                   "unsafe{if(pr.a!=30||(*pa)[1]!=2||(*pb).b!=2||e!=3||s.get()!=3||"
                   "generic(&s)!=3){return 4;}}return 42;}")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        # Lowering: a plain load / store through the pointer, no extra attributes or metadata.
        source = self.fixture(program)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        body = function_body(slot_ir(records[0].parent), "crux_fn_main$bump")
        accesses = [line.strip() for line in body.splitlines()
                    if re.search(r"(load|store) i32", line)]
        self.assertEqual(len(accesses), 2, body)
        for line in accesses:
            self.assertRegex(line, r"^(%v\d+ = load i32, ptr %v\d+|store i32 %v\d+, ptr %v\d+)$")
        for body, code in [
            # Row 2: read, write, field / index projection, an index operand under `&raw`.
            ("fn f(p:i32*):i32{return *p;}", "E0830"),
            ("fn f(p:i32*){*p=1;}", "E0830"),
            ("struct P{a:i32;} fn f(p:P*):i32{return (*p).a;}", "E0830"),
            ("fn f(p:i32[2]*):i32{return (*p)[0];}", "E0830"),
            ("fn f(p:u64*):const i32*{let a:i32[2]=[1,2];return &raw a[*p];}", "E0830"),
            # An unsafe fn body is not an unsafe block (D556); a closed block ends the scope.
            ("unsafe fn f(p:i32*):i32{return *p;}", "E0830"),
            ("fn f(p:i32*):i32{unsafe{} return *p;}", "E0830"),
            # Row 1: unsafe methods, direct and through a bound.
            ("interface I{unsafe fn get(self:&Self):i32;} struct S impl I{v:i32;}"
             "unsafe fn S.get(self:&S):i32{return 1;}"
             "fn g():i32{let s=S{v:1};return s.get();}", "E0830"),
            ("interface I{unsafe fn get(self:&Self):i32;} fn g<T:I>(t:&T):i32{return t.get();}",
             "E0830"),
            # Unsafety is part of the requirement's signature, both ways.
            ("interface I{unsafe fn get(self:&Self):i32;} struct S impl I{v:i32;}"
             "fn S.get(self:&S):i32{return 1;}", "E0413"),
            ("interface I{fn get(self:&Self):i32;} struct S impl I{v:i32;}"
             "unsafe fn S.get(self:&S):i32{return 1;}", "E0413"),
        ]:
            with self.subTest(body=body):
                self.reject("module main; " + body + " fn main(){}", code)
        data = self.reject("module main; fn f(p:const i32*){unsafe{*p=1;}} fn main(){}", "E0104")
        self.assertIn("const T*", data["diagnostics"][0]["message"])
        self.native("module main; fn f(p:i32*):const i32*{return &raw *p;}"
                    "fn main():i32{var x:i32=42;let p=f(&raw mut x);unsafe{return *p;}}", 42)

    def test_raw_pointer_arithmetic(self):
        # H2.2a (raw-memory.md Provenance lowering, catalogue A2-A5 / A7 / A20 / A22): built-in
        # pointer methods. Old compilers refused every one with E0100 (no method on a pointer).
        program = ("module main; struct Z{}"
                   "fn walk(p:const i32*,n:usize):i32{var s:i32=0;var i:usize=0;"
                   "while(i<n){unsafe{s=s+*(p.add(i));}i=i+1;}return s;}"
                   "fn main():i32{var a:i32[4]=[10,20,30,40];let p=&raw mut a[0];"
                   # Walk an array through `&raw mut a[0]` + add (T* widens to const T*).
                   "if(walk(p,4)!=100){return 1;}"
                   "unsafe{let last=p.add(3);if(*last!=40){return 2;}"
                   "if(*(last.sub(1))!=30){return 3;}if(*(last.offset(-2))!=20){return 4;}"
                   # A22: diff inside one allocation, both signs.
                   "if(last.diff(p)!=3||p.diff(last)!=-3){return 5;}*(p.add(1))=21;}"
                   "if(a[1]!=21){return 6;}"
                   # A2: wrapping out of the allocation and back = the same address.
                   "let far=p.wrapping_add(1000)??p;let back=far.wrapping_sub(1000)??far;"
                   "if(back!=p||far==p){return 7;}"
                   "let w=(p.wrapping_offset(-1)??p).wrapping_offset(1)??p;if(w!=p){return 8;}"
                   # A5: with_addr round trip keeps p's provenance; address 0 = None (D588).
                   "let q=p.with_addr(p.addr()+8)??p;unsafe{if(*q!=30){return 9;}}"
                   "if(p.with_addr(0)!=null){return 10;}"
                   "if(p.expose_provenance()!=p.addr()){return 11;}"
                   "let b=p.cast<u8>();unsafe{if(*b!=10){return 12;}}"
                   # A7: cast_mut of `&raw x` needs nothing else (writing through it is UB-doc).
                   "let m=b.cast_const().cast_mut();let x:i32=5;let mp=(&raw x).cast_mut();"
                   # A20: ZST pointee: add = same address, diff = 0 (no sdiv by 0, D590).
                   "var z=Z{};let pz=&raw mut z;let pz2=pz.wrapping_add(5)??pz;"
                   "if(pz2!=pz){return 13;}unsafe{if(pz.add(3).diff(pz)!=0){return 14;}}"
                   "return 42;}")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        # IR shape: `inbounds` only on add / sub / offset; ptrtoaddr (D580) for addr / with_addr /
        # diff / the D588 null test; ptrtoint only for expose_provenance; no inttoptr anywhere.
        shapes = ("module main; struct Z{}"
                  "fn ia(p:i32*,n:usize):i32*{unsafe{return p.add(n);}}"
                  "fn isub(p:i32*,n:usize):i32*{unsafe{return p.sub(n);}}"
                  "fn io(p:i32*,n:isize):i32*{unsafe{return p.offset(n);}}"
                  "fn wa(p:i32*,n:usize):i32*?{return p.wrapping_add(n);}"
                  "fn wo(p:i32*,n:isize):i32*?{return p.wrapping_offset(n);}"
                  "fn ad(p:i32*):usize{return p.addr();}"
                  "fn ex(p:i32*):usize{return p.expose_provenance();}"
                  "fn wd(p:i32*,a:usize):i32*?{return p.with_addr(a);}"
                  "fn df(p:i32*,q:i32*):isize{unsafe{return p.diff(q);}}"
                  "fn dz(p:Z*,q:Z*):isize{unsafe{return p.diff(q);}}"
                  "fn ca(p:i32*):const u8*{return p.cast<u8>().cast_const();}"
                  "fn main(){}")
        source = self.fixture(shapes)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = slot_ir(records[0].parent)
        self.assertNotIn("inttoptr", ir)
        for name in ["ia", "isub", "io"]:
            body = function_body(ir, "crux_fn_main$" + name)
            self.assertRegex(body, r"getelementptr inbounds i32, ptr %v\d+, i64 %v\d+", name)
        for name in ["wa", "wo"]:
            body = function_body(ir, "crux_fn_main$" + name)
            self.assertRegex(body, r"getelementptr i32, ptr %v\d+, i64 %v\d+", name)
            self.assertNotIn("getelementptr inbounds i32", body, name)
            self.assertRegex(body, r"ptrtoaddr ptr %v\d+ to i64", name)
        for name in ["ia", "isub", "io", "wa", "wo", "ad", "wd", "df", "dz", "ca"]:
            self.assertNotIn("ptrtoint", function_body(ir, "crux_fn_main$" + name), name)
        self.assertRegex(function_body(ir, "crux_fn_main$ad"), r"ptrtoaddr ptr %v\d+ to i64")
        self.assertRegex(function_body(ir, "crux_fn_main$ex"), r"ptrtoint ptr %v\d+ to i64")
        self.assertNotIn("ptrtoaddr", function_body(ir, "crux_fn_main$ex"))
        with_addr = function_body(ir, "crux_fn_main$wd")
        self.assertRegex(with_addr, r"getelementptr i8, ptr %v\d+, i64 %v\d+")
        self.assertNotIn("getelementptr inbounds i8", with_addr)
        self.assertRegex(function_body(ir, "crux_fn_main$df"), r"sdiv exact i64 %v\d+, 4")
        zst = function_body(ir, "crux_fn_main$dz")
        self.assertNotIn("sdiv", zst)
        self.assertRegex(zst, r"ret i64 0")
        self.assertNotIn("getelementptr", function_body(ir, "crux_fn_main$ca"))
        for body, code in [
            # Unsafe operations row 3: add / sub / offset / diff outside `unsafe { }`.
            ("fn f(p:i32*):i32*{return p.add(1);}", "E0830"),
            ("fn f(p:i32*):i32*{return p.sub(1);}", "E0830"),
            ("fn f(p:i32*):i32*{return p.offset(-1);}", "E0830"),
            ("fn f(p:i32*,q:i32*):isize{return p.diff(q);}", "E0830"),
            ("unsafe fn f(p:i32*):i32*{return p.add(1);}", "E0830"),
            # Shapes: cast direction, cast arguments, void pointee, operand types, arity.
            ("fn f(p:i32*):i32*{return p.cast_mut();}", "E0102"),
            ("fn f(p:const i32*):const i32*{return p.cast_const();}", "E0102"),
            ("fn f(p:i32*):i32*{return p.cast();}", "E0102"),
            ("fn f(p:i32*):usize{return p.addr<u8>();}", "E0102"),
            ("fn f(p:void*):void*?{return p.wrapping_add(1);}", "E0102"),
            ("fn f(p:i32*,n:i32):i32*?{return p.wrapping_add(n);}", "E0102"),
            ("fn f(p:i32*,q:u8*):isize{unsafe{return p.diff(q);}}", "E0102"),
            ("fn f(p:i32*):usize{return p.addr(1);}", "E0102"),
            ("fn f(p:i32*):i32*?{return p.with_addr();}", "E0102"),
        ]:
            with self.subTest(body=body):
                self.reject("module main; " + body + " fn main(){}", code)
        data = self.reject("module main; fn f(p:i32*):i32*{return p.add(1);} fn main(){}",
                           "E0830")
        self.assertIn("wrapping_add", data["diagnostics"][0]["message"])
        # D653 through a generic: `T*` passes the generic body's check (`check` accepts); the
        # instance with T = void is E0102 at build (old compilers: E9000 "GEP into unsized type"
        # from LLVM).
        for method in ["p.add(1)", "p.wrapping_add(1)??p"]:
            with self.subTest(generic=method):
                source = self.fixture("module main; fn nxt<T>(p:T*):T*{unsafe{return " + method +
                                      ";}}fn main(){var x:i32=1;let p=&raw mut x;"
                                      "let q=nxt(p.cast<void>());}")
                self.accept(source.read_text())
                result = self.invoke("build", source, "-o", source.parent / "nxt.exe",
                                     "--format", "json")
                data = self.envelope(result)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0102"], data)
                self.assertIn("cast<u8>()", data["diagnostics"][0]["message"])
        # H2.2a debt: the instance E0102 names the real pointer form (`const void*` for a
        # `const T*` receiver; old compilers always said `void*`).
        source = self.fixture("module main; fn d<T>(p:const T*):isize{unsafe{return p.diff(p);}}"
                              "fn main(){let x:i32=1;let p=&raw x;let n=d(p.cast<void>());}")
        result = self.invoke("build", source, "-o", source.parent / "d.exe", "--format", "json")
        data = self.envelope(result)
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0102"], data)
        self.assertIn("`const void*`", data["diagnostics"][0]["message"])
        # H2.2a debt: explicit type args on a method of a call result (old compilers: E0003).
        self.accept("module main; fn f(p:i32*):const u8*{return p.cast_const().cast<u8>();}"
                    "fn main(){}")
        # Safe ops (D588 / D586): wrapping_* / with_addr / addr / expose / cast* need no unsafe.
        self.accept("module main; fn f(p:const i32*):usize{let q=p.wrapping_sub(2)??p;"
                    "let r=q.with_addr(q.addr())??q;let m=r.cast_mut();let b=m.cast<u8>();"
                    "return b.expose_provenance();} fn main(){}")

    def test_raw_memory_access(self):
        # H2.2a slice 2 + H2.2b (raw-memory.md Provenance lowering, Unsafe operations rows 4-6,
        # catalogue A3 / A19 / A21): `std::memory` makers + copy family + forget, pointer
        # read / write / unaligned / volatile / drop_in_place. Old compilers: E0100 / E0110.
        program = ("module main; import std::memory;"
                   "fn main():i32{var x:u32=7;let p=&raw mut x;var r:i32=0;"
                   "unsafe{let a=p.expose_provenance();"
                   # A3: expose -> with_exposed round trip reaches x.
                   "let q=memory::with_exposed_provenance<u32>(a);"
                   "q.write(q.read()+1);if(x!=8){return 1;}"
                   "q.write_volatile(9);q.write_volatile(10);let v=q.read_volatile();"
                   "q.write_unaligned(v+1);if(q.read_unaligned()!=11){return 2;}"
                   "var ys:u32[4]=[0,0,0,0];let d=&raw mut ys[0];"
                   "memory::set_bytes(d,1,4);if(ys[3]!=16843009){return 3;}"
                   "memory::copy_nonoverlapping(q.cast_const(),d,1);"
                   # memmove: overlapping shift by one element.
                   "memory::copy(d.cast_const(),d.add(1),2);"
                   "if(ys[0]!=11||ys[1]!=11||ys[2]!=16843009){return 4;}"
                   "let z=memory::without_provenance<u8>(16);if(z.addr()!=16){return 5;}"
                   "r=40;}memory::forget(r);return r+2;}")
        for mode in ["debug", "release"]:
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # drop_in_place runs the owner's destructor once; forget then skips the scope-end drop.
        for mode in ["debug", "release"]:
            with self.subTest(owner=mode):
                self.resources("import std::memory; struct Item{value:i32;}"
                               "fn main():i32{var x=new Item{value:42};let v=x.value;"
                               "let p=&raw mut x;unsafe{p.drop_in_place();}"
                               "memory::forget(move x);return v;}", frees=[1], mode=mode)
        # IR: inttoptr only from with_exposed_provenance; without_provenance = GEP from null;
        # unaligned = `align 1`; volatile flags; llvm.memmove / memcpy / memset.
        shapes = ("module main; import std::memory;"
                  "fn we(a:usize):u32*{unsafe{return memory::with_exposed_provenance<u32>(a);}}"
                  "fn wo(a:usize):u32*{unsafe{return memory::without_provenance<u32>(a);}}"
                  "fn ru(p:const u32*):u32{unsafe{return p.read_unaligned();}}"
                  "fn wu(p:u32*,v:u32){unsafe{p.write_unaligned(v);}}"
                  "fn rv(p:const u32*):u32{unsafe{return p.read_volatile();}}"
                  "fn wv(p:u32*){unsafe{p.write_volatile(370081);p.write_volatile(370082);}}"
                  "fn cp(s:const u32*,d:u32*,n:usize){unsafe{memory::copy(s,d,n);}}"
                  "fn cn(s:const u32*,d:u32*,n:usize){unsafe{memory::copy_nonoverlapping(s,d,n);}}"
                  "fn sb(d:u32*,n:usize){unsafe{memory::set_bytes(d,0,n);}}"
                  "fn main(){}")
        source = self.fixture(shapes)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        ir = slot_ir(records[0].parent)
        self.assertRegex(function_body(ir, "crux_fn_main$we"), r"inttoptr i64 %v\d+ to ptr")
        self.assertEqual(ir.count("inttoptr"), 1, ir)
        wo = function_body(ir, "crux_fn_main$wo")
        self.assertRegex(wo, r"getelementptr i8, ptr null, i64 %v\d+")
        self.assertNotIn("inttoptr", wo)
        self.assertRegex(function_body(ir, "crux_fn_main$ru"), r"load i32, ptr %v\d+, align 1")
        self.assertRegex(function_body(ir, "crux_fn_main$wu"),
                         r"store i32 %v\d+, ptr %v\d+, align 1")
        self.assertRegex(function_body(ir, "crux_fn_main$rv"), r"load volatile i32, ptr %v\d+")
        self.assertEqual(function_body(ir, "crux_fn_main$wv").count("store volatile i32"), 2)
        self.assertIn("@llvm.memmove.p0.p0.i64", function_body(ir, "crux_fn_main$cp"))
        self.assertIn("@llvm.memcpy.p0.p0.i64", function_body(ir, "crux_fn_main$cn"))
        self.assertIn("@llvm.memset.p0.i64", function_body(ir, "crux_fn_main$sb"))
        # A19: both volatile stores survive O2 (a plain write pair merges to the last store).
        objdump = shutil.which("llvm-objdump") or next(
            (str(p) for p in [Path("C:/Program Files/LLVM/bin/llvm-objdump.exe")] if p.exists()),
            None)
        if objdump:
            volatile = ("module main; fn vv(p:u32*){unsafe{p.write_volatile(370081);"
                        "p.write_volatile(370082);}}fn pp(p:u32*){unsafe{p.write(370091);"
                        "p.write(370092);}}fn main():i32{var x:u32=0;vv(&raw mut x);"
                        "pp(&raw mut x);return (x-370092) as i32;}")
            source = self.fixture(volatile)
            executable = source.parent / ("vol.exe" if os.name == "nt" else "vol")
            result = self.invoke("build", source, "-o", executable, "--release")
            self.assertEqual(result.returncode, 0, result.stderr)
            listing = subprocess.run([objdump, "-d", str(executable)], capture_output=True,
                                     text=True).stdout
            self.assertIn("$0x5a5a1,", listing)
            self.assertIn("$0x5a5a2,", listing)
            self.assertNotIn("$0x5a5ab,", listing)
        for body, code in [
            ("fn f(p:u32*):u32{return p.read();}", "E0830"),
            ("fn f(p:u32*){p.write(1);}", "E0830"),
            ("fn f(p:u32*){p.write_volatile(1);}", "E0830"),
            ("fn f(p:u32*){p.drop_in_place();}", "E0830"),
            ("fn f(a:usize):u32*{return memory::with_exposed_provenance<u32>(a);}", "E0830"),
            ("fn f(a:usize):u32*{return memory::without_provenance<u32>(a);}", "E0830"),
            ("fn f(s:const u32*,d:u32*){memory::copy(s,d,1);}", "E0830"),
            ("fn f(d:u32*){memory::set_bytes(d,0,1);}", "E0830"),
            ("fn f(p:const u32*){unsafe{p.write(1);}}", "E0102"),
            ("fn f(p:void*){unsafe{let x=p.read();}}", "E0102"),
            ("fn f(a:usize){unsafe{let p=memory::with_exposed_provenance(a);}}", "E0102"),
            # A21 / D584: safe forget of a Linear value.
            ("fn f<linear T>(v:T){memory::forget(v);}", "E0102"),
        ]:
            with self.subTest(body=body):
                self.reject("module main; import std::memory; " + body + " fn main(){}", code)
        # A21: unsafe read / drop_in_place of a Linear T stay allowed (caller contract).
        self.accept("module main; fn f<linear T>(p:T*){unsafe{p.drop_in_place();}} fn main(){}")

    def test_raw_memory_aggregates(self):
        # H2.2b slice 2 (D663, raw-memory.md A16): read / write / unaligned / volatile on struct,
        # array, enum, generic-instance and owner pointees, O0 + O2; a write builds its value
        # before storing (reads of `*p` inside it see the old bytes). Old compilers: E0901.
        program = ("module main; import std::memory as m;"
                   "struct S{a:u32;b:u64;c:u8;} enum E{one{v:u32},two{x:u64,y:u64}}"
                   "struct G<T>{v:T;n:u32;} struct Item{value:i32;}"
                   "fn rd<T>(p:const T*):T{unsafe{return p.read();}}"
                   "fn wr<T>(p:T*,v:T){unsafe{p.write(move v);}}"
                   "fn main():i32{var s=S{a:1,b:2,c:3};let p=&raw mut s;var r:i32=0;"
                   "unsafe{let t=p.read();if(t.a!=1||t.b!=2||t.c!=3){return 1;}"
                   "p.write(S{a:10,b:20,c:30});if(s.a!=10||s.b!=20){return 2;}"
                   "p.write(S{a:p.read().b as u32,b:p.read().a as u64,c:0});"
                   "if(s.a!=20||s.b!=10){return 3;}"
                   "p.write_volatile(S{a:5,b:6,c:7});let v=p.read_volatile();"
                   "if(v.a!=5||v.c!=7){return 4;}"
                   "p.write_unaligned(S{a:8,b:9,c:1});if(p.read_unaligned().b!=9){return 5;}"
                   "var xs:u32[3]=[1,2,3];let q=&raw mut xs;let ys=q.read();q.write([7,8,9]);"
                   "if(ys[2]!=3||xs[0]!=7){return 6;}"
                   "var e=E.one{v:4};let pe=&raw mut e;pe.write(E.two{x:40,y:2});"
                   "match pe.read(){.two{x,y}=>{r=(x+y) as i32;} .one{v}=>{return 7;}}"
                   "var g=G<u32>{v:3,n:4};let pg=&raw mut g;wr<G<u32>>(pg,G<u32>{v:30,n:12});"
                   "let gv=rd<G<u32>>(pg.cast_const());if(gv.v!=30||g.n!=12){return 8;}"
                   "var o=new Item{value:5};let po=&raw mut o;let taken=po.read();"
                   "po.write(new Item{value:9});m::forget(taken.value);"
                   "if(o.value!=9){return 9;}}return r;}")
        for mode in ["debug", "release"]:
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        drop = "struct D{value:i32;} struct Marker{} drop fn D(self:&mut D){new Marker{};} "
        for mode in ["debug", "release"]:
            with self.subTest(owner=mode):
                # A16: a write over a live value never drops it: one D drop (the new value).
                self.resources(drop + "fn main():i32{var d:D={value:1};let p=&raw mut d;"
                               "unsafe{p.write(D{value:41});}return d.value+1;}",
                               frees=[1], drops=["D"], mode=mode)
                # Read moves the owner out bitwise; the write puts a fresh one back: each of
                # the three items is freed exactly once.
                self.resources("import std::memory; struct Item{value:i32;}"
                               "fn main():i32{var x=new Item{value:40};let p=&raw mut x;"
                               "var v:i32=0;unsafe{let old=p.read();v=old.value;"
                               "p.write(new Item{value:2});}return v+x.value;}",
                               frees=[1, 2], mode=mode)
                # drop_in_place on an aggregate runs its drop glue (each field's owner, in
                # the scope-end glue's reverse field order); forget(move h) of the struct
                # then skips the scope-end drop.
                self.resources("import std::memory; struct Item{value:i32;}"
                               "struct H{a:own Item;b:own Item;}"
                               "fn main():i32{var h=H{a:new Item{value:40},b:new Item{value:2}};"
                               "let v=h.a.value+h.b.value;let p=&raw mut h;"
                               "unsafe{p.drop_in_place();}memory::forget(move h);return v;}",
                               frees=[2, 1], drops=["H"], mode=mode)
                self.resources("import std::memory; " + drop +
                               "fn main():i32{var d:D={value:42};let v=d.value;let p=&raw mut d;"
                               "unsafe{p.drop_in_place();}memory::forget(move d);return v;}",
                               frees=[1], drops=["D"], mode=mode)
        # The full `std::memory::name` path works like `memory::name`.
        self.accept("module main; import std::memory; fn main(){let x:i32=1;std::memory::forget(x);}")
        # An owner write still needs `move`.
        self.reject("module main; struct Item{value:i32;} fn f(v:own Item){var x=new Item{value:1};"
                    "let p=&raw mut x;unsafe{p.write(v);}} fn main(){}", "E0205")

    def test_raw_memory_forget_linear(self):
        # D584 / D659 (H2.2b review): safe forget checks the value's whole type, so a Linear T
        # wrapped in a struct, a generic wrapper, an enum payload or an optional is
        # still refused. Old compilers matched only a value typed exactly `T` and accepted these.
        # The wrappers name their param `T` (O: `V`), the functions `U` / `V`, so a hit proves
        # field substitution (W.v: T -> U), never a name collision with the wrapper's own `T`.
        prelude = ("module main; import std::memory; struct W<T>{v:T;} struct P<T>{p:T*;n:u32;}"
                   "enum E<T>{some{v:T},none} struct O<V>{w:W<V>;n:u32;} ")
        for body in [
            "fn f<linear U>(v:U){memory::forget(W<U>{v:move v});}",
            "fn f<linear U>(v:W<U>){memory::forget(move v);}",
            "fn f<linear U>(v:O<U>){memory::forget(move v);}",
            "fn f<linear V>(v:W<W<V>>){memory::forget(move v);}",
            "fn f<linear U>(v:E<U>){memory::forget(move v);}",
            "fn f<linear U>(v:U?){memory::forget(move v);}",
            # Two params, only the second Linear: the W<U> forget is the refused one.
            "fn f<V, linear U>(a:W<V>,v:W<U>){memory::forget(move v);memory::forget(move a);}",
        ]:
            with self.subTest(body=body):
                self.reject(prelude + body + " fn main(){}", "E0102")
        # A pointer or a pointer-holding wrapper does not own the Linear value; plain T is fine.
        for body in [
            "fn f<linear U>(p:U*){memory::forget(p);}",
            "fn f<linear U>(v:P<U>){memory::forget(move v);}",
            "fn f<U>(v:W<U>){memory::forget(move v);}",
            # The wrapper's own `T` is not the function's Linear `U`.
            "fn f<V, linear U>(a:W<V>,v:&W<U>){memory::forget(move a);}",
        ]:
            with self.subTest(body=body):
                self.accept(prelude + body + " fn main(){}")

    def test_raw_memory_read_borrow_pointee(self):
        # D665 (H2.2b s2 review, soundness): `p.read*` copies the pointee out with no loan, so a
        # pointee holding a borrow (reference, view, optional / result of one) is E0102, also
        # when a generic fn's instance makes T a borrow. Old compilers accepted every shape.
        prelude = ("module main; import std::string::StringView; struct S{a:u32;b:u64;} "
                   "struct G<T>{v:T;} ")
        rd ="fn rd<T>(p:const T*):T{unsafe{return p.read();}} "
        for body in [
            "fn f(p:const (&u32)*){unsafe{let r=p.read();}}",
            "fn f(p:const (&mut S)*){unsafe{let r=p.read_unaligned();}}",
            "fn f(p:const Slice<u32>*){unsafe{let r=p.read_volatile();}}",
            "fn f(p:const ((&u32)?)*){unsafe{let r=p.read();}}",
            "fn f(p:const StringView*){unsafe{let r=p.read();}}",
        ]:
            with self.subTest(body=body):
                self.reject(prelude + body + " fn main(){}", "E0102")
        # Through a generic: `check` accepts the generic body (T is not a borrow); the instance
        # with T = &u32 / SliceMut<u8> is E0102 at build.
        for body in [
            rd + "fn main(){var x:u32=1;var r=&x;let p=&raw r;let s=rd<&u32>(p);}",
            rd + "fn main(){var xs:u8[2]=[1,2];var v=xs.slice(0,2);let p=&raw v;"
            "let s=rd(p);}",
        ]:
            with self.subTest(generic=body):
                source = self.fixture(prelude + body)
                self.accept(source.read_text())
                result = self.invoke("build", source, "-o", source.parent / "rd.exe",
                                     "--format", "json")
                data = self.envelope(result)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0102"], data)
                self.assertIn("D665", data["diagnostics"][0]["message"])
        # Plain pointees (scalars, structs, generic instances, pointers to borrows' targets)
        # and writes of a borrow stay accepted.
        for body in [
            "fn f(p:const S*){unsafe{let r=p.read();}}",
            "fn f(p:const G<u32*>*){unsafe{let r=p.read_unaligned();}}",
            "fn f(p:const (u32*)*){unsafe{let r=p.read_volatile();}}",
            "fn f(p:const u32[4]*){unsafe{let r=p.read();}}",
            rd + "fn f(p:const G<S>*){let r=rd(p);}",
            "fn f(p:(&u32)*,x:&u32){unsafe{p.write(x);}}",
        ]:
            with self.subTest(body=body):
                self.accept(prelude + body + " fn main(){}")

    def test_raw_memory_deref_borrow_pointee(self):
        # D667 (h2-3a-layout soundness row): `let r = *p` copies the pointee out with no loan,
        # like `p.read()` (D665), so a value read of a raw-rooted place holding a borrow is
        # E0102, also per generic instance. Old compilers accepted every shape.
        prelude = ("module main; import std::string::StringView; struct S{a:u32;b:u64;} "
                   "struct G<T>{v:T;} ")
        for body in [
            "fn f(p:const (&u32)*){unsafe{let r=*p;}}",
            "fn f(p:const (&mut S)*){unsafe{let r=*p;}}",
            "fn f(p:const Slice<u32>*){unsafe{let r=*p;}}",
            "fn f(p:const ((&u32)?)*){unsafe{let r=*p;}}",
            "fn f(p:const StringView*){unsafe{let r=*p;}}",
            "fn g(x:&u32){} fn f(p:const (&u32)*){unsafe{g(*p);}}",
        ]:
            with self.subTest(body=body):
                self.reject(prelude + body + " fn main(){}", "E0102")
        dr = "fn dr<T: Copy>(p:const T*):T{unsafe{return *p;}} "
        for body in [
            dr + "fn main(){var x:u32=1;var r=&x;let p=&raw r;let s=dr<&u32>(p);}",
            dr + "fn main(){var xs:u8[2]=[1,2];var v=xs.slice(0,2);let p=&raw v;"
            "let s=dr(p);}",
        ]:
            with self.subTest(generic=body):
                source = self.fixture(prelude + body)
                self.accept(source.read_text())
                result = self.invoke("build", source, "-o", source.parent / "dr.exe",
                                     "--format", "json")
                data = self.envelope(result)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0102"], data)
                self.assertIn("D667", data["diagnostics"][0]["message"])
        # Plain pointees, plain fields / elements of any pointee, writes of a borrow and
        # generic instances over plain types stay accepted.
        for body in [
            "fn f(p:const S*){unsafe{let r=*p;let a=(*p).a;}}",
            "fn f(p:const G<u32*>*){unsafe{let r=*p;}}",
            "fn f(p:const u32[4]*){unsafe{let r=(*p)[2];}}",
            "fn f(p:(&u32)*,x:&u32){unsafe{*p=x;}}",
            "fn f(p:S*){unsafe{(*p).a=1;(*p).a+=2;let q=&raw (*p).b;let r=&(*p).a;}}",
            dr + "fn f(p:const G<S>*){let r=dr(p);}",
        ]:
            with self.subTest(body=body):
                self.accept(prelude + body + " fn main(){}")

    # H2.3a layout twins: (Crux type, C twin). Enums lower to {i32 tag, one record per variant}
    # (not a union), optionals to {i1, T}, views to {ptr, i64}; no empty C structs (MSVC C
    # sizes them 4).
    LAYOUT_TWINS = [
        ("S", "struct S"),
        ("N", "struct N"),
        ("P<u16>", "struct P16"),
        ("P<f64>", "struct Pf"),
        ("P<u128>", "struct Pw"),
        ("u8*", "unsigned char*"),
        ("S[2]", "struct S[2]"),
        ("u32?", "struct O32"),
        ("E", "struct E"),
        ("Slice<u8>", "struct V"),
        ("bool", "_Bool"),
        ("char", "unsigned"),
        ("i16", "short"),
        # H3.1b: @layout::align twins = C _Alignas (L2 no-op, L3 round-up + stride, nested, L5).
        ("Ab", "struct Ab"),
        ("Ab[3]", "struct Ab[3]"),
        ("Aw", "struct Aw"),
        ("Ao", "struct Ao"),
        ("Ag", "struct Ag"),
        ("Ap<u8>", "struct Ap8"),
        ("Ab?", "struct Aq"),
        # H3.1b2: field @layout::align = C _Alignas on the member (L2 field no-op, nested,
        # generic instance, struct + field together).
        ("Fa", "struct Fa"),
        ("Fl", "struct Fl"),
        ("Fn", "struct Fn"),
        ("Fg<u16>", "struct Fg16"),
        ("Fs", "struct Fs"),
        ("Fa[2]", "struct Fa[2]"),
        # H3.1b2 (D-C57): `c struct` = the target C struct (natural C layout), align directives.
        ("Ch", "struct Ch"),
        ("Cm", "struct Cm"),
        ("Cn", "struct Cn"),
        ("Ca", "struct Ca"),
        ("Cm[2]", "struct Cm[2]"),
        # H3.1b3 (D701): `c union` = the target C union (max size rounded to max align),
        # struct in union, union in struct, record + member align directives.
        ("Un", "union Un"),
        ("Um", "union Um"),
        ("Uo", "struct Uo"),
        ("Ua", "union Ua"),
        ("Ub", "union Ub"),
        ("Uo[2]", "struct Uo[2]"),
    ]
    # D669: offset_of twins (Crux type, path, C type, C member designator).
    OFFSET_TWINS = [
        ("S", ".b", "struct S", "b"),
        ("S", ".c", "struct S", "c"),
        ("N", ".s", "struct N", "s"),
        ("N", ".s.c", "struct N", "s.c"),
        ("N", ".y", "struct N", "y"),
        ("P<u16>", ".v", "struct P16", "v"),
        ("P<f64>", ".v", "struct Pf", "v"),
        ("P<u128>", ".v", "struct Pw", "v"),
        ("Aw", ".b", "struct Aw", "b"),
        ("Ao", ".b", "struct Ao", "b"),
        ("Ao", ".d", "struct Ao", "d"),
        ("Fa", ".b", "struct Fa", "b"),
        ("Fa", ".c", "struct Fa", "c"),
        ("Fl", ".b", "struct Fl", "b"),
        ("Fn", ".f.c", "struct Fn", "f.c"),
        ("Fn", ".y", "struct Fn", "y"),
        ("Fg<u16>", ".v", "struct Fg16", "v"),
        ("Fg<u16>", ".w", "struct Fg16", "w"),
        ("Fs", ".b", "struct Fs", "b"),
        ("Cm", ".b", "struct Cm", "b"),
        ("Cm", ".c", "struct Cm", "c"),
        ("Cm", ".p", "struct Cm", "p"),
        ("Cm", ".arr", "struct Cm", "arr"),
        ("Cm", ".q", "struct Cm", "q"),
        ("Cn", ".m.c", "struct Cn", "m.c"),
        ("Cn", ".y", "struct Cn", "y"),
        ("Cn", ".z", "struct Cn", "z"),
        ("Uo", ".m", "struct Uo", "m"),
        ("Uo", ".m.w", "struct Uo", "m.w"),
        ("Uo", ".m.p.count", "struct Uo", "m.p.count"),
        ("Uo", ".z", "struct Uo", "z"),
        ("Um", ".b", "union Um", "b"),
    ]
    LAYOUT_C = ("struct S{unsigned char a;unsigned long long b;unsigned short c;};"
                "struct N{unsigned char x;struct S s;unsigned y[3];};"
                "struct P16{unsigned char x;unsigned short v;};"
                "struct Pf{unsigned char x;double v;};"
                "struct Pw{unsigned char x;unsigned __int128 v;};"
                "struct O32{_Bool p;unsigned v;};"
                "struct E{int tag;struct{unsigned char a;}one;struct{unsigned b;unsigned char c;}two;};"
                "struct V{void*p;long long n;};"
                "struct Ab{_Alignas(16) unsigned char x;};"
                "struct Aw{unsigned char a;unsigned long long b;};"
                "struct Ao{unsigned char c;struct Ab b;unsigned char d;};"
                "struct Ag{_Alignas(64) int v;};"
                "struct Ap8{_Alignas(32) unsigned char v;};"
                "struct Aq{_Bool p;struct Ab v;};"
                "struct Fa{unsigned char a;_Alignas(16) unsigned char b;unsigned char c;};"
                "struct Fl{unsigned char a;unsigned long long b;};"
                "struct Fn{unsigned char x;struct Fa f;_Alignas(32) unsigned short y;};"
                "struct Fg16{unsigned char a;_Alignas(8) unsigned short v;unsigned char w;};"
                "struct Fs{_Alignas(64) unsigned char a;unsigned char b;};"
                "struct Ch{unsigned magic;unsigned count;};"
                "struct Cm{unsigned char a;double b;unsigned short c;unsigned char*p;"
                "unsigned short arr[3];const long long*q;float f;};"
                "struct Ca{_Alignas(32) unsigned char a;};"
                "struct Cn{signed char x;struct Cm m;_Alignas(16) unsigned y;struct Ca z;};"
                "union Un{unsigned integer;float real;};"
                "union Um{struct Ch p;unsigned long long w;unsigned char b[3];};"
                "struct Uo{unsigned char tag;union Um m;unsigned short z;};"
                "union Ua{_Alignas(32) unsigned char a;_Alignas(16) unsigned short b;};"
                "union Ub{unsigned char a[5];unsigned short b;};")
    LAYOUT_CRUX = ("module main; import std::memory; struct S{a:u8;b:u64;c:u16;}"
                   "struct N{x:u8;s:S;y:u32[3];} struct P<T>{x:u8;v:T;}"
                   "@layout::align(16) struct Ab{x:u8;} @layout::align(1) struct Aw{a:u8;b:u64;}"
                   "struct Ao{c:u8;b:Ab;d:u8;} @layout::align(64) struct Ag{v:i32;}"
                   "@layout::align(32) struct Ap<T>{v:T;}"
                   "struct Fa{a:u8; @layout::align(16) b:u8; c:u8;}"
                   "struct Fl{a:u8; @layout::align(2) b:u64;}"
                   "struct Fn{x:u8; f:Fa; @layout::align(32) y:u16;}"
                   "struct Fg<T>{a:u8; @layout::align(8) v:T; w:u8;}"
                   "@layout::align(64) struct Fs{ @layout::align(32) a:u8; b:u8;}"
                   "c struct Ch{magic:u32;count:u32;}"
                   "pub c struct Cm{a:u8;b:f64;pub c:u16;p:u8*;arr:u16[3];q:const i64*;f:f32;}"
                   "@layout::align(32) c struct Ca{a:u8;}"
                   "c struct Cn{x:i8;m:Cm; @layout::align(16) y:u32;z:Ca;}"
                   "c union Un{integer:u32;real:f32;}"
                   "c union Um{p:Ch;w:u64;b:u8[3];}"
                   "c struct Uo{tag:u8;m:Um;z:u16;}"
                   "@layout::align(32) c union Ua{a:u8; @layout::align(16) b:u16;}"
                   "c union Ub{a:u8[5];b:u16;}"
                   "enum E{one{a:u8},two{b:u32,c:u8}}"
                   "fn sz<T>():usize{return memory::size_of<T>();}"
                   "fn al<T>():usize{return memory::align_of<T>();}"
                   "fn st<T>():usize{unsafe{let z=memory::without_provenance<T>(4096);"
                   "let w=z.wrapping_add(1)??z;return w.addr()-4096;}}")

    def test_layout_queries_vs_clang(self):
        # H2.3a (D666): memory::size_of / align_of fold to the sizes lowering gives each type,
        # pinned to clang's sizeof / _Alignof of a C twin under every target triple (6 layout
        # profiles), as module and block static_asserts; the generic sz<T>() / al<T>() path
        # (folded per instance in lowering) returns the same at run time, O0 + O2. st<T>() (D668)
        # = the GEP stride LLVM's own DataLayout gives ir(T), so fold == clang == LLVM.
        # memory::offset_of<T>(.field.path) (D669) = clang __builtin_offsetof, nested paths and
        # generic instances. Old
        # compilers: E0100 / E0110 (no memory::size_of).
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        probe = COMPILER.parent / ("crux-layout-probe.exe" if os.name == "nt"
                                   else "crux-layout-probe")
        targets = re.findall(r"^target (\S+) ", subprocess.run(
            [str(probe)], capture_output=True, text=True, check=True).stdout, re.M)
        self.assertEqual(len(targets), 6, targets)
        folder = RUN / "layout_twins"
        folder.mkdir(exist_ok=True)
        c_source = folder / "twins.c"
        c_source.write_text(self.LAYOUT_C + "".join(
            f"unsigned long long s{i}=sizeof({c});unsigned long long a{i}=_Alignof({c});"
            for i, (_, c) in enumerate(self.LAYOUT_TWINS)) + "".join(
            f"unsigned long long o{i}=__builtin_offsetof({c},{m});"
            for i, (_, _, c, m) in enumerate(self.OFFSET_TWINS)))
        answers = None
        for triple in targets:
            emitted = subprocess.run([clang, "-target", triple, "-x", "c", "-S", "-emit-llvm",
                                      "-o", "-", str(c_source)], capture_output=True, text=True)
            self.assertEqual(emitted.returncode, 0, emitted.stderr)
            found = dict(re.findall(r"^@([sao]\d+) = .*global i64 (\d+)", emitted.stdout,
                                    re.M))
            self.assertEqual(len(found), 2 * len(self.LAYOUT_TWINS) + len(self.OFFSET_TWINS),
                             (triple, emitted.stdout))
            if answers is None:
                answers = found
            self.assertEqual(found, answers, triple)  # one layout family (IrTypes)
        module_asserts, block_asserts, runtime = "", "", ""
        for i, (crux, _) in enumerate(self.LAYOUT_TWINS):
            size, align = answers[f"s{i}"], answers[f"a{i}"]
            module_asserts += (f'static_assert(memory::size_of<{crux}>() == {size}, "s{i}");'
                               f'static_assert(memory::align_of<{crux}>() == {align}, "a{i}");')
            block_asserts += f'static_assert(memory::size_of<{crux}>() == {size}, "b{i}");'
            runtime += (f"if(sz<{crux}>()!={size}||al<{crux}>()!={align}){{return {i + 1};}}"
                        f"if(memory::size_of<{crux}>()!={size}){{return {i + 50};}}"
                        f"if(st<{crux}>()!={size}){{return {i + 100};}}")
        for i, (crux, path, _, _) in enumerate(self.OFFSET_TWINS):
            offset = answers[f"o{i}"]
            module_asserts += (f'static_assert(memory::offset_of<{crux}>({path}) == {offset},'
                               f' "o{i}");')
            runtime += f"if(memory::offset_of<{crux}>({path})!={offset}){{return {i + 150};}}"
        program = (self.LAYOUT_CRUX + module_asserts + "fn main():i32{" + block_asserts +
                   runtime + "return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)

    def test_layout_queries_in_constants(self):
        # D671: size_of / align_of / offset_of in const items (checked once struct fields and
        # instances resolve) and in body array lengths, O0 + O2. Old compilers: E0100 / E0901.
        program = ("module main; import std::memory; struct S{a:u8;b:u64;c:u16;}"
                   "struct P<T>{x:u8;v:T;}"
                   "const K: usize = memory::size_of<S>() * 2;"
                   "const A: usize = memory::align_of<P<u16>>();"
                   "const O: usize = memory::offset_of<S>(.c);"
                   'static_assert(K == 48 && A == 2 && O == 16, "consts");'
                   "fn main():i32{"
                   "var xs:u8[memory::offset_of<P<u16>>(.v) + memory::size_of<u32>()]=[1,2,3,4,5,6];"
                   "var ys:u8[K / 16]=[7,8,9];"
                   'static_assert(memory::offset_of<S>(.b) == 8, "b");'
                   "if(xs[5]!=6||ys[2]!=9||O!=16){return 1;}return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # A const naming a layout-query const (chain of 3) folds after it, also as an array
        # length. Old compilers: E0901 / E0100 on B (checked before A resolved).
        chain = ("module main; import std::memory; struct S{a:u8;b:u64;}"
                 "const A: usize = memory::size_of<S>(); const B: usize = A * 2;"
                 "const C: usize = B + 1;"
                 'static_assert(C == 33, "chain");'
                 "fn main():i32{var xs:u8[B / 8]=[1,2,3,4];if(C!=33){return 1;}"
                 "if(xs[3]!=4){return 2;}return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(chain=mode):
                self.native(chain, 42, mode=mode)
        # A cycle through a layout-query const (forward const refs unsupported): E0100, no hang.
        self.reject("module main; import std::memory; struct S{a:u8;}"
                    "const A: usize = memory::size_of<S>() + B; const B: usize = A;"
                    "fn main(){}", "E0100")
        # Struct fields / signatures resolve before layouts: E0901 there, not a wrong value.
        self.reject("module main; import std::memory; struct S{a:u8;} "
                    "struct B{d:u8[memory::size_of<S>()];} fn main(){}", "E0901",
                    status="unsupported")

    def test_layout_query_constants_across_modules(self):
        # h2-3b-leftovers: a const naming another module's layout-query const (directly or via
        # a chain there) folds after it, as a value, a static_assert and an array length,
        # O0 + O2. Old compilers: E0100 on N (checked before d::SZ resolved).
        source = self.module_fixture({
            "main.cx": ("module app; import data as d;"
                        "const N: usize = d::TWICE + 1; const M: usize = N * 2;"
                        'static_assert(M == 66 && d::SZ == 16, "cross");'
                        "fn main():i32{var xs:u8[N / 11]=[1,2,3];"
                        "if(xs[2]!=3||M!=66){return 1;}return 42;}"),
            "data.cx": ("module data; import std::memory; pub struct S{a:u8;b:u64;}"
                        "pub const SZ: usize = memory::size_of<S>();"
                        "pub const TWICE: usize = SZ * 2;"),
        })
        executable = source.parent / ("late.exe" if os.name == "nt" else "late")
        for flags in ([], ["--release"]):
            with self.subTest(flags=flags):
                result = self.invoke("build", source, "-o", executable, "--format", "json", *flags)
                self.assertEqual(result.returncode, 0, self.envelope(result))
                self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
        # A private late const stays private (E0111), not an unknown name.
        source.parent.joinpath("data.cx").write_text(
            "module data; import std::memory; pub struct S{a:u8;}"
            "const SZ: usize = memory::size_of<S>(); pub const TWICE: usize = SZ * 2;")
        source.write_text("module app; import data as d; const N: usize = d::SZ + 1; fn main(){}")
        data = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual(data["diagnostics"][0]["code"], "E0111")

    def test_plain_byte_ops(self):
        # H2.3b (spec section 15 Raw memory rules 4 / 7, D672-D675): bitcast / transmute /
        # bytes_of[_mut] / zeroed / read_from, O0 + O2. Old compilers: E0100 (unknown names).
        prelude = ("module main; import std::memory; struct P{a:u16;b:u16;} "
                   "struct Pad{a:u8;b:u32;} enum E{one,two} ")
        program = prelude + (
            "fn sum<T: Plain>(bytes: Slice<u8>, at: usize): T { return memory::read_from<T>(bytes, at); }"
            "fn main():i32{"
            "let one: f32 = 1.0; let f = memory::bitcast<u32>(one);"
            "if(f != 0x3f800000){return 1;}"
            "let word: u32 = 0x04030201; let arr = memory::bitcast<u8[4]>(word);"
            "if(arr[3] != 4){return 2;}"
            "let pw: u32 = 0x00050007; let p = memory::bitcast<P>(pw);"
            "if(p.a != 7 || p.b != 5){return 3;}"
            "var v: u32 = 0x11223344; let bs = memory::bytes_of(&v);"
            "if(bs.len() != 4 || bs[0] != 0x44){return 4;}"
            "let z = memory::zeroed<P>(); let zi = memory::zeroed<u64>();"
            "if(z.a != 0 || z.b != 0 || zi != 0){return 5;}"
            "let raw: u8[6] = [9, 1, 2, 3, 4, 8];"
            "let w = memory::read_from<u32>(raw.slice(0, 6), 1); if(w != 0x04030201){return 6;}"
            "let q = sum<P>(raw.slice(0, 6), 2); if(q.a != 0x0302){return 7;}"
            "var m: u16 = 0; let mb = memory::bytes_of_mut(&mut m); mb[1] = 1;"
            "if(m != 256){return 8;}"
            "var t: i32 = 0; let all: u32 = 0xffffffff; unsafe { t = memory::transmute<i32>(all); } if(t != -1){return 9;}"
            "return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # A25: read_from past the end panics P0006 (also an offset beyond len).
        for at in ("3", "7"):
            with self.subTest(at=at):
                self.native("module main; import std::memory; fn main(){"
                            "let raw: u8[6] = [1, 2, 3, 4, 5, 6]; let n: usize = " + at + ";"
                            "let w = memory::read_from<u32>(raw.slice(0, 6), n);}",
                            panic="P0006")
        for body, code in [
            ("let b = memory::bitcast<bool>(two);", "E0832"),          # A8
            ("let b = memory::bitcast<u8>(true);", "E0832"),
            ("let x = Pad{a:1,b:2}; let b = memory::bytes_of(&x);", "E0832"),  # A10
            ("let z = memory::zeroed<u32*>();", "E0832"),              # A11
            ("let z = memory::zeroed<&u32>();", "E0832"),
            ("let z = memory::zeroed<E>();", "E0832"),
            ("let z = memory::zeroed<char>();", "E0832"),
            ("let b = memory::bitcast<u16>(one);", "E0831"),
            ("unsafe { let b = memory::transmute<u16>(one); }", "E0831"),
            ("let b = memory::transmute<i32>(one);", "E0830"),
            ("var x: u32 = 1; let b = memory::bytes_of_mut(&x);", "E0102"),
        ]:
            with self.subTest(body=body):
                self.reject(prelude + "fn main(){let two: u8 = 2; let one: u32 = 1;" + body + "}", code)
        # `T: Plain` checked per instance; the view borrows its operand (E0204 past it).
        self.reject(prelude + "fn z<T: Plain>(): T { return memory::zeroed<T>(); }"
                    "fn main(){let p = z<Pad>();}", "E0832")
        self.reject(prelude + "fn z<T>(): T { return memory::zeroed<T>(); } fn main(){}",
                    "E0832")
        self.reject(prelude + "struct Q impl Plain { a: u8; } fn main(){}", "E0832")
        # c-c5g-ed: plain_rule resolves the exact param; a same-name later `T: Plain` (or a
        # method param shadowing its type's) is refused before it could lend its bound.
        self.reject(prelude + "fn z<T, T: Plain>(): T { return memory::zeroed<T>(); } fn main(){}",
                    "E0101")
        self.reject(prelude + "struct W<T>{v:T;} fn W.z<T: Plain>(self: &Self): T {"
                    " return memory::zeroed<T>(); } fn main(){}", "E0101")
        # D677: `T: Plain` values copy and satisfy `Copy` bounds. Old: E0205 / E0102.
        self.accept(prelude + "fn c<U: Copy>(u: U) {} fn twice<T: Plain>(v: T): T {"
                    "let a = v; c<T>(v); return v; } fn main(){let x = twice<u32>(3);}")
        self.reject(prelude + "struct W<T: Plain>{v:T;} fn main(){let w = W<bool>{v:true};}",
                    "E0832")
        self.accept(prelude + "struct W<T: Plain>{v:T;} fn main(){let w = W<P>{v:P{a:1,b:2}};}")
        # Rhift H2-3: parse a header out of a byte buffer through a `T: Plain` helper.
        self.native("module main; import std::memory; struct Hdr{magic:u32;count:u16;kind:u16;}"
                    "fn parse<T: Plain>(bytes: Slice<u8>, at: usize): T {"
                    "return memory::read_from<T>(bytes, at); }"
                    "fn main():i32{var h = Hdr{magic:0x46524843,count:3,kind:7};"
                    "var buf: u8[12] = [0; 12]; let src = memory::bytes_of(&h);"
                    "var i: usize = 0; while(i < 8){buf[i + 4] = src[i]; i = i + 1;}"
                    "let got = parse<Hdr>(buf.slice(0, 12), 4);"
                    "if(got.magic != 0x46524843 || got.count != 3 || got.kind != 7){return 1;}"
                    "return 42;}", 42, mode="release")
        self.reject(prelude + "fn f(): Slice<u8> { let x: u32 = 1; return memory::bytes_of(&x); }"
                    "fn main(){}", "E0204")
        # Review nits (h2-3c): Plain + Linear contradict (D677); generic instances infer Plain
        # per instance (D672): W<u16> is Plain, the padded Pd<u32> is not.
        for params in ("linear T: Plain", "linear T: Copy + Plain"):
            with self.subTest(params=params):
                self.reject(prelude + "fn f<" + params + ">(v: T) {} fn main(){}", "E0102")
        generic = prelude + "struct W<T>{a:T;b:T;} struct Pd<T>{a:u8;b:T;} "
        self.native(generic + "fn main():i32{let x: u32 = 0x00020001; let w = memory::bitcast<W<u16>>(x);"
                    "if(w.a != 1 || w.b != 2){return 1;} return 42;}", 42)
        self.reject(generic + "fn main(){let z = memory::zeroed<Pd<u32>>();}", "E0832")

    def test_plain_failure_reason(self):
        # c-raw-mem-ed3 (D-C99): E0832 says why a type is not Plain (D672): the padding gap,
        # the non-Plain field, bool / char / pointer, a destructor or a missing bound. Old: the
        # message ended at "is not Plain" / the bound name.
        prelude = ("module main; import std::memory; struct Pad{a:u8;b:u32;} "
                   "struct Tail{a:u32;b:u8;} struct Ch{a:u32;c:char;} struct Pt{p:u32*;} "
                   "struct D{a:u32;} drop fn D(self: &mut D) {} "
                   "fn z<T: Plain>(): T { return memory::zeroed<T>(); } ")
        for body, reason in [
            ("let x = Pad{a:1,b:2}; let b = memory::bytes_of(&x);",
             "padding at offset 1 (3 bytes before field `b`)"),
            ("let t = memory::zeroed<Tail>();", "padding at offset 5 (3 trailing bytes)"),
            ("let c = z<Ch>();", "field `c: char`: `char` bit patterns above 0x10FFFF"),
            ("let p = memory::zeroed<Pt>();", "field `p: u32*`: `u32*` is a pointer"),
            ("let q = memory::zeroed<bool>();", "`bool` has only 2 valid bit patterns"),
            ("let d = memory::zeroed<D>();", "`main::D` has a destructor"),
            ("let a = memory::zeroed<bool[2]>();", "its element `bool` has only 2"),
        ]:
            with self.subTest(body=body):
                data = self.reject(prelude + "fn main(){" + body + "}", "E0832")
                messages = [d["message"] for d in data["diagnostics"] if d["code"] == "E0832"]
                self.assertTrue(any(reason in m for m in messages), messages)
        data = self.reject(prelude + "fn y<T>(): T { return memory::zeroed<T>(); } fn main(){}",
                           "E0832")
        self.assertIn("`T` has no `T: Plain` bound", data["diagnostics"][0]["message"])
        # c-raw-mem-ed4: plain_failure shares plain_type's rule list (plain_rule), so a
        # parametric instance names its own rule. Old: fell to the field walk ("has no layout").
        data = self.reject(prelude + "struct Holder<T>{v:T;} fn w<T: Plain>(): Holder<T> "
                           "{ return memory::zeroed<Holder<T>>(); } fn main(){}", "E0832")
        self.assertIn("`main::Holder<T>` depends on a type parameter",
                      data["diagnostics"][0]["message"])

    def test_unsafe_checks(self):
        # H2.4a (raw-memory.md Unsafe checks, D581): --unsafe-checks=on|off, default on at O0
        # and off at O2; P0008 alignment before each raw access, zero address on pointer
        # makers into `T*` (A1, A14). Old: no check (exit 0 / 7) and E0005 on the flag.
        def run(body, *flags):
            source = self.fixture("module main; import std::memory; struct S{a:u32;b:u32;} "
                                  "fn g(x:u32):u32[4]{return [x,x,x,x];} "
                                  "fn mk(a:usize):u32*?{unsafe{return memory::with_exposed_provenance<u32>(a);}} "
                                  "fn take(q:u32*?):i32{if(q!=null){return 1;}return 0;} "
                                  "fn main():i32{var a:u32[4]=[0,0,0,0];let base=&raw mut a[0];"
                                  "unsafe{let p=base.cast<u8>().add(1).cast<u32>();"
                                  + body + "}return 7;}")
            executable = source.parent / ("program.exe" if os.name == "nt" else "program")
            result = self.invoke("build", source, "-o", executable, "--format", "json", *flags)
            self.assertEqual(result.returncode, 0, self.envelope(result))
            return subprocess.run([str(executable)], capture_output=True, text=True,
                                  timeout=10 * SCALE)
        alignment = "P0008: unsafe precondition violated: alignment"
        zero = "P0008: unsafe precondition violated: zero address"
        checked = [
            ("let v=p.read();", alignment),  # A1
            ("let v=*p;", alignment),
            ("*p=1;", alignment),
            ("p.write(1);", alignment),
            ("let v=p.read_volatile();", alignment),
            ("p.write_volatile(1);", alignment),
            ("p.drop_in_place();", alignment),
            ("p.cast<S>().write(S{a:1,b:2});", alignment),
            ("let s=p.cast<S>().read();", alignment),
            ("memory::copy(p.cast_const(),base,1);", alignment),
            ("memory::copy_nonoverlapping(base.cast_const(),p,1);", alignment),
            ("memory::set_bytes(p,0,1);", alignment),
            ("let c=p.cast_const();let s=Slice.from_raw_parts(c,1);", alignment),
            ("let q=memory::with_exposed_provenance<u32>(0);", zero),  # A14
            ("let q=memory::without_provenance<u32>(0);", zero),
            ("let q=memory::transmute<u32*>(0 as usize);", zero),
            # H2.4a nit: a value inside a `&raw` operand (call argument of an indexed
            # temporary) is an access. Old: no check (exit 7).
            ("let r=&raw g(*p)[0];", alignment),
        ]
        for body, message in checked:
            for flags in ((), ("--release", "--unsafe-checks=on")):
                with self.subTest(body=body, flags=flags):
                    out = run(body, *flags)
                    self.assertNotEqual(out.returncode, 0, out.stderr)
                    self.assertIn(message, out.stderr)
                    self.assertIn("main.cx:", out.stderr)
            for flags in (("--release",), ("--unsafe-checks=off",)):
                with self.subTest(body=body, flags=flags):
                    self.assertNotIn("P0008", run(body, *flags).stderr)
        # Not UB, no check: unaligned ops, `&raw` of `*p`, aligned access, `T*?` maker at 0 (A14).
        for body in ("let v=p.read_unaligned();", "p.write_unaligned(3);", "let r=&raw mut *p;",
                     "let v=base.read(); *base=v+1;",
                     "let q:u32*?=memory::with_exposed_provenance<u32>(0);if(q!=null){return 1;}",
                     "let q:u32*?=memory::without_provenance<u32>(0);if(q!=null){return 1;}",
                     # D684 via return / call argument: None at 0, present otherwise.
                     "if(mk(0)!=null||mk(8)==null){return 1;}",
                     "if(take(memory::without_provenance<u32>(0))!=0){return 1;}"
                     "if(take(memory::with_exposed_provenance<u32>(8))!=1){return 2;}"):
            with self.subTest(body=body):
                out = run(body)
                self.assertEqual(out.returncode, 7, out.stderr)
        # Release IR has no check; O0 does; the setting is part of the cache key (same output,
        # same cache: a stale object with / without checks must not be reused).
        source = self.fixture("module main; fn main():i32{var a:u32[2]=[0,0];"
                              "let b=&raw mut a[0];"
                              "unsafe{let p=b.cast<u8>().add(1).cast<u32>();return p.read() as i32;}}")
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        def build_ir(*flags):
            result = self.invoke("build", source, "-o", executable, "--emit-llvm", "--format",
                                 "json", *flags)
            self.assertEqual(result.returncode, 0, result.stdout)
            slots = [path.parent for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                     if json.loads(path.read_text())["output"] == str(executable)]
            return "".join(slot_ir(slot) for slot in slots)
        self.assertNotIn("P0008", build_ir("--release"))
        self.assertIn("P0008", build_ir())
        self.assertNotIn("P0008", build_ir("--unsafe-checks=off"))
        for flags, panics in (((), True), (("--unsafe-checks=off",), False), ((), True),
                              (("--release",), False), (("--release", "--unsafe-checks=on"), True)):
            with self.subTest(cache=flags):
                result = self.invoke("build", source, "-o", executable, "--format", "json", *flags)
                self.assertEqual(result.returncode, 0, result.stderr)
                out = subprocess.run([str(executable)], capture_output=True, text=True,
                                     timeout=10 * SCALE)
                self.assertEqual("P0008" in out.stderr, panics, out.stderr)
        result = self.invoke("build", source, "--unsafe-checks=maybe", "--format", "json")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("E0005", result.stdout + result.stderr)
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertEqual(caps["unsafe_checks"]["default"], {"O0": "on", "O2": "off"})

    def test_unsafe_boundary_review(self):
        # H2.6 security review (raw-memory.md `### H2.6`): raw ops reached through every body kind
        # and call shape still need `unsafe { }`; an `unsafe fn` body is not an unsafe context.
        iface = ("interface I { unsafe fn poke(self: &Self); } struct S impl I {} "
                 "unsafe fn S.poke(self: &Self) {} ")
        for body in (
            "unsafe fn f(p: u32*): u32 { return *p; }",
            "fn f(p: u32*) { defer p.write(1); }",
            "fn f<T>(p: T*): T { return p.read(); }",
            "struct H { p: u32*; } fn H.get(self: &H): u32 { return *self.p; }",
            "struct H { p: u32*; } drop fn H(self: &mut H) { self.p.write(0); }",
            "fn f(p: u32*): u32 { if (*p == 1) { return 1; } return 0; }",
            "fn f(p: u32*): u32 { unsafe { let a = 1; } return *p; }",
            "unsafe fn g<T>(p: T*): T { unsafe { return p.read(); } } fn h<T>(p: T*): T { return g(p); }",
            "struct H { n: u32; } unsafe fn H.make(): H { return H { n: 1 }; } fn f() { let h = H.make(); }",
            "enum Er { a, } unsafe fn g(): u32 fails Er { return ok(1); } "
            "fn f(): u32 fails Er { let v = try g(); return ok(v); }",
            iface + "fn f<T: I>(t: &T) { t.poke(); }",
            iface + "fn f() { let s = S{}; s.poke(); }",
            "fn f() { var u = memory::Uninit<u32>.new(); let v = u.as_ptr().read(); }",
            "fn f(p: u32*) { let s = SliceMut.from_raw_parts_mut(p, 1); }",
        ):
            with self.subTest(body=body):
                self.reject("module main; import std::memory; " + body + " fn main(){}", "E0830")

    def test_unsafe_checks_overflow(self):
        # H2.4b (raw-memory.md Unsafe checks, D685-D686): P0008 address overflow on add / sub /
        # offset (A2), overlap on copy_nonoverlapping (A13), slice length + null data on
        # from_raw_parts (A24); wrapping_* never checked. Old: no check (exit 7).
        def run(body, *flags):
            source = self.fixture("module main; import std::memory; "
                                  "fn main():i32{var a:u32[4]=[0,0,0,0];let base=&raw mut a[0];"
                                  "unsafe{" + body + "}return 7;}")
            executable = source.parent / ("program.exe" if os.name == "nt" else "program")
            result = self.invoke("build", source, "-o", executable, "--format", "json", *flags)
            self.assertEqual(result.returncode, 0, self.envelope(result))
            return subprocess.run([str(executable)], capture_output=True, text=True,
                                  timeout=10 * SCALE)
        prefix = "P0008: unsafe precondition violated: "
        null = "var z:usize=0;let n=(&raw mut z).cast<const u32*>().read();"
        checked = [
            ("let m:isize=-9223372036854775807-1;let q=base.offset(m);", "address overflow"),
            ("let q=base.offset(0-(base.addr() as isize));", "address overflow"),
            ("let q=base.add(4611686018427387904);", "address overflow"),
            ("let b=base.cast<u8>();let q=b.add(9223372036854775807).add(9223372036854775807);",
             "address overflow"),
            ("let q=base.sub(base.addr());", "address overflow"),
            # `count > isize::MAX / size` branch (D686) on sub / offset, element size 1 and a
            # 4096-byte element, and the slice length path for both sizes.
            ("let q=base.sub(2305843009213693952);", "address overflow"),
            ("let q=base.offset(2305843009213693952);", "address overflow"),
            ("let b=base.cast<u8>();let q=b.add(9223372036854775808);", "address overflow"),
            ("let w=base.cast<u64[512]>();let q=w.add(2251799813685248);", "address overflow"),
            ("let w=base.cast<u64[512]>();let q=w.sub(2251799813685248);", "address overflow"),
            ("let c8=base.cast<u8>().cast_const();"
             "let s=Slice.from_raw_parts(c8,9223372036854775808);", "slice length"),
            ("let w=base.cast<u64[512]>().cast_const();"
             "let s=Slice.from_raw_parts(w,2251799813685248);", "slice length"),
            ("memory::copy_nonoverlapping(base.cast_const(),base,1);", "overlap"),  # A13
            ("memory::copy_nonoverlapping(base.cast_const(),base.add(1),2);", "overlap"),
            ("memory::copy_nonoverlapping(base.add(1).cast_const(),base,2);", "overlap"),
            ("let c=base.cast_const();let s=Slice.from_raw_parts(c,2305843009213693952);",
             "slice length"),  # A24
            ("let s=SliceMut.from_raw_parts_mut(base,9223372036854775807);", "slice length"),
            (null + "let s=Slice.from_raw_parts(n,1);", "zero address"),
            # H2.6 (D688): a count whose byte size passes isize::MAX; `count * 4` wraps to 4,
            # which old code copied / filled (and the overlap test passed). Old: exit 7.
            ("memory::copy_nonoverlapping(base.add(1).cast_const(),base,4611686018427387905);",
             "address overflow"),
            ("memory::copy(base.add(1).cast_const(),base,4611686018427387905);", "address overflow"),
            ("memory::set_bytes(base,0,4611686018427387905);", "address overflow"),
        ]
        for body, check in checked:
            for flags in ((), ("--release", "--unsafe-checks=on")):
                with self.subTest(body=body, flags=flags):
                    out = run(body, *flags)
                    self.assertNotEqual(out.returncode, 0, out.stderr)
                    self.assertIn(prefix + check, out.stderr)
                    self.assertIn("main.cx:", out.stderr)
            for flags in (("--release",), ("--unsafe-checks=off",)):
                with self.subTest(body=body, flags=flags):
                    self.assertNotIn("P0008", run(body, *flags).stderr)
        # Not UB, no check: wrapping out + back (A2), in-range offsets, adjacent copies, views
        # at the limit for a byte element / of length 0.
        for body in ("let q=base.wrapping_add(4611686018427387904);"
                     "let r=base.wrapping_sub(4611686018427387904);",
                     "let m:isize=-9223372036854775807-1;let w=base.wrapping_offset(m);",
                     "let q=base.add(3).sub(2).offset(-1);if(q!=base){return 1;}",
                     "memory::copy_nonoverlapping(base.cast_const(),base.add(1),1);"
                     "memory::copy_nonoverlapping(base.add(2).cast_const(),base,2);",
                     "let c=base.cast_const();let s=Slice.from_raw_parts(c,0);"
                     "let c8=base.cast<u8>().cast_const();let t=Slice.from_raw_parts(c8,16);"):
            for flags in ((), ("--release", "--unsafe-checks=on")):
                with self.subTest(body=body, flags=flags):
                    out = run(body, *flags)
                    self.assertEqual(out.returncode, 7, out.stderr)
        # IR: wrapping_add has neither a check nor `inbounds`; add has both with checks on.
        source = self.fixture("module main; fn w(p:u32*,n:usize):u32*?{return p.wrapping_add(n);}"
                              "fn g(p:u32*,n:usize):u32*{unsafe{return p.add(n);}}"
                              "fn main():i32{var a:u32[2]=[0,0];let b=&raw mut a[0];"
                              "let q=w(b,1);let r=g(b,1);return 0;}")
        for index, (flags, checks) in enumerate((((), True), (("--release",), False),
                                                 (("--release", "--unsafe-checks=on"), True))):
            # One output per setting: each output's slots hold only that setting's IR.
            executable = source.parent / (f"ir{index}.exe" if os.name == "nt" else f"ir{index}")
            with self.subTest(ir=flags):
                result = self.invoke("build", source, "-o", executable, "--emit-llvm", "--format",
                                     "json", *flags)
                self.assertEqual(result.returncode, 0, result.stdout)
                slots = [path.parent for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                         if json.loads(path.read_text())["output"] == str(executable)]
                text = "".join(slot_ir(slot) for slot in slots)
                wrap = function_body(text, "crux_fn_main$w")
                add = function_body(text, "crux_fn_main$g")
                self.assertNotIn("P0008", wrap)
                self.assertNotIn("inbounds", wrap)
                self.assertIn("getelementptr inbounds", add)
                self.assertEqual("P0008.overflow" in add, checks, add)
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertEqual(caps["unsafe_checks"]["checks"],
                         ["alignment", "zero_address", "address_overflow", "overlap",
                          "slice_length"])

    def test_uninit(self):
        # H2.3c (spec section 15 Raw memory rule 8, D678-D680): memory::Uninit<T> new / write /
        # as_ptr / as_mut_ptr / assume_init, T[N] placement, A9 happy path, Rhift H2-2
        # out-param, generic T, no drop until assume_init; O0 + O2. Old: E0100 / E0003.
        prelude = ("module main; import std::memory; struct D{n:i32;c:i32*;} "
                   "drop fn D(self: &mut D) { unsafe { *self.c = *self.c + self.n; } } "
                   "struct Dev{id:u32;q:u32;} "
                   "fn create(id: u32, out: Dev*): i32 { unsafe { out.write(Dev{id:id,q:7}); } return 0; } "
                   "fn wrap<T>(v: T): T { var u = memory::Uninit<T>.new(); u.write(move v);"
                   " unsafe { return u.assume_init(); } } ")
        program = prelude + (
            "fn main():i32{ var drops: i32 = 0; let c = &raw mut drops;"
            "var s = memory::Uninit<u32>.new(); s.write(41);"
            "unsafe { *s.as_mut_ptr() = *s.as_ptr() + 1; }"
            "var x: u32 = 0; unsafe { x = s.assume_init(); } if(x != 42){return 1;}"
            "var a = memory::Uninit<u32[64]>.new(); var i: usize = 0;"
            "while(i < 64){ let p = a.as_mut_ptr(); unsafe { p.cast<u32>().add(i).write(i as u32 * 3); } i = i + 1; }"
            "var arr: u32[64] = [0; 64]; unsafe { arr = a.assume_init(); }"
            "if(arr[0] != 0 || arr[63] != 189){return 2;}"
            "var d = memory::Uninit<Dev>.new();"
            "unsafe { if(create(5, d.as_mut_ptr()) != 0){return 3;} let dev = d.assume_init();"
            " if(dev.id != 5 || dev.q != 7){return 4;} }"
            "let w64: u64 = wrap<u64>(9); if(w64 != 9){return 5;}"
            "{ var k = memory::Uninit<D>.new(); k.write(D{n:100,c:c}); }"
            "if(drops != 0){return 6;}"
            "{ var k = memory::Uninit<D>.new(); k.write(D{n:1,c:c}); unsafe { let v = k.assume_init(); } }"
            "if(drops != 1){return 7;}"
            "let w = wrap<D>(D{n:10,c:c}); if(w.n != 10){return 8;}"
            "return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # A generic-struct method result chains (method_hint binds the receiver's instance;
        # old: E0102 "type 'u32[4]*' has no methods").
        self.native("module main; import std::memory; fn main(): i32 {"
                    " var a = memory::Uninit<u32[4]>.new(); unsafe {"
                    " a.as_mut_ptr().cast<u32>().write(7); let v = a.assume_init();"
                    " return v[0] as i32; } }", 7)
        for body, code in [
            ("var s = memory::Uninit<u32>.new(); let v = s.assume_init();", "E0830"),
            ("var s = memory::Uninit<u32>.new(); let v = s.value;", "E0111"),
            ("let s = memory::Uninit<u32>{value: 1};", "E0111"),
            ("var s = memory::Uninit<u32>.new(); s.write(true);", "E0102"),
            ("let s = memory::Uninit<u32>.new(); s.write(1);", "E0104"),
        ]:
            with self.subTest(body=body):
                self.reject(prelude + "fn main(){" + body + "}", code)
        # `uninit_value` is std::memory-internal (Uninit.new's body): unknown elsewhere.
        self.reject(prelude + "fn main(){let v = memory::uninit_value<u32>();}", "E0901",
                    status="unsupported")
        # D589: Uninit<Linear> is not Linear, but its safe write is unsafe; forget is fine.
        self.reject(prelude + "fn f<linear T>(v: T){ var u = memory::Uninit<T>.new();"
                    " u.write(move v); } fn main(){}", "E0830")
        # The path form goes through the same check (no safe forget via `Uninit<T>.write`).
        self.reject(prelude + "fn f<linear T>(v: T){ var u = memory::Uninit<T>.new();"
                    " memory::Uninit<T>.write(&mut u, move v); } fn main(){}", "E0830")

        # D680: an Uninit is never Plain: no safe bitcast / bytes_of read of poison.
        for body in ("let s = memory::Uninit<u32>.new(); let x = memory::bitcast<u32>(s);",
                     "let s = memory::Uninit<u32>.new(); let b = memory::bytes_of(&s);",
                     "var s = memory::Uninit<u32>.new(); let b = memory::bytes_of_mut(&mut s);"):
            with self.subTest(body=body):
                self.reject(prelude + "fn main(){" + body + "}", "E0832")
        self.accept(prelude + "fn f<linear T>(v: T): T { var u = memory::Uninit<T>.new();"
                    " unsafe { u.write(move v); return u.assume_init(); } }"
                    "fn g<linear T>(){ let u = memory::Uninit<T>.new(); memory::forget(move u); }"
                    "fn main(){}")

    def test_std_swap(self):
        # GE.1a (spec section 6 split-borrow ops, D-C123): memory::swap<T> on two places (any T,
        # drop types moved bitwise, nothing dropped early) and slice::swap<T: Copy>(view, i, j)
        # on arrays + subviews; O0 + O2. Old: E0102 (no such std function).
        prelude = ("module main; import std::memory; import std::slice;"
                   "struct Holder<T> { value: T; }"
                   "struct D { n: i32; c: i32*; }"
                   "drop fn D(self: &mut D) { unsafe { *self.c = *self.c + self.n; } } ")
        program = prelude + (
            "fn main(): i32 { var a: i32 = 1; var b: i32 = 2; memory::swap(&mut a, &mut b);"
            " if (a != 2 || b != 1) { return 1; }"
            " var h1 = Holder<u64> { value: 5 }; var h2 = Holder<u64> { value: 9 };"
            " memory::swap(&mut h1, &mut h2); if (h1.value != 9 || h2.value != 5) { return 2; }"
            " var drops: i32 = 0; let c = &raw mut drops;"
            " { var d1 = D { n: 1, c: c }; var d2 = D { n: 10, c: c };"
            "   memory::swap(&mut d1, &mut d2); if (drops != 0 || d1.n != 10 || d2.n != 1) { return 3; } }"
            " if (drops != 11) { return 4; }"
            " var arr: i32[4] = [1, 2, 3, 4];"
            " slice::swap<i32>(&mut arr, 0, 3); slice::swap<i32>(arr.slice(1, 3), 0, 1);"
            " slice::swap<i32>(&mut arr, 2, 2);"
            " if (arr[0] != 4 || arr[1] != 3 || arr[2] != 2 || arr[3] != 1) { return 5; }"
            " var hs: Holder<i32>[2] = [Holder<i32> { value: 7 }, Holder<i32> { value: 8 }];"
            " slice::swap<Holder<i32>>(&mut hs, 0, 1); if (hs[0].value != 8) { return 6; }"
            " return 42; }")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # Out of bounds: the checked index inside slice::swap panics (P0006).
        source = self.fixture("module main; import std::slice; fn main(): i32 {"
                              " var arr: i32[2] = [1, 2]; slice::swap<i32>(&mut arr, 0, 2);"
                              " return 0; }")
        executable = source.parent / ("program.exe" if os.name == "nt" else "program")
        result = self.invoke("build", source, "-o", executable, "--format", "json")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10 * SCALE)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn("P0006: index out of bounds", run.stderr)
        # Aliasing stays rejected: one place twice, two indexes of one array (use slice::swap).
        for body in ("var a: i32 = 1; memory::swap(&mut a, &mut a);",
                     "var arr: i32[2] = [1, 2]; memory::swap(&mut arr[0], &mut arr[1]);",
                     "var arr: i32[2] = [1, 2]; let v: SliceMut<i32> = &mut arr;"
                     " slice::swap<i32>(&mut arr, 0, 1); v[0] = 3;"):
            with self.subTest(body=body):
                self.reject(prelude + "fn main() {" + body + "}", "E0202")

    CELL_PRELUDE = ("module main; import std::cell::Cell; import std::memory::InteriorMut; "
                    "struct Big { a: i64; b: i64; c: i64; d: i64; e: i64; n: Cell<i32>; } "
                    "struct Nest { inner: Big; } "
                    "struct Plain { a: i64; b: i64; c: i64; d: i64; e: i64; n: i32; } "
                    "struct Item { v: i32; } drop fn Item(self: &mut Item) {} ")

    def test_cell(self):
        # GE.1b (spec 12 Atomics rule 6, D-C215): Cell<T> on InteriorMut<T>; mutation through
        # `&` is visible after the call, two `&Cell` of one cell alias; O0 + O2.
        program = self.CELL_PRELUDE + (
            "fn bump(c: &Cell<i32>) { c.set(c.get() + 1); } "
            "fn twice(x: &Cell<i32>, y: &Cell<i32>) { x.set(x.get() + 10); y.set(y.get() + 100); } "
            "fn byval(b: Big): i32 { let k = b.n.get(); b.n.set(k + 1); return b.n.get(); } "
            "fn nested(n: Nest): i32 { n.inner.n.set(7); return n.inner.n.get(); } "
            "fn main(): i32 {"
            " let c = Cell.new(1); bump(&c); if (c.get() != 2) { return 1; }"
            " twice(&c, &c); if (c.get() != 112) { return 2; }"
            " let old = c.replace(5); if (old != 112 || c.get() != 5) { return 3; }"
            " let d = Cell<i32>.new(9); c.swap(&d); if (c.get() != 9 || d.get() != 5) { return 4; }"
            " c.swap(&c); if (c.get() != 9) { return 5; }"
            " let b = Big { a: 0, b: 0, c: 0, d: 0, e: 0, n: Cell.new(40) };"
            " if (byval(b) != 41) { return 6; }"
            " let n = Nest { inner: Big { a: 0, b: 0, c: 0, d: 0, e: 0, n: Cell.new(0) } };"
            " if (nested(n) != 7) { return 7; }"
            " let s = Cell.new(Item { v: 3 }); let i = s.replace(Item { v: 4 }); if (i.v != 3) { return 8; }"
            " let t = Cell.new(Item { v: 8 }); s.swap(&t); s.set(Item { v: 9 });"
            " if ((move t).into_inner().v != 4 || (move s).into_inner().v != 9) { return 9; }"
            " let m = InteriorMut<i32>.new(1); unsafe { *m.get_ptr() = 41; }"
            " return m.into_inner() + (c.into_inner() - 8); }")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        # IR scan: an Indirect by-value parameter holding an InteriorMut (directly, or nested
        # in a field) gets no noalias / readonly; a plain twin keeps them; `&Cell` stays bare.
        scan = self.CELL_PRELUDE + (
            "fn byval(b: Big): i32 { b.n.set(3); return b.n.get(); } "
            "fn nested(n: Nest): i32 { return n.inner.n.get(); } "
            "fn plain(p: Plain): i32 { return p.n; } "
            "fn by_ref(c: &Cell<i32>): i32 { return c.get(); } "
            "fn main(): i32 { let c = Cell.new(1); "
            " let b = Big { a: 0, b: 0, c: 0, d: 0, e: 0, n: Cell.new(1) };"
            " let n = Nest { inner: Big { a: 0, b: 0, c: 0, d: 0, e: 0, n: Cell.new(1) } };"
            " let p = Plain { a: 0, b: 0, c: 0, d: 0, e: 0, n: 1 };"
            " return byval(b) + nested(n) + plain(p) + by_ref(&c); }")
        for ir in self.generated_ir(scan):
            heads = {}
            for name in ("byval", "nested", "plain", "by_ref"):
                head = re.search(r"define [^\n]*@crux_fn_main\$" + name + r"\(([^\n]*)", ir)
                self.assertTrue(head, ir[:2000])
                heads[name] = head.group(1)
            for name in ("byval", "nested", "by_ref"):
                self.assertNotIn("noalias", heads[name], name)
                self.assertNotIn("readonly", heads[name], name)
            self.assertIn("noalias readonly", heads["plain"])
            self.assertNotIn("invariant.load", ir)

    def test_cell_get_copy_bounded_param(self):
        # A `T: Copy` parameter is Copy, so generic code over Cell<T> can call get (also through
        # a field); an unbounded T is still refused. Was E0102 "'T' is not Copy" for the bounded one.
        prelude = self.CELL_PRELUDE
        self.native(prelude + (
            "struct W<T> { c: Cell<T>; } "
            "fn dup<T: Copy>(c: &Cell<T>): T { return c.get(); } "
            "fn via<T: Copy>(w: &W<T>): T { return w.c.get(); } "
            "fn main(): i32 { let c = Cell.new(40); let w = W { c: Cell.new(2) };"
            " return dup(&c) + via(&w); }"), 42)
        self.reject(prelude + "fn bad<T>(c: &Cell<T>): T { return c.get(); } fn main() {}",
                    "E0102")

    def test_cell_rejections(self):
        prelude = self.CELL_PRELUDE
        # get copies out: a non-Copy T is rejected (path form too).
        for body in ("let s = Cell.new(Item { v: 1 }); let i = s.get();",
                     "let s = Cell.new(Item { v: 1 }); let i = Cell<Item>.get(&s);"):
            with self.subTest(body=body):
                data = self.reject(prelude + "fn main(){" + body + "}", "E0102")
                self.assertTrue(any("requires a Copy T" in d["message"]
                                    for d in data["diagnostics"]), data)
        # `&mut` of a Cell is still exclusive: no shared borrow while it lives.
        self.reject(prelude + "fn main(){ var c = Cell.new(1); let a = &mut c; let b = &c;"
                    " a.set(2); let k = b.get(); }", "E0202")
        # Contents are private: no field access around the wrapper.
        self.reject(prelude + "fn main(){ let c = Cell.new(1); let i = c.inner; }", "E0111")
        # Deref of the raw pointer still needs unsafe.
        self.reject(prelude + "fn main(){ let m = InteriorMut<i32>.new(1); *m.get_ptr() = 2; }",
                    "E0830")

    def test_offset_of_paths(self):
        # D669: offset_of<T>(.field.path) walks by-value struct fields only; any other step,
        # unknown field, non-path operand or generic T is E0834. Old compilers: E0901 / E0100.
        prelude = ("module main; import std::memory; struct S{a:u8;b:u32;} "
                   "enum E{one{a:u8},two{b:u32}} struct Q{p:S*;e:E;y:S[2];s:S;} ")
        self.accept(prelude + 'fn main(){let n=memory::offset_of<Q>(.s.b);'
                    'static_assert(memory::offset_of<Q>(.s.b) == 40, "q");}')
        for body in [
            "let n=memory::offset_of<Q>(.p.a);",
            "let n=memory::offset_of<Q>(.e.a);",
            "let n=memory::offset_of<Q>(.y.a);",
            "let n=memory::offset_of<Q>(.zz);",
            "let n=memory::offset_of<Q>(.s.zz);",
            "let n=memory::offset_of<u32>(.a);",
            "let n=memory::offset_of<S>(1);",
            "let n=memory::offset_of<S>();",
        ]:
            with self.subTest(body=body):
                self.reject(prelude + "fn main(){" + body + "}", "E0834")
        self.reject(prelude + "fn f<T>(){let n=memory::offset_of<T>(.a);} fn main(){}", "E0834")

    def test_static_assert(self):
        # H2.3a: static_assert(cond, "msg") as a module item and block statement; false or not
        # constant = E0835 with the message. Old compilers: E0003 (item) / E0100 (call).
        prelude = "module main; import std::memory; struct S{a:u8;b:u32;} "
        self.accept(prelude + 'static_assert(true, "t"); const K: u32 = 3;'
                    'static_assert(K * 2 == 6, "k"); fn main(){static_assert(1 < 2, "b");}')
        for body, needle in [
            ('static_assert(memory::size_of<S>() == 5, "S is 8 bytes"); fn main(){}',
             "S is 8 bytes"),
            ('fn main(){static_assert(false, "block");}', "block"),
            ('fn f(x:u32){static_assert(x == 1, "not const");} fn main(){}', "not a constant"),
            ('fn f<T>(){static_assert(memory::size_of<T>() == 1, "generic");} fn main(){}',
             "not a constant"),
        ]:
            with self.subTest(body=body):
                data = self.reject(prelude + body, "E0835")
                self.assertIn(needle, data["diagnostics"][0]["message"])
        for body in [
            'static_assert(true); fn main(){}',
            'fn main(){let n=memory::size_of<void>();}',
            'fn main(){let n=memory::size_of<S>(1);}',
            # D670: a module item or block statement only, never a value.
            'fn main(){let b=static_assert(true, "m");}',
            'fn f():bool{return static_assert(true, "m");} fn main(){}',
            'fn g(b:bool){} fn main(){g(static_assert(true, "m"));}',
        ]:
            with self.subTest(body=body):
                self.reject(prelude + body, "E0102")
        # D670: both forms are the assertion; a user `fn static_assert` is refused.
        data = self.reject(prelude + 'fn static_assert(a:bool,b:bool){} fn main(){}', "E0101")
        self.assertIn("reserved", data["diagnostics"][0]["message"])
        self.accept(prelude + 'fn main(){if(true){static_assert(2 > 1, "nested");}}')
        # c-static-assert-ed4: `@target::..` gates a module assertion like any item (the
        # annotation was dropped, so an inactive false assertion failed: E0835 on old).
        self.accept(prelude + '@target::os("macos") static_assert(false, "mac only"); fn main(){}')
        # c-raw-mem-ed (ed4 nit): on the gated target the annotated assertion still checks.
        source = self.fixture(prelude + '@target::os("macos") static_assert(false, "mac only");'
                              ' fn main(){}')
        data = self.envelope(self.invoke("check", source, "--target", "macos-arm64",
                                         "--format", "json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0835"])

    def test_raw_views(self):
        # H2.2c (D573, D574, D660): unsafe `Slice.from_raw_parts` / `SliceMut.from_raw_parts_mut`
        # build a {ptr, len} view; safe `as_ptr()` / `as_mut_ptr()` give its data back. The
        # anchor form borrows the anchor (`from self` returns it), O0 + O2. Old compilers:
        # E0100 (unknown function) / E0102 (no method).
        program = ("module main;"
                   "struct Buf{data:u32[4];}"
                   "fn Buf.view(self:&mut Buf):SliceMut<u32> from self{"
                   "let p=&raw mut self.data[0];unsafe{return SliceMut.from_raw_parts_mut(self,p,4);}}"
                   "fn sum(s:Slice<u32>):u32{var t:u32=0;var i:usize=0;"
                   "while(i<s.len()){t=t+s[i];i=i+1;}return t;}"
                   "fn main():i32{var xs:u32[4]=[1,2,3,4];let p=&raw mut xs[0];let c=p.cast_const();"
                   "var r:i32=0;"
                   "unsafe{let v=SliceMut.from_raw_parts_mut(p,4);v[1]=20;"
                   "if(v.as_mut_ptr()!=p){r=1;}"
                   "let s=Slice.from_raw_parts(c,4);if(s.as_ptr()!=c){r=2;}"
                   "if(sum(s)!=28){r=3;}"
                   "let e=Slice.from_raw_parts(c,0);if(e.len()!=0){r=4;}}"
                   "var b=Buf{data:[5,6,7,8]};let w=b.view();w[3]=10;"
                   "if(sum(w)!=28||b.data[3]!=10){r=5;}"
                   "return r+42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        for body, code in [
            ("fn f(p:const u32*){let s=Slice.from_raw_parts(p,1);}", "E0830"),
            ("fn f(p:u32*){let s=SliceMut.from_raw_parts_mut(p,1);}", "E0830"),
            ("fn f(p:const u32*){unsafe{let s=SliceMut.from_raw_parts_mut(p,1);}}", "E0102"),
            ("fn f(p:void*){unsafe{let s=Slice.from_raw_parts(p.cast_const(),1);}}", "E0102"),
            ("fn f(p:u32*){unsafe{let s=Slice.from_raw_parts(p.add(1),1);}}", "E0902"),
            ("fn f(s:Slice<u32>){let p=s.as_mut_ptr();}", "E0102"),
            # D574: a view never outlives its source (the pointer's place, or the anchor).
            ("fn f(p:const u32*):Slice<u32>{unsafe{return Slice.from_raw_parts(p,1);}}",
             "E0204"),
            ("fn f(xs:&u32[2]){var s:Slice<u32>=xs.slice(0,1);"
             "{let p=&raw xs[0];unsafe{s=Slice.from_raw_parts(p,2);}}let n=s.len();}", "E0204"),
            ("struct B{x:u32;} fn f(xs:&u32[2]){var s:Slice<u32>=xs.slice(0,1);let p=&raw xs[0];"
             "{let b=B{x:1};unsafe{s=Slice.from_raw_parts(&b,p,2);}}let n=s.len();}", "E0204"),
            # The anchorless pointer operand's place is move-checked: `h.p` after `move h`.
            ("struct I{v:u32;} struct H{p:const u32*;o:own I;} fn g(h:H){}"
             "fn f(h:H){g(move h);unsafe{let s=Slice.from_raw_parts(h.p,1);}}", "E0201"),
            ("struct I{v:u32;} struct H{p:const u32*;o:own I;} fn g(h:H){}"
             "fn f(h:H){let k=move h;unsafe{let s=Slice.from_raw_parts(h.p,1);}}", "E0201"),
        ]:
            with self.subTest(body=body):
                self.reject("module main; " + body + " fn main(){}", code,
                            status="unsupported" if code == "E0902" else "error")

    def test_raw_pointer_reborrow(self):
        # H2.2c (D661, D662): `&*p` / `&mut *p` in unsafe make a reference that borrows the
        # pointer's place (no longer E0902); `&raw (*p).f` parses as a field address (was a
        # call of `raw`, E0100). O0 + O2; a reference outliving its pointer is E0204.
        program = ("module main; struct P{x:u32;y:u32;}"
                   "fn main():i32{var v=P{x:1,y:2};let p=&raw mut v;"
                   "unsafe{let r=&*p;if(r.y!=2){return 1;}"
                   "let q=&raw (*p).y;if(q.read()!=2){return 2;}"
                   "let m=&mut *p;m.x=40;}"
                   "return (v.x+v.y) as i32;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        self.reject("module main; fn f(p:const u32*):&u32{unsafe{return &*p;}} fn main(){}",
                    "E0204")

    def test_raw_view_pnext_chain(self):
        # Rhift H2-1 (D576): a Vulkan-style pNext chain built in safe code (`&raw mut` links,
        # `void*?` fields, `cast<void>()`); only the fake consumer call is unsafe. O0 + O2.
        # Plain structs: `c struct` is still E0901 (the real extern C twin is R6a M3, D578).
        program = ("module main;"
                   "struct Ext{s_type:u32;p_next:void*?;value:u32;}"
                   "struct Create{s_type:u32;p_next:void*?;count:u32;}"
                   "unsafe fn consume(info:const Create*):u32{var t:u32=0;"
                   "unsafe{t=(*info).count;let n=(*info).p_next;"
                   "if(n!=null){let e=(n??info.cast_mut().cast<void>()).cast<Ext>();"
                   "t=t+(*e).value+(*e).s_type;}}return t;}"
                   "fn main():i32{var ext=Ext{s_type:2,p_next:null,value:30};"
                   "var info=Create{s_type:1,p_next:null,count:10};"
                   "info.p_next=(&raw mut ext).cast<void>();"
                   "var got:u32=0;unsafe{got=consume(&raw info);}"
                   "if(got!=42){return 1;}return 42;}")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)

    def test_expression_bodies(self):
        # R4b b2 (spec 4): `=> e;` is exactly `{ return e; }` (`{ e; }` for a plain void
        # result); `fails` fns return their Result (`=> ok(v)`, `=> call()`). Old: E0003.
        program = ("module main; enum E{bad,} struct P{hp:i32;}"
                   "fn P.alive(self:&P):bool => self.hp > 0;"
                   "fn add(a:i32,b:i32):i32 => a + b;"
                   "fn set(p:&mut P, v:i32){ p.hp = v; }"
                   "fn bump(p:&mut P) => set(p, 1);"
                   "fn get(x:i32):i32 fails E => ok(x);"
                   "fn twice(x:i32):i32 fails E => get(add(x, x));"
                   "fn stop(): never => stop();"
                   "fn main():i32{ var p = P{hp:0}; bump(&mut p); if (!p.alive()) { stop(); }"
                   "return match twice(20) { ok(n) => n + p.hp + 1, err(_) => 0, }; }")
        self.native(program, 42)
        data = self.reject("module m; fn f(): i32 => { return 1; } fn main() {}", "E0003")
        self.assertIn("use a block body", data["diagnostics"][0]["message"], data)
        # No implicit returns: the body is one expression, so a statement form is E0003.
        self.reject("module m; fn f(x: i32): i32 => return x; fn main() {}", "E0003")
        # The return type is never inferred: a value body in a void fn is the plain statement,
        # and a mismatched value is the same error a `return` gives.
        self.accept("module m; fn f(x: i32) => x + 1; fn main() {}")
        self.reject("module m; fn f(): i32 => true; fn main() {}", "E0102")
        # b2 review nits: destructor, generic method and struct-literal bodies.
        shapes = ("module main; struct P{hp:i32;} struct D{n:i32;} fn note(n:i32){}"
                  "drop fn D(self:&mut D) => note(self.n);"
                  "struct Box<T>{v:T;} fn Box.size(self:&Box<T>):i32 => 40;"
                  "fn make(): P => P { hp: 2 };"
                  "fn main():i32{ let d = D{n:1}; let b = Box<i32>{v:0};"
                  "return b.size() + make().hp; }")
        self.native(shapes, 42)
        # A void alias result is not seen through by the parser: `=> g();` lowers to
        # `return g();`, which a void fn accepts for a void call (pinned, b2 nit).
        self.native("module main; type Unit = void; fn g(){} fn f(): Unit => g();"
                    "fn main():i32{ f(); return 42; }", 42)

    def test_wraps_error_variants(self):
        # R4b b3 (spec 8): `name wraps E` = variant `{cause: E}`; `try` / `return` / `=>` on any
        # `Result<_, E>` expression (D-C211) wraps into the one variant wrapping E. Old: E0003.
        program = ("module main; enum IoError{eof,} enum ParseError{bad{at:i32},}"
                   "enum LoadError{not_found, io wraps IoError, parse wraps ParseError,}"
                   "fn read(n:i32):i32 fails IoError{ if (n < 0) { return err(IoError.eof); }"
                   " return ok(n); }"
                   "fn parse(n:i32):i32 fails ParseError{ if (n > 100) {"
                   " return err(ParseError.bad{at: n}); } return ok(n); }"
                   "fn load(n:i32):i32 fails LoadError{ let a = try read(n);"
                   " let b = try parse(a); return ok(b); }"
                   "fn direct(n:i32):i32 fails LoadError{ return read(n); }"
                   "fn local(n:i32):i32 fails LoadError{ let r = parse(n); return r; }"
                   "fn arrow(n:i32):i32 fails LoadError => parse(n);"
                   "fn gate(n:i32) fails IoError{ if (n < 0) { return err(IoError.eof); }"
                   " return ok(); }"
                   "fn quiet(n:i32) fails LoadError{ return gate(n); }"
                   "fn code(r: Result<i32, LoadError>): i32 { return match r { ok(v) => v,"
                   " err(e) => match e { .not_found => 0, .io{cause} => match cause"
                   " { .eof => 1, }, .parse{cause} => match cause { .bad{at} => at, }, }, }; }"
                   "fn quiet_code(n:i32): i32 { return match quiet(n) { ok() => 0,"
                   " err(e) => match e { .io{cause} => 3, .not_found => 9, .parse{cause} => 9, }, }; }"
                   "fn main():i32{ return code(load(-1)) + code(load(200)) - 200 + code(load(7))"
                   " + code(direct(-1)) + code(local(500)) - 500 + code(arrow(20))"
                   " + quiet_code(-1) + quiet_code(5) + code(direct(9)) - 9 + 1; }")
        # io 1, parse 200-200, ok 7, direct io 1, local parse 500-500, arrow 20, void io 3,
        # void ok 0, direct ok 9-9, +1 = 33.
        self.native(program, 33)
        self.native(program, 33, mode="release")
        # Round-1 fix: a generic fn / method keeps the wrap variant in every instance (`try`,
        # `return r;` and `=>` all lower to a wrapping `try`). Old: E9000 memcpy type mismatch.
        generic = ("module main; enum IoError{eof,} enum LoadError{other{a:i64,b:i64}, io wraps IoError,}"
                   "struct Box<T>{v:T;}"
                   "fn read(n:i32):i32 fails IoError{ if (n < 0) { return err(IoError.eof); }"
                   " return ok(n); }"
                   "fn load<T>(x:T,n:i32):i32 fails LoadError{ let v = try read(n); return ok(v); }"
                   "fn keep<T>(x:T,n:i32):i32 fails LoadError{ let r = read(n); return r; }"
                   "fn arrow<T>(x:T,n:i32):i32 fails LoadError => read(n);"
                   "fn Box.go(self:&Box<T>,n:i32):i32 fails LoadError{ let v = try read(n);"
                   " return ok(v); }"
                   "fn Box.back(self:&Box<T>,n:i32):i32 fails LoadError{ return read(n); }"
                   "fn code(r: Result<i32, LoadError>): i32 { return match r { ok(v) => v,"
                   " err(e) => match e { .other{a,b} => 0, .io{cause} => 10, }, }; }"
                   "fn main():i32{ let b = Box<i32>{v:0};"
                   " return code(load<i32>(1,-1)) + code(keep<i32>(1,-1)) + code(arrow<i32>(1,-1))"
                   " + code(b.go(-1)) + code(b.back(-1)) + code(load<i32>(1,2)) - 10; }")
        self.native(generic, 42)
        self.native(generic, 42, mode="release")
        # A cause owning a heap value moves into the wrap (alloc / free balanced by hand with
        # --trace-resources: 2 / 2).
        owned = ("module main; struct Item{v:i32;} enum IoError{bad{p: own Item},}"
                 "enum LoadError{other, io wraps IoError,}"
                 "fn read(n:i32):i32 fails IoError{ if (n < 0) {"
                 " return err(IoError.bad{p: new Item{v: 40}}); } return ok(n); }"
                 "fn load(n:i32):i32 fails LoadError{ let v = try read(n); return ok(v); }"
                 "fn direct(n:i32):i32 fails LoadError => read(n);"
                 "fn main():i32{ let a = match load(-1) { ok(v) => v, err(e) => match move e {"
                 " .other => 0, .io{cause} => match move cause { .bad{p} => p.v, }, }, };"
                 "let b = match direct(2) { ok(v) => v, err(e) => 100, };"
                 "let c = match direct(-1) { ok(v) => 100, err(e) => 0, }; return a + b + c; }")
        self.native(owned, 42)
        base = "module main; enum IoError{eof,} enum Other{x,} "
        for text, code in [
            # Two variants wrapping one type.
            ("enum L{a wraps IoError, b wraps IoError,}", "E0304"),
            # D-C210: a type-parameter wrap must be the sole `wraps` variant.
            ("enum H<T>{inner wraps T, io wraps IoError,}", "E0304"),
            # Optional / reference / Result targets.
            ("enum L{a wraps IoError?,}", "E0305"),
            ("enum L{a wraps &IoError,}", "E0305"),
            ("enum L{a wraps Result<i32, IoError>,}", "E0305"),
            # One step only: L wraps M, M wraps IoError; a `fails L` fn cannot try an IoError.
            ("enum M{io wraps IoError,} enum L{m wraps M,}"
             "fn r(): i32 fails IoError { return err(IoError.eof); }"
             "fn f(): i32 fails L { let v = try r(); return ok(v); }", "E0305"),
            # No wrapping variant: the mismatch stays.
            ("enum L{o wraps Other,} fn r(): i32 fails IoError { return err(IoError.eof); }"
             "fn f(): i32 fails L { let v = try r(); return ok(v); }", "E0302"),
            ("enum L{o wraps Other,} fn r(): i32 fails IoError { return err(IoError.eof); }"
             "fn f(): i32 fails L { return r(); }", "E0102"),
            # Explicit err(...) never wraps.
            ("enum L{io wraps IoError,} fn f(): i32 fails L { return err(IoError.eof); }",
             "E0102"),
        ]:
            with self.subTest(text=text):
                self.reject(base + text + " fn main(){}", code)
        # A sole generic wrap is fine, and its instance wraps the argument type.
        self.native(base + "enum H<T>{inner wraps T, other,}"
                    "fn r(): i32 fails IoError { return err(IoError.eof); }"
                    "fn f(): i32 fails H<IoError> { let v = try r(); return ok(v); }"
                    "fn main(): i32 { return match f() { ok(v) => v,"
                    " err(e) => match e { .inner{cause} => 42, .other => 1, }, }; }", 42)

    def test_never_result(self):
        # H2.1d (spec 7 "`never` result"): a call to a `never` fn ends the path (no E0108 after
        # it, no maybe-moved join, no cleanup after it); a `never` body that can reach its end or
        # a `return` is E0815. Old compilers refused `never` as an unknown type (E0101).
        program = ("module main; struct Item{value:i32;} fn take(i:own Item){}"
                   "fn stop(): never { while (true) {} }"
                   "fn die(x: i32): never { let y = 10 / x; stop(); }"
                   "fn pick(x: i32): i32 { if (x > 0) { return x; } die(0); }"
                   "fn main(): i32 { let i = new Item{value:1};"
                   "if (pick(1) != 1) { take(move i); die(0); }"
                   "let v = i.value; take(move i); return pick(41 + v); }")
        self.native(program, 42)
        self.native(program, 42, mode="release")
        abort = "module main; fn die(x: i32): never { let y = 10 / x; while (true) {} } " \
                "fn main(): i32 { die(0); }"
        self.native(abort, panic="P0002")
        self.native(abort, panic="P0002", mode="release")
        # Review fix: a never call's argument temporaries (a struct rvalue with an `own` field, an
        # `own` allocation) are dropped from the pending list, not flushed: no ICE "statement slot
        # released with a pending drop", and no stale drops on the next reachable statement.
        temporaries = ("module main; struct Item{value:i32;} struct Holder{item: own Item; n: i32;}"
                       "fn make(): Holder { return Holder{item: new Item{value:1}, n: 7}; }"
                       "fn die(x: i32): never { let y = 10 / x; while (true) {} }"
                       "fn main(): i32 { let c = 0;"
                       "if (c > 0) { die(make().n); }"
                       "if (c > 1) { die(new Item{value:1}.value); }"
                       "let v = make().n + new Item{value:35}.value; return v; }")
        self.native(temporaries, 42)
        self.native(temporaries, 42, mode="release")
        # A never call as a statement `match` arm body ends only that arm: the join keeps going.
        arm = ("module main; enum Choice{a,b,} fn die(x: i32): never { let y = 10 / x; while (true) {} }"
               "fn read(c: Choice): i32 { let v = 42; match c { .a => { die(0); } .b => {} } return v; }"
               "fn main(): i32 { return read(Choice.b); }")
        self.native(arm, 42)
        self.native(arm.replace("Choice.b", "Choice.a"), panic="P0002")
        # Lowering: `noreturn` on the fn, the call is followed by `unreachable`.
        source = self.fixture(program)
        executable = source.parent / ("ir.exe" if os.name == "nt" else "ir")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records)
        ir = slot_ir(records[0].parent)
        define = re.search(r"define [^\n]*@crux_fn_main\$die\([^\n]*", ir)
        self.assertIsNotNone(define, ir)
        group = re.search(r"#\d+", define.group(0))
        attributes = (re.search(r"attributes " + group.group(0) + r" = \{[^}]*\}", ir).group(0)
                      if group else define.group(0))
        self.assertIn("noreturn", attributes)
        body = function_body(ir, "crux_fn_main$pick")
        self.assertRegex(body, r"call void @crux_fn_main\$die\(i32 0\)[^\n]*\n\s*unreachable")
        for text, code in [
            ("fn f(): never {}", "E0815"),
            ("fn f(x: bool): never { if (x) { while (true) {} } }", "E0815"),
            ("fn f(): never { return; }", "E0815"),
            ("fn f(): never { while (true) { break; } }", "E0815"),
            ("fn f(x: never) {}", "E0102"),
            ("fn f(): never? { while (true) {} }", "E0102"),
            ("struct S{v:never;}", "E0102"),
            ("fn g(): never { while (true) {} } fn f(): i32 { let x = g(); return 1; }", "E0102"),
        ]:
            with self.subTest(text=text):
                self.reject("module main; " + text + " fn main(){}", code)
        self.accept("module main; fn g(): never { while (true) {} }"
                    "fn f(x: i32): i32 { if (x > 0) { return x; } g(); } fn main(){}")

    def test_unsupported_and_cli(self):
        # `unsafe {}` (R2 step 5) and string literals (R2 step 3) are implemented: still-future forms only.
        for body in ["fn f(x:(own i32)[2]){} fn main(){}", "async fn main(){}", "fn main(){let f=fn(){};}"]:
            self.reject('module tests::future;\n'+body, "E0901", "unsupported")
        # The legacy conformance list is refused for good (E0003 since E0411 retired, D706),
        # not unsupported.
        self.reject('module tests::future;\nstruct X:Interface{}', "E0003")
        self.envelope(self.invoke("build", "--format", "json"))
        self.envelope(self.invoke("check", WORK/"nonexistent.cx", "--format", "json"))
        source = self.fixture("module x; fn main(){}")
        self.envelope(self.invoke("build", source, "--target", "macos-arm64", "--format", "json"))
        data=self.envelope(self.invoke("build", source, "-o", source, "--format", "json"))
        self.assertEqual(data["status"], "error")
        invalid=self.fixture("module x; fn main(n:i32){}")
        self.assertEqual(self.invoke("check",invalid).returncode,0)
        self.assertEqual(self.envelope(self.invoke("build",invalid,"--format","json"))["diagnostics"][0]["code"],"E0107")

    def test_utf8_spans_and_determinism(self):
        text="module x; // â˜ƒ\nfn main(){ /* cafÃ© */ @ }"
        data=self.reject(text,"E0122")
        span=data["diagnostics"][0]["primary_span"]
        self.assertEqual(span["start_byte"],text.encode().index(b"@"))
        self.assertEqual(span["start_column"],text.splitlines()[1].index("@")+1)
        self.reject(b"module x; //\xff\nfn main(){}", "E0001")
        source=self.fixture("module x; fn main(){let x:bool=2;}")
        a=self.invoke("check",source,"--format","json")
        b=self.invoke("check",source,"--format","json")
        self.assertEqual(a.stdout,b.stdout)
        self.assertEqual(self.envelope(a)["checks"]["syntax"],"passed")

    def test_utf8_source_and_text_escape_scalars(self):
        prefix='module unicode; // \u00e9\U0001f600 '.encode()
        invalid=[b'\x80',b'\xc0\x80',b'\xc1\xbf',b'\xc2',b'\xe0\x9f\xbf',
                 b'\xed\xa0\x80',b'\xed\xbf\xbf',b'\xf0\x8f\xbf\xbf',
                 b'\xf4\x90\x80\x80',b'\xf5\x80\x80\x80',b'\xe2(\xa1']
        for suffix in invalid:
            with self.subTest(invalid=suffix):
                data=self.reject(prefix+suffix+b'\nfn main(){}','E0001')
                span=data['diagnostics'][0]['primary_span']
                self.assertEqual((span['start_byte'],span['end_byte']),(len(prefix),len(prefix)+1))
                self.assertEqual(span['start_column'],len(prefix.decode())+1)
        for point in (0x80,0x7ff,0x800,0xd7ff,0xe000,0xfffe,0xffff,0x10000,0x10ffff):
            source=self.fixture(prefix+chr(point).encode()+b'\nfn main(){}')
            self.assertEqual(self.envelope(self.invoke('check',source,'--format','json'))['status'],'success')
            self.reject(f'module unicode; @target::os("\\u{{{point:x}}}") fn selected(){{}}','E0121')
        for escape in ('\\u{}','\\u{d800}','\\u{dfff}','\\u{110000}','\\u{1234567}'):
            self.reject(f'module unicode; @target::os("{escape}") fn selected(){{}}','E0007')

    def test_over_long_import_is_diagnosed(self):
        # Fuzz finding: a module name longer than the host's NAME_MAX made the import probe throw
        # filesystem_error ("File name too long"), reported as internal error E9000.
        for name in ("a"*300, "a::"+"b"*300):
            source = self.fixture("module long_import; import "+name+"; fn main(){}")
            result = self.invoke("check", source, "--format", "json")
            data = self.envelope(result)
            self.assertNotEqual(result.returncode, 0)
            codes = [d["code"] for d in data["diagnostics"]]
            self.assertNotIn("E9000", codes, data)
            self.assertTrue({"E0002", "E0110"} & set(codes), data)

    def test_nesting_and_malformed_smoke(self):
        # Depth guards derive from the frontend stack (the old fixed caps were 256): deep but
        # legitimate nesting passes; absurd nesting, or the same source on the smallest (8 MiB)
        # frontend stack, gets E0002 instead of overflowing the stack.
        small={"CRUX_INTERNAL_STACK_SIZE":str(8<<20)}
        deep=[
            "module types; fn f(x:"+"("*300+"i32"+")"*300+"){} fn main(){}",
            "module x; fn main(){let x="+"+".join(["1"]*1000)+";}",
            "module x; fn main(){let x="+"("*300+"1"+")"*300+";}",
            "module x; fn main(){"+"{"*300+"}"*300+"}",
        ]
        for text in deep:
            with self.subTest(text=text[:40]):
                self.accept(text)
                self.reject(text,"E0002",env=small)
        self.reject("module types; fn f(x:"+"& "*300+"i32){} fn main(){}","E0002",env=small)
        for absurd in (
            "module types; fn f(x:"+"("*100000+"i32"+")"*100000+"){} fn main(){}",
            "module x; fn main(){let x="+"+".join(["1"]*100000)+";}",
            "module x; fn main(){let x="+"("*100000+"1"+")"*100000+";}",
            "module x; fn main(){"+"{"*100000+"}"*100000+"}",
            "module x; fn main(){let x="+"-"*100000+"1;}",
        ):
            with self.subTest(absurd=absurd[:40]):self.reject(absurd,"E0002")
        # Review finding: a dotted field chain is folded into one name token, and the checker
        # expands it into one Member node per segment; the chain was not charged as expression
        # depth, so a long one overflowed the stack (0xC00000FD at 12751 valid levels). The
        # segments count against the expression limit (1024 at 256 MiB) before any tree exists.
        def chain(levels):
            structs="struct T0{x:i32;} "+"".join(f"struct T{i}{{next:T{i-1};}} " for i in range(1,levels+1))
            return "module fields; "+structs+f"fn f(v:T{levels}):i32{{return v"+".next"*levels+".x;} fn main(){}"
        self.accept(chain(1000))
        self.reject(chain(1000),"E0002",env=small)
        self.reject(chain(1100),"E0002")
        self.reject(chain(14000),"E0002")  # under the aggregate limit (16384); crashed before
        for absurd in (
            "module fields; fn main(){let v=1;let x=v"+".a"*100000+";}",
            "module fields; fn main(){let x=v"+".a"*100000+";}",
            "module fields; fn main(){let v=1;v"+".a"*100000+"();}",
        ):
            with self.subTest(absurd=absurd[-40:]):
                self.reject(absurd,"E0002")
                self.reject(absurd,"E0002",env=small)
        # The per-file parse error cutoff defaults to 32 and is configurable (0 = unlimited).
        broken=self.fixture("module errors; fn main(){"+"let = 1;"*40+"}")
        def errors(*options):
            data=self.envelope(self.invoke("check",broken,"--format","json",*options))
            return [d["code"] for d in data["diagnostics"]]
        default=errors()
        self.assertEqual(default.count("E0003"),32,default)
        self.assertIn("E0002",default)
        self.assertEqual(errors("--error-limit","0").count("E0003"),40)
        self.assertNotIn("E0002",errors("--error-limit","0"))
        limited=errors("--error-limit","5")
        self.assertEqual(limited.count("E0003"),5,limited)
        self.assertIn("E0002",limited)
        for bad in ("x","-1","","99999999999999999999999"):
            with self.subTest(error_limit=bad):self.assertEqual(errors("--error-limit",bad),["E0005"])
        rng=random.Random(20261116)
        alphabet="{}();,:.+-*/%<>=!~&|^?[] abcfn012\n"
        started=time.monotonic()
        for i in range(80):
            source=self.fixture("module fuzz; "+"".join(rng.choices(alphabet,k=120)))
            self.envelope(self.invoke("check",source,"--format","json"))
        (REPORT_WORK/"parser-smoke.json").write_text(json.dumps({"cases":80,"seconds":time.monotonic()-started,"seed":20261116}))

    def test_schema_validator(self):
        example=json.loads((ROOT/"docs/diagnostic_example.json").read_text())
        validate(example,SCHEMA)
        for mutation in (lambda d:d.update(extra=True),lambda d:d.pop("checks"),lambda d:d.update(schema_version="bad"),lambda d:d["diagnostics"][0]["primary_span"].update(start_byte=-1)):
            invalid=copy.deepcopy(example); mutation(invalid)
            with self.assertRaises(AssertionError): validate(invalid,SCHEMA)

    def test_v16_module_and_method_linkage_boundaries(self):
        source=self.module_fixture({
            "main.cx":'module app; import base as a; import base::Kind as b; fn main():i32{return a::Kind.read(20)+b::read(22);}',
            "base.cx":"module base; pub struct Kind{} pub fn Kind.read(n:i32):i32{return n;}",
            "base/Kind.cx":'module base::Kind; pub fn read(n:i32):i32{return n;}',
        })
        for mode in ("debug","release"):
            executable=source.parent/("namespace-"+mode+(".exe" if os.name=="nt" else ""))
            result=self.invoke("build",source,"-o",executable,"--format","json",*(["--release"] if mode=="release" else []))
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode,42)

    def test_pub_visibility_contract(self):
        dependency=("module data; pub const offset:i32=2; const hidden:i32=0; "
                    "pub struct Value{pub n:i32; secret:i32;} struct Hidden{} enum Secret{one,} "
                    "pub fn make():Value{return {n:40,secret:0};} fn helper():i32{return 0;} "
                    "pub fn Value.get(self:&Value):i32{return self.n+offset;} "
                    "fn Value.hidden(self:&Value):i32{return self.secret;}")
        source=self.module_fixture({"main.cx":'module main; import data; fn main():i32{let v=data::make();return v.get();}',"data.cx":dependency})
        for mode in ([],["--release"]):
            output=source.parent/("visible.exe" if os.name=="nt" else "visible")
            self.envelope(self.invoke("build",source,"-o",output,"--format","json",*mode))
            self.assertEqual(subprocess.run([str(output)]).returncode,42)
        for body in ('return data::helper();','return data::hidden;',
                     'let x:data::Hidden={}; return 0;','let x:data::Secret=.one; return 0;',
                     'let v=data::make();return v.secret;','let v=data::make();return v.hidden();'):
            source.write_text("module main; import data; fn main():i32{"+body+"}")
            result=self.envelope(self.invoke("check",source,"--format","json"))
            self.assertEqual(result["diagnostics"][0]["code"],"E0111",body)
        for text in ("module old; public fn main(){}",
                     "module old; pub struct Value{public n:i32;} fn main(){}"):
            result=self.envelope(self.invoke("check",self.fixture(text),"--format","json"))
            self.assertEqual(result["diagnostics"][0]["code"],"E0003")
            self.assertIn("'pub'",result["diagnostics"][0]["message"])
        self.reject("module reserved; fn main(){let pub=1;}","E0003")

    def test_module_namespace_and_member_punctuation(self):
        graphics=('module graphics; pub struct Texture{pub width:i32; handle:i32;} '
                  'fn validate(w:i32):i32{return w;} '
                  'pub fn Texture.create(w:i32):Texture{return {width:validate(w),handle:7};} '
                  'pub fn Texture.resize(self:&mut Texture,w:i32){self.width=validate(w);} '
                  'fn Texture.private_handle(self:&Texture):i32{return self.handle;} '
                  'fn secret():i32{return 7;} struct Hidden{pub n:i32;} '
                  'pub fn Hidden.create():Hidden{return {n:0};} pub fn hidden():Hidden{return Hidden.create();}')
        source=self.module_fixture({
            'main.cx':'module app::tools; import graphics; import kit::numeric as n; fn main():i32{var t:graphics::Texture=graphics::Texture.create(20);t.resize(n::value()+kit::numeric::value());return t.width;}',
            'graphics.cx':graphics,
            'kit/numeric.cx':'module kit::numeric; fn private_value():i32{return 21;} pub fn value():i32{return kit::numeric::private_value();}'})
        for mode in ([],['--release']):
            output=source.parent/('namespaces.exe' if os.name=='nt' else 'namespaces')
            self.envelope(self.invoke('build',source,'-o',output,'--format','json',*mode))
            self.assertEqual(subprocess.run([str(output)]).returncode,42)
        for expression in ('graphics::secret()','graphics::Texture.create(1).handle',
                           'graphics::Texture.create(1).private_handle()',
                           'graphics::Hidden.create().n','graphics::hidden().n'):
            source.write_text('module graphics::consumer; import graphics; fn main():i32{return '+expression+';}')
            result=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(result['diagnostics'][0]['code'],'E0111',expression)
        caps=json.loads(self.invoke('capabilities','--format','json').stdout)
        self.assertIn('module_qualification',caps['features'])
        self.assertIn('compiler_format_command',caps['unsupported'])
        self.assertEqual(caps['formatter']['command'],'crux fmt')
        self.assertIn('queries',caps['unsupported'])

    def test_v18_module_syntax_migration_diagnostics(self):
        for text in ('module old.path; fn main(){}',
                     'module old; import old.path; fn main(){}',
                     'module old; struct Texture{} fn Texture::create(){} fn main(){}',
                     'module old; struct Texture{} fn main(){Texture::create();}',
                     'module old; struct Value{n:i32;} fn main(){let value=Value{n:1};let n=value::n;}',
                     'module old; import ::graphics; fn main(){}'):
            result=self.envelope(self.invoke('check',self.fixture(text),'--format','json'))
            self.assertEqual(result['diagnostics'][0]['code'],'E0003',text)
        source=self.module_fixture({'main.cx':'module app; import data; fn main():i32{return data.answer();}',
                                    'data.cx':'module data; pub fn answer():i32{return 42;}'})
        result=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(result['diagnostics'][0]['code'],'E0003')
        self.assertIn("'::'",result['diagnostics'][0]['message'])
        span=result['diagnostics'][0]['primary_span']
        self.assertIn('data.answer',source.read_bytes()[span['start_byte']:span['end_byte']].decode())
        source.write_text('module app; fn main():i32{return undeclared::namespace::answer();}')
        result=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(result['diagnostics'][0]['code'],'E0110')
        source.write_text('module app; import data; fn one(){data::;} fn two(){let x=;}')
        result=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertGreaterEqual(len(result['diagnostics']),2)
        self.assertEqual(result['checks']['types'],'partial')

    def test_future_annotations_are_explicitly_unsupported(self):
        source=self.fixture('module metadata; @json::object @json::member("full_name") struct Item{} fn main(){}')
        result=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(result['status'],'unsupported')
        self.assertEqual(result['diagnostics'][0]['code'],'E0901')
        self.assertIn('annotations',result['diagnostics'][0]['message'])
        self.assertEqual(result['checks']['types'],'not_run')
        caps=json.loads(self.invoke('capabilities','--format','json').stdout)
        self.assertIn('annotations',caps['unsupported'])
        self.assertIn('annotation_generation',caps['unsupported'])

    def test_future_function_expressions_are_explicitly_unsupported(self):
        for expression in ('fn(value:i32):i32{return value*2;}',
                           'fn [move resource](){}'):
            source=self.fixture('module callbacks; struct Resource{} fn main(){let resource=new Resource{};let callback='+expression+';}')
            result=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(result['status'],'unsupported')
            self.assertEqual(result['diagnostics'][0]['code'],'E0901')
            self.assertIn('closures',result['diagnostics'][0]['message'])
            self.assertEqual(result['checks']['ownership'],'not_run')
        caps=json.loads(self.invoke('capabilities','--format','json').stdout)
        self.assertIn('anonymous_functions',caps['unsupported'])
        self.assertIn('closures',caps['unsupported'])

    def test_returned_borrow_execution(self):
        programs = [
            "fn id(x:&i32):&i32{return x;} fn main():i32{var x=40;let r=id(&x);let n=*r;x=2;return n+x;}",
            "fn id(x:&i32):&i32?{return x;} fn main():i32{let x=42;if let r=id(&x){return *r;}return 0;}",
            "fn choose(a:&i32,b:&i32):&i32 from b{return b;} fn main():i32{var a=1;let b=40;let r=choose(&a,&b);a=2;return *r+a;}",
            "struct I{n:i32;} fn I.get(self:&I,other:&i32):&i32{return &self.n;} fn main():i32{let i=I{n:40};var other=1;let r=i.get(&other);other=2;return *r+other;}",
            "struct I{n:i32;} fn I.get(self:&I,other:&i32):&i32 from other{return other;} fn main():i32{var i=I{n:1};let other=40;let r=i.get(&other);i.n=2;return *r+i.n;}",
            "fn id(x:&mut i32):&mut i32{return &mut *x;} fn main():i32{var x=40;let parent=&mut x;let r=id(parent);*r+=1;*parent+=1;return x;}",
            "fn id(x:&mut i32):&mut i32?{return &mut *x;} fn main():i32{var x=40;let parent=&mut x;if let r=id(parent){*r+=1;}*parent+=1;return x;}",
            "fn forward(x:&i32):&i32{return recursive(x,2);} fn recursive(x:&i32,n:i32):&i32{if(n>0){return recursive(x,n-1);}return x;} fn main():i32{let x=42;return *forward(&x);}",
            "struct P{left:i32;right:i32;} fn id(x:&mut i32):&mut i32{return &mut *x;} fn main():i32{var p=P{left:20,right:20};let a=id(&mut p.left);let b=id(&mut p.right);*a+=1;*b+=1;return p.left+p.right;}",
            "fn id(x:&i32):&i32{return x;} fn main():i32{var x=40;let r=id(&x);let alias=r;let n=*alias;x=2;return n+x;}",
            "fn view(x:&mut i32):&i32{return &*x;} fn main():i32{var x=42;let r=view(&mut x);return *r;}",
            "fn id(x:&(i32?)):&(i32?){return x;} fn main():i32{let x:i32?=42;return *id(&x)??0;}",
            "struct I{n:i32;} fn I.get(self:&I):&i32{return &self.n;} fn main():i32{return *(I{n:42}).get();}",
            "fn from(from:&i32):&i32 from from{return from;} fn main():i32{let x=42;return *from(&x);}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module returned; " + body, 42, mode=mode)

    def test_returned_borrow_contract_rejections(self):
        cases = [
            "fn f():&i32{let x=1;return &x;}",
            "fn f(x:&i32):&i32{let local=1;return &local;}",
            "fn f(x:&i32,y:i32):&i32{return &y;}",
            "const n:i32=1;fn f(x:&i32):&i32{return &n;}",
            "fn f(a:&i32,b:&i32):&i32{return a;}",
            "fn f(a:&i32,b:&i32):&i32 from a{return b;}",
            "fn f(a:&i32,b:&i32,flag:bool):&i32 from a{if(flag){return a;}return b;}",
            "fn f(a:&i32):&i32 from missing{return a;}",
            "fn f(a:&i32,n:i32):&i32 from n{return a;}",
            "fn f(a:&i32):i32 from a{return *a;}",
            "fn f(a:&i32):&mut i32{return &mut *a;}",
            "fn f(var a:&i32,b:&i32):&i32 from a{a=b;return a;}",
            "fn id(x:&i32):&i32{return x;}fn f(a:&i32,b:&i32):&i32 from a{return id(b);}",
            "struct I{n:i32;}fn I.get(self:&I,other:&i32):&i32{return other;}",
            "fn id(x:&i32):&i32{return x;}fn main(){var outer=1;var escaped=&outer;{let inner=2;escaped=id(&inner);}let n=*escaped;}",
            "struct I{n:i32;}fn I.get(self:&I):&i32{return &self.n;}fn main(){let r=(I{n:1}).get();let n=*r;}",
        ]
        for body in cases:
            with self.subTest(body=body):
                self.reject("module returned_bad; " + body, "E0204")

    def test_returned_borrow_conflicts_and_dependencies(self):
        cases = [
            "fn id(x:&i32):&i32{return x;}fn main(){var x=1;let r=id(&x);x=2;let n=*r;}",
            "fn id(x:&i32):&i32{return x;}fn main(){var x=1;let r=id(&x);let alias=r;x=2;let n=*alias;}",
            "fn id(x:&mut i32):&mut i32{return &mut *x;}fn main(){var x=1;let parent=&mut x;let r=id(parent);*parent=2;*r=3;}",
            "fn id(x:&i32):&i32{return x;}fn read(x:&i32){}fn main(){var x=1;{defer read(id(&x));x=2;}}",
            "struct P{a:i32;b:i32;}struct I{padding:i32;p:P;}fn get(x:&mut I):&mut P{return &mut x.p;}fn main(){var i=I{padding:0,p:P{a:1,b:2}};let r=get(&mut i);let child=&mut r.a;i.p.a=3;*child=4;}",
            "struct P{a:i32;b:i32;}struct I{padding:i32;p:P;}fn get(x:&I):&P{return &x.p;}fn main(){var i=I{padding:0,p:P{a:1,b:2}};let r=get(&i);let child=&r.a;i.p.a=3;let n=*child;}",
        ]
        for body in cases:
            with self.subTest(body=body):
                self.reject("module returned_conflict; " + body, "E0202")

    def test_returned_borrow_cleanup_and_destructor_effects(self):
        self.reject("module effect;struct D{n:i32;}fn id(x:&mut D):&mut D{return &mut *x;}drop fn D(self:&mut D){let alias=id(self);*alias=D{n:1};}fn main(){}", "E0210")
        self.reject("module effect;struct D{n:i32;}fn id(x:&mut D):&mut D{return &mut *x;}fn replace(x:&mut D){*x=D{n:1};}drop fn D(self:&mut D){replace(id(self));}fn main(){}", "E0210")
        for mode in ("debug", "release"):
            self.resources("struct D{n:i32;} fn get(x:&mut D):&mut i32{return &mut x.n;}drop fn D(self:&mut D){*get(self)+=1;}fn main():i32{let d:D={n:42};return d.n;}", frees=[], drops=["D"], mode=mode)
            self.resources("struct I{n:i32;}fn get(x:&I):&i32{return &x.n;}fn main():i32{let x=new I{n:42};let r=get(&x);return *r;}", frees=[1], mode=mode)

    def test_returned_borrow_modules_and_interface_contracts(self):
        source = self.module_fixture({
            "main.cx": "module app; import api; fn main():i32{let x=40;var y=1;let r=api::get(&x,&y);y=2;return *r+y;}",
            "api.cx": "module api; pub fn get(a:&i32,b:&i32):&i32 from a{return a;}",
        })
        executable = source.parent / ("returned.exe" if os.name == "nt" else "returned")
        def build_metadata():
            result = self.invoke("build", source, "-o", executable, "--format", "json")
            self.assertEqual(result.returncode, 0, self.envelope(result))
            for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json"):
                data = json.loads(path.read_text())
                if data["output"] == str(executable):
                    return next(m["public_interface_fingerprint"] for m in data["modules"] if m["name"] == "api")
            self.fail("missing return contract metadata")
        original = build_metadata()
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
        dependency = source.parent / "api.cx"
        dependency.write_text("module api; pub fn get(renamed:&i32,b:&i32):&i32 from renamed{return renamed;}")
        self.assertEqual(build_metadata(), original)
        source.write_text("module app; import api; fn main():i32{let x=1;let y=42;return *api::get(&x,&y);}")
        dependency.write_text("module api; pub fn get(a:&i32,b:&i32):&i32 from b{return b;}")
        self.assertNotEqual(build_metadata(), original)
        self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
        dependency.write_text("module api; pub fn get(a:&i32):&i32{return a;}")
        source.write_text("module app; import api; fn main():i32{let x=42;return *api::get(&x);}")
        default = build_metadata()
        dependency.write_text(dependency.read_text().replace(":&i32{return", ":&i32 from a{return"))
        self.assertEqual(build_metadata(), default)
        dependency.write_text("module api; pub fn get(a:&i32):&i32{let local=1;return &local;}")
        failure = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual(failure["diagnostics"][0]["code"], "E0204")
        self.assertEqual(Path(failure["diagnostics"][0]["primary_span"]["file"]), dependency)

    def test_returned_borrow_control_flow_and_optional_dependencies(self):
        programs = [
            "fn pick(x:&i32,flag:bool):&i32?{if(flag){return x;}return null;}fn main():i32{var x=40;let r=pick(&x,true);if let n=r{let seen=*n;}x=42;return x;}",
            "fn pick(x:&mut i32,flag:bool):&mut i32?{if(flag){return &mut *x;}return null;}fn main():i32{var x=40;for(var i=0;i<2;i+=1){if let r=pick(&mut x,true){*r+=1;}}return x;}",
            "fn id(x:&i32):&i32{return x;}fn main():i32{var x=40;var y=41;var r=id(&x);r=id(&y);x=42;let seen=*r;return x;}",
            "fn id(x:&i32?):&i32?{return x;}fn main():i32{let x=42;let r:&i32?=&x;if let n=id(r){return *n;}return 0;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module returned_flow; " + body, 42, mode=mode)
        # The optional's loan is live on the non-null path: a may-conflict, E0202 since D109.
        self.reject("module returned_flow;fn pick(x:&i32):&i32?{return x;}fn main(){var x=1;let r=pick(&x);x=2;if let n=r{let seen=*n;}}", "E0202")
        self.reject("module returned_flow;fn pick(x:&i32):&i32?{return x;}fn main(){var x=1;let r=pick(&x);let alias=r;x=2;if let n=alias{let seen=*n;}}", "E0202")

    def test_v20_returned_place_relative_fields(self):
        programs = [
            "struct P{a:i32;b:i32;}struct I{value:P;}fn get(x:&mut I):&mut P{return &mut x.value;}fn main():i32{var i=I{value:P{a:0,b:0}};let r=get(&mut i);let a=&mut r.a;let b=&mut r.b;*a=20;*b=22;return i.value.a+i.value.b;}",
            "struct P{a:i32;b:i32;}struct I{value:P;}fn id(x:&mut i32):&mut i32{return &mut *x;}fn get(x:&mut I):&mut P{return &mut x.value;}fn main():i32{var i=I{value:P{a:0,b:0}};let r=get(&mut i);let a=id(&mut r.a);let b=id(&mut r.b);*a=20;*b=22;return i.value.a+i.value.b;}",
            "struct P{a:i32;b:i32;}fn id(x:&mut P):&mut P{return &mut *x;}fn main():i32{var p=P{a:20,b:20};let parent=&mut p;let r=id(id(parent));r.a+=1;parent.b+=1;return p.a+p.b;}",
        ]
        for body in programs:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module returned_fields; " + body, 42, mode=mode)
        self.reject("module returned_fields;struct P{a:i32;b:i32;}fn id(x:&mut P):&mut P{return &mut *x;}fn main(){var p=P{a:1,b:2};let r=id(&mut p);let a=&mut r.a;let b=&mut r.a;*a=3;*b=4;}", "E0202")
        self.reject("module returned_fields;struct D{n:i32;}fn id(x:&mut D):&mut D{return &mut *x;}drop fn D(self:&mut D){let r=id(self);let s=id(r);*s=D{n:1};}fn main(){}", "E0210")

    def test_package_integrity(self):
        manifest=json.loads((ROOT/"docs/design_manifest.json").read_text())
        supplement=json.loads((ROOT/"docs/design_extensions_manifest.json").read_text())
        amendments={entry.get("original_name",entry["name"]):entry for entry in supplement.get("approved_amendments",[])}
        for entry in manifest["files"]:
            amendment=amendments.get(entry["name"])
            raw=(ROOT/"docs"/(amendment["original_path"] if amendment else entry["name"])).read_bytes()
            self.assertEqual(len(raw),entry["bytes"])
            self.assertEqual(hashlib.sha256(raw).hexdigest(),entry["sha256"])
        for entry in amendments.values():
            raw=(ROOT/"docs"/entry["name"]).read_bytes()
            if entry.get("live"):
                # D399: the live spec is a living document (content guarded by ctest doc-spec-rules +
                # doc-links); only archived records keep hash pins. It must exist and be normative.
                self.assertNotIn("sha256",entry)
                self.assertIn(entry["name"],supplement["normative_order"])
                self.assertGreater(len(raw),0)
            else:
                self.assertEqual(len(raw),entry["bytes"])
                self.assertEqual(hashlib.sha256(raw).hexdigest(),entry["sha256"])
            for note in entry.get("user_amendments", []):
                if "record" in note:
                    raw = (ROOT / "docs" / note["record"]).read_bytes()
                    self.assertEqual(len(raw), note["bytes"])
                    self.assertEqual(hashlib.sha256(raw).hexdigest(), note["sha256"])
        for entry in supplement["files"]:
            raw=(ROOT/"docs"/entry["name"]).read_bytes()
            self.assertEqual(len(raw),entry["bytes"])
            self.assertEqual(hashlib.sha256(raw).hexdigest(),entry["sha256"])
        self.assertEqual(SCHEMA["$id"],"urn:crux:diagnostics:1.0")

    def test_emit_llvm_cache_slot(self):
        # D21: ir/<cgu>.ll exist only for --emit-llvm builds; those never reuse the store (P1c D59),
        # and a default build after one (hit or miss) removes the stale IR.
        source=self.fixture("module emitslot; fn main():i32{return 7;}","emit slot")
        output=source.parent/"emit slot.exe"
        cache=source.parent/"cache"
        timing=source.parent/"timings.json"
        def build(*flags):
            self.envelope(self.invoke("build",source,"-o",output,"--cache-root",cache,"--timings",timing,"--format","json",*flags))
            return json.loads(timing.read_text())["cache_hit"]
        def slot_ir():
            return sorted((cache/"cache").glob("*/ir/*.ll"))
        def manifest():
            return next((cache/"cache").glob("*/manifest")).read_bytes()
        self.assertFalse(build()); self.assertEqual(slot_ir(),[])
        plain=manifest()
        self.assertFalse(build("--emit-llvm")); self.assertEqual(len(slot_ir()),1)
        self.assertIn("define",slot_ir()[0].read_text())
        self.assertFalse(build("--emit-llvm")); self.assertEqual(len(slot_ir()),1)
        self.assertEqual(manifest(),plain)  # --emit-llvm builds never write the manifest
        build(); self.assertEqual(slot_ir(),[])
        self.assertTrue(build()); self.assertEqual(slot_ir(),[])
        self.assertEqual(subprocess.run([str(output)]).returncode,7)

    def test_cache_invalidation(self):
        source=self.fixture("module cache; pub fn f():i32{return 1;} fn main():i32{return f();}","cache with spaces & characters")
        output=source.parent/"program with spaces.exe"
        timing=source.parent/"timings.json"
        def build():
            self.envelope(self.invoke("build",source,"-o",output,"--timings",timing,"--format","json"))
            return json.loads(timing.read_text())
        first=build(); second=build()
        self.assertTrue(second["cache_hit"])
        self.assertNotIn("object_generation",second["milliseconds"])
        # Timings schema 0.2: deterministic work counters (scripts/perf_gate.py gates them exactly).
        for data in (first,second):
            self.assertEqual(data["schema_version"],"0.2")
            self.assertEqual(sorted(data["counters"]),["borrow_work","bytes_hashed","cgus_built","cgus_reused",
                                                       "functions_lowered","instances","ir_instructions","processes_spawned"])
        built,reused=first["counters"],second["counters"]
        self.assertEqual((built["cgus_built"],built["cgus_reused"],reused["cgus_built"],reused["cgus_reused"]),(1,0,0,1))
        # Link only: code generation runs in process, the panic runtime is embedded.
        self.assertEqual(built["processes_spawned"],1)
        self.assertEqual(reused["processes_spawned"],0)
        self.assertEqual((reused["functions_lowered"],reused["ir_instructions"]),(0,0))
        self.assertGreater(built["borrow_work"],0)
        self.assertEqual(reused["borrow_work"],0)  # a no-op hit runs no frontend
        self.assertGreaterEqual(built["functions_lowered"],2)  # f, main (+ the entry point)
        self.assertGreater(built["ir_instructions"],built["functions_lowered"])
        # P1c 15 (D42): a no-op hit runs no frontend: it hashes the recorded sources (keyed
        # digests in the input manifest) and nothing else; a cold build hashes sources +
        # interfaces + IR + the input manifest's source digests.
        self.assertEqual(reused["bytes_hashed"],len(source.read_bytes()))
        self.assertEqual(set(second["milliseconds"]),{"input_manifest"})
        self.assertGreater(built["bytes_hashed"],2*len(source.read_bytes()))
        source.write_text(source.read_text().replace("return 1;","return 2;"))
        self.assertFalse(build()["cache_hit"])
        output.write_bytes(b"invalid executable")
        self.assertFalse(build()["cache_hit"])
        self.assertEqual(subprocess.run([str(output)]).returncode,2)
        self.assertTrue(build()["cache_hit"])
        # P1c 14b (D40): a manifest one byte longer or shorter fails its MAC: a miss that rebuilds
        # and rewrites it, and the next build hits again.
        source.write_text(source.read_text().replace("return 2;","return 3;"))
        self.assertFalse(build()["cache_hit"])
        metadata_path=next(p for p in (WORK/".crux/compiler/cache").glob("*/metadata.json")
                           if json.loads(p.read_text())["output"]==str(output))
        metadata=json.loads(metadata_path.read_text())
        slot=metadata_path.parent
        recorded=(slot/"manifest").read_bytes()
        for damaged in (recorded+b"x",recorded[:-1]):
            (slot/"manifest").write_bytes(damaged)
            self.assertFalse(build()["cache_hit"])
            self.assertEqual(subprocess.run([str(output)]).returncode,3)
            self.assertTrue(build()["cache_hit"])
        # A damaged store object (bytes appended, truncated, one byte flipped) is refused by its
        # size or keyed digest: that CGU alone is rebuilt and the store entry replaced.
        store=slot.parent.parent/"objects"/(metadata["cgus"][0]["key"]+".o")
        good=store.read_bytes()
        # P1c 15 (D42): a no-op never reads the store (the executable it vouches for is
        # re-hashed instead), so a damaged object surfaces only when a CGU path build needs it:
        # the input manifest is removed to force one.
        store.write_bytes(good+b"x")
        self.assertTrue(build()["cache_hit"])
        self.assertEqual(subprocess.run([str(output)]).returncode,3)
        for damaged in (good+b"x",good[:-1],good[:-1]+bytes([good[-1]^1])):
            store.write_bytes(damaged)
            (slot/"input-manifest").unlink()
            data=build()
            self.assertFalse(data["cache_hit"])
            self.assertEqual((data["counters"]["cgus_built"],data["counters"]["cgus_reused"]),(1,0))
            self.assertEqual(store.read_bytes(),good)
            self.assertEqual(subprocess.run([str(output)]).returncode,3)
            self.assertTrue(build()["cache_hit"])
        # check performs no build and does not execute project code.
        before={p:p.stat().st_mtime_ns for p in (WORK/".crux").rglob("*") if p.is_file()}
        self.envelope(self.invoke("check",source,"--format","json"))
        after={p:p.stat().st_mtime_ns for p in (WORK/".crux").rglob("*") if p.is_file()}
        self.assertEqual(before,after)

    def test_cache_security_audit(self):
        """P1c 14c audit (docs/audits/2026-11-19-p1c-cache-security.md): the cache directory is
        untrusted input. Rows: foreign cache (another secret) -> 0 reused; forged executable beside
        a valid manifest -> relinked; interrupted write (CRUX_INTERNAL_CACHE_FAULT=before-manifest)
        -> next build correct; link inputs = cache root + hex names / staging only."""
        import re, shutil, tempfile
        source=self.module_fixture({"main.cx":"module app; import dep; fn main():i32{return dep::v()+1;}",
                                    "dep.cx":"module dep; pub fn v():i32{return 10;}"})
        folder=source.parent
        exe=".exe" if os.name=="nt" else ""
        output=folder/("audit"+exe)
        cache=folder/"cache root"
        timing=folder/"timings.json"
        # Keys live on a native file system (D62 refuses drvfs' 0777 modes under WSL).
        keys=Path(tempfile.mkdtemp(prefix="crux-audit-"))
        self.addCleanup(shutil.rmtree,keys,True)
        def build(secret="a",**extra):
            env={"CRUX_INTERNAL_CACHE_SECRET_FILE":str(keys/secret/"cache-key"),**extra}
            return subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--cache-root",str(cache),
                                   "--timings",str(timing),"--format","json"],cwd=WORK,env=dict(os.environ,**env),
                                  capture_output=True,text=True,encoding="utf-8",timeout=120)
        def built(secret="a",**extra):
            result=build(secret,**extra)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            data=json.loads(timing.read_text())
            return data["cache_hit"],data["counters"]["cgus_built"],data["counters"]["cgus_reused"]
        def run():
            return subprocess.run([str(output)],timeout=10 * SCALE).returncode
        self.assertEqual(built(),(False,2,0)); self.assertEqual(built(),(True,0,2)); self.assertEqual(run(),11)
        # Foreign cache: the same tree built under another secret reuses nothing (keys and the
        # manifest MAC are keyed); the cache then belongs to that secret.
        self.assertEqual(built("b"),(False,2,0)); self.assertEqual(run(),11)
        self.assertEqual(built("a"),(False,2,0)); self.assertEqual(built("a"),(True,0,2))
        # Forged executable beside a valid manifest: every object reused, the exe record differs ->
        # relinked (link only), never run as cached.
        other=self.fixture("module forged; fn main():i32{return 99;}")
        forged=other.parent/("forged"+exe)
        self.envelope(self.invoke("build",other,"-o",forged,"--format","json"))
        shutil.copyfile(forged,output); self.assertEqual(run(),99)
        self.assertEqual(built(),(False,0,2)); self.assertEqual(run(),11)
        self.assertEqual(built(),(True,0,2))
        # Interrupted write: killed after the executable is published, before the manifest. The
        # old manifest stays (it vouches for v1 only); the next build is correct and hits after.
        slot=next(p.parent for p in (cache/"cache").glob("*/manifest"))
        before=(slot/"manifest").read_bytes()
        source.parent.joinpath("dep.cx").write_text("module dep; pub fn v():i32{return 20;}",encoding="utf-8")
        result=build(CRUX_INTERNAL_CACHE_FAULT="before-manifest",CRUX_INTERNAL_LINK_RSP_THRESHOLD="0")
        self.assertEqual(result.returncode,75,result.stdout+result.stderr)
        self.assertEqual((slot/"manifest").read_bytes(),before)
        # Link argv (left in staging by the fault): object inputs are the store's
        # <cache root>/objects/<64 hex>.o or this build's staging, never a path from a cache record.
        rsp=(slot/"staging"/"link.rsp").read_text(encoding="utf-8")
        root=os.path.normcase(str(cache.absolute()))
        store=os.path.normcase(str((cache/"objects").absolute()))
        staging=os.path.normcase(str((slot/"staging").absolute()))
        # Objects under the cache root (system start-up objects such as crt1.o are not).
        inputs=[t for t in (t.replace('\\\\','\\') for t in re.findall(r'"((?:[^"\\]|\\.)*\.o)"',rsp))
                if os.path.normcase(t).startswith(root)]
        self.assertEqual(len(inputs),3,rsp)  # main, dep, panic runtime
        for path in inputs:
            folder_of,name=os.path.split(os.path.normcase(path))
            if folder_of==store:
                self.assertRegex(name,r"^[0-9a-f]{64}\.o$")
            else:
                self.assertEqual(folder_of,staging,path)
        self.assertEqual(sum(os.path.split(os.path.normcase(p))[0]==store for p in inputs),2,inputs)
        # dep's new object is in the store but not in the old manifest: rebuilt, main reused.
        self.assertEqual(built(),(False,1,1)); self.assertEqual(run(),21)
        self.assertEqual(built(),(True,0,2)); self.assertFalse((slot/"staging").exists())

    def test_manifest_over_entry_limit_is_not_written(self):
        """D61: a program of more CGUs than the manifest bound writes no manifest, removes the stale
        one and says so; every build then rebuilds. CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT (test-only,
        lowers the 2^20 bound) puts a 2-CGU program over it."""
        source=self.module_fixture({"main.cx":"module app; import dep; fn main():i32{return dep::v()+1;}",
                                    "dep.cx":"module dep; pub fn v():i32{return 10;}"})
        folder=source.parent
        output=folder/("limit"+(".exe" if os.name=="nt" else ""))
        cache=folder/"cache"
        timing=folder/"timings.json"
        def build(limit=None):
            env=dict(os.environ)
            env.pop("CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT",None)
            if limit is not None:
                env["CRUX_INTERNAL_MANIFEST_ENTRY_LIMIT"]=limit
            result=subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--cache-root",str(cache),
                                   "--timings",str(timing),"--format","json"],cwd=WORK,env=env,
                                  capture_output=True,text=True,encoding="utf-8",timeout=120)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            data=json.loads(timing.read_text())
            return result.stderr,(data["cache_hit"],data["counters"]["cgus_built"],data["counters"]["cgus_reused"])
        self.assertEqual(build()[1],(False,2,0))
        manifests=list((cache/"cache").glob("*/manifest"))
        self.assertEqual(len(manifests),1)
        # Over the bound, after an edit (a relink writes the manifest): the build succeeds, the
        # stale manifest is gone, the note names the bound.
        folder.joinpath("dep.cx").write_text("module dep; pub fn v():i32{return 10+0;}",encoding="utf-8")
        stderr,counts=build("1")
        self.assertEqual(counts,(False,1,1))  # main's object still verifies against the old manifest...
        self.assertFalse(manifests[0].exists())
        self.assertIn("exceed the build cache manifest limit (1)",stderr)
        # ...but with no manifest left, every later build rebuilds every CGU.
        stderr,counts=build("1")
        self.assertEqual(counts,(False,2,0))
        self.assertIn("exceed the build cache manifest limit (1)",stderr)
        self.assertFalse(manifests[0].exists())
        self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,11)

    def test_input_manifest_noop(self):
        """P1c 15 (D42): a build whose recorded inputs (every source read, every probe, negative
        lookups included), context and products are unchanged skips the frontend (stage
        `input_manifest` only), reports every check passed, leaves metadata.json untouched and
        never loads LLVM. Content, not mtimes, decides: an edit with the mtime restored rebuilds, a
        touch does not. A new `.crn` counterpart (E0115) or a new module file shadowing a symbol
        import changes a recorded probe, so it rebuilds."""
        import shutil
        source=self.module_fixture({"main.cx":"module app; import dep; import math::twice; fn main():i32{return dep::v()+twice(1);}",
                                    "dep.cx":"module dep; pub fn v():i32{return 10;}",
                                    "math.cx":"module math; pub fn twice(x:i32):i32{return 2*x;}"})
        folder=source.parent
        exe=".exe" if os.name=="nt" else ""
        output=folder/("noop"+exe)
        timing=folder/"timings.json"
        def build(*extra,cwd=WORK,out=True,env=None):
            command=[str(COMPILER),"build",str(source),"--timings",str(timing),"--format","json",*extra]
            if out:
                command[3:3]=["-o",str(output)]
            return subprocess.run(command,cwd=cwd,capture_output=True,text=True,encoding="utf-8",timeout=120,
                                  env=env)
        def built(*extra,**options):
            result=build(*extra,**options)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            return json.loads(timing.read_text())
        def run(path=output):
            return subprocess.run([str(path)],timeout=10 * SCALE).returncode
        cold=built()
        self.assertFalse(cold["cache_hit"]); self.assertEqual(run(),12)
        noop=built()
        self.assertTrue(noop["cache_hit"]); self.assertFalse(noop["llvm_loaded"])
        self.assertEqual(set(noop["milliseconds"]),{"input_manifest"})
        self.assertEqual(noop["counters"]["functions_lowered"],0)
        self.assertEqual(noop["counters"]["cgus_built"],0)
        self.assertEqual(noop["counters"]["cgus_reused"],cold["counters"]["cgus_built"])
        report=json.loads(build().stdout)
        self.assertEqual(report["status"],"success",report)
        self.assertTrue(all(v=="passed" for v in report["checks"].values()),report)
        # metadata.json untouched by a hit (D42).
        slots=[p for p in (WORK/".crux"/"compiler"/"cache").glob("*/metadata.json")
               if json.loads(p.read_text())["output"]==str(output)]
        self.assertEqual(len(slots),1)
        before=slots[0].stat().st_mtime_ns
        self.assertTrue(built()["cache_hit"])
        self.assertEqual(slots[0].stat().st_mtime_ns,before)
        # Context: a toolchain environment variable the linker reads (LIB) or a test-only limit
        # changes -> not the fast path; the same context again hits.
        # The frontend stack size / thread fault (stack.hpp) shape whether a build passes: context.
        for name,value in (("LIB",os.environ.get("LIB","")+os.pathsep+str(folder)),
                           ("CRUX_INTERNAL_LINK_RSP_THRESHOLD","0"),
                           ("CRUX_INTERNAL_STACK_SIZE","1073741824"),
                           ("CRUX_INTERNAL_STACK_THREAD","fail")):
            env={**os.environ,name:value}
            fast=lambda data:set(data["milliseconds"])=={"input_manifest"}
            self.assertFalse(fast(built(env=env)),name)
            self.assertTrue(fast(built(env=env)),name)
            self.assertFalse(fast(built()),name)
            self.assertTrue(fast(built()),name)
        # Touch only: same bytes -> still the fast path.
        dep=folder/"dep.cx"
        os.utime(dep,None)
        self.assertEqual(set(built()["milliseconds"]),{"input_manifest"})
        # Edit, mtime restored: content decides -> rebuilt.
        stamp=dep.stat()
        dep.write_text("module dep; pub fn v():i32{return 20;}",encoding="utf-8")
        os.utime(dep,ns=(stamp.st_atime_ns,stamp.st_mtime_ns))
        edited=built()
        self.assertFalse(edited["cache_hit"]); self.assertIn("load_modules",edited["milliseconds"])
        self.assertEqual(run(),22)
        self.assertTrue(built()["cache_hit"])
        # A new legacy counterpart of an imported module: the recorded negative probe changes ->
        # the frontend runs and reports E0115.
        counterpart=folder/"dep.crn"
        counterpart.write_text("module dep; pub fn v():i32{return 30;}",encoding="utf-8")
        result=build()
        self.assertEqual(result.returncode,1,result.stdout)
        self.assertIn("E0115",result.stdout)
        counterpart.unlink()
        self.assertTrue(built()["cache_hit"])
        # A new module file that shadows the symbol import `math::twice`: not a stale hit.
        shadow=folder/"math"/"twice.cx"
        shadow.parent.mkdir()
        shadow.write_text("module math::twice; pub fn other():i32{return 0;}",encoding="utf-8")
        result=build()
        self.assertNotEqual(result.returncode,0,result.stdout)
        shutil.rmtree(shadow.parent)
        self.assertTrue(built()["cache_hit"]); self.assertEqual(run(),22)
        # The default output (no -o): recorded in the manifest, hit from the same directory.
        self.assertFalse(built(cwd=folder,out=False)["cache_hit"])
        default=folder/".crux"/"build"/("app"+exe)
        self.assertEqual(run(default),22)
        self.assertTrue(built(cwd=folder,out=False)["cache_hit"])
        # `run` takes the fast path too.
        ran=subprocess.run([str(COMPILER),"run",str(source),"-o",str(output),"--timings",str(timing)],
                           cwd=WORK,timeout=120,capture_output=True)
        self.assertEqual(ran.returncode,22)
        self.assertEqual(set(json.loads(timing.read_text())["milliseconds"]),{"input_manifest"})

    def test_missing_toolchain_is_reported_after_the_frontend(self):
        """A missing LLVM library or linker is E9000 after the frontend (D69), never masked by the
        no-op fast path (D68), and the build output says which one. CRUX_INTERNAL_MISSING_TOOL
        (test-only) reports the configured tool missing."""
        source=self.fixture("module missingtool; fn main():i32{return 4;}","missingtool")
        output=source.parent/"missingtool.exe"
        def build(missing):
            env={**os.environ,"CRUX_INTERNAL_MISSING_TOOL":missing} if missing else None
            return subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--format","json"],
                                  cwd=WORK,env=env,capture_output=True,text=True,timeout=120)
        self.assertEqual(build(None).returncode,0)
        for missing,message in (("llvm","configured LLVM library is missing; reconfigure Crux with LLVM "),
                                ("linker","configured linker is missing; reconfigure the compiler")):
            result=build(missing)
            self.assertEqual(result.returncode,1,result.stdout+result.stderr)
            report=json.loads(result.stdout)
            self.assertEqual(report["checks"]["ownership"],"passed",report)
            diagnostic=report["diagnostics"][0]
            self.assertEqual(diagnostic["code"],"E9000",diagnostic)
            self.assertTrue(diagnostic["message"].startswith(message),diagnostic)
        # The fast path is back once the tool is.
        self.assertEqual(build(None).returncode,0)

    def test_noop_build_does_not_load_llvm(self):
        """A cache hit never maps the LLVM library (fast-builds P1b D19); timings report it."""
        source=self.fixture("module noload; fn main():i32{return 3;}","noload")
        output=source.parent/"noload.exe"
        timing=source.parent/"timings.json"
        def build():
            self.envelope(self.invoke("build",source,"-o",output,"--timings",timing,"--format","json"))
            return json.loads(timing.read_text())
        first,second=build(),build()
        self.assertIn("llvm_loaded",first)
        # The cold build generates code in process (P1b 11a): it maps the library.
        self.assertTrue(first["llvm_loaded"])
        self.assertIn("llvm_loaded",second)
        self.assertTrue(second["cache_hit"])
        self.assertFalse(second["llvm_loaded"])

    def test_sink_check_stage_runs_only_when_asked(self):
        """CRUX_INTERNAL_SINK_CHECK=1 (fast-builds P1b 10b) adds the `sink_check` stage on a
        cache miss (LlvmSink vs TextSink, D22); any other value or none never runs it."""
        source=self.fixture("module sinkhook; fn main():i32{return 3;}","sinkhook")
        output=source.parent/"sinkhook.exe"
        timing=source.parent/"timings.json"
        base={k:v for k,v in os.environ.items() if k!="CRUX_INTERNAL_SINK_CHECK"}
        builds=iter(range(10,20))
        def build(value):
            env=dict(base)
            if value is not None:
                env["CRUX_INTERNAL_SINK_CHECK"]=value
            # A new exit code per build: always a cache miss, so the stage gets its chance.
            source.write_text(f"module sinkhook; fn main():i32{{return {next(builds)};}}")
            completed=subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--timings",
                                      str(timing),"--format","json"],cwd=WORK,env=env,
                                     capture_output=True,text=True,timeout=120)
            self.assertEqual(completed.returncode,0,completed.stdout+completed.stderr)
            return json.loads(timing.read_text())
        checked=build("1")
        self.assertIn("sink_check",checked["milliseconds"])
        self.assertTrue(checked["llvm_loaded"])
        for value in (None,"0","yes"):
            self.assertNotIn("sink_check",build(value)["milliseconds"],value)

    def test_sink_check_mismatch_is_internal_error(self):
        """The sink check's fail path (fast-builds P1b 10b, D22): when the text side differs from
        the LlvmSink module the build fails with E9000. `sink-mismatch` (CRUX_INTERNAL_IR_FAULT)
        alters only the compared text, so this fails if the gate stops failing; without the
        check on, the same fault changes nothing."""
        source=self.fixture("module sinkfail; fn main():i32{return 42;}","sinkfail")
        output=source.parent/"sinkfail.exe"
        def build(check):
            env={k:v for k,v in os.environ.items() if k not in ("CRUX_INTERNAL_SINK_CHECK","CRUX_INTERNAL_IR_FAULT")}
            env["CRUX_INTERNAL_IR_FAULT"]="sink-mismatch"
            if check:
                env["CRUX_INTERNAL_SINK_CHECK"]="1"
            return subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--format","json"],
                                  cwd=WORK,env=env,capture_output=True,text=True,timeout=120)
        result=build(True)
        self.assertEqual(result.returncode,1,result.stdout+result.stderr)
        diagnostic=json.loads(result.stdout)["diagnostics"][0]
        self.assertEqual(diagnostic["code"],"E9000",diagnostic)
        message=diagnostic["message"]
        self.assertTrue(message.startswith("internal compiler error: IR sinks disagree: "),message)
        self.assertTrue(message.endswith("; please report"),message)
        self.assertNotIn("known W1b",message)
        # Not a verdict on the written IR: with the check off the fault is inert.
        result=build(False)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        self.assertEqual(subprocess.run([str(output)]).returncode,42)

    def test_sink_check_quotes_generic_named_types(self):
        """H2.6b: a generic instance names its IR struct `crux_user_Holder<Pair<u8, i32>>`; the text
        sink must print it quoted (`%"..."`) or the sink check's parse fails (E9000). Nested args,
        a space after the comma and a generic enum with a destructor; debug + release."""
        body=("module sinkgen; struct Pair<A, B> { a: A; b: B; } struct Holder<T> { inner: T; }\n"
              "enum Opt<T> { some { v: T }, none } drop fn Opt(self: &mut Self) {}\n"
              "fn main(): i32 { let h = Holder<Pair<u8, i32>> { inner: Pair<u8, i32> { a: 2, b: 40 } };"
              " let o = Opt<i32>.some { v: 0 }; let n = Opt<Holder<u8>>.none;"
              " return (h.inner.a as i32) + h.inner.b; }\n")
        source=self.fixture(body,"sinkgen")
        output=source.parent/("sinkgen.exe" if os.name=="nt" else "sinkgen")
        env=dict(os.environ)
        env["CRUX_INTERNAL_SINK_CHECK"]="1"
        for mode in ([],["--release"]):
            with self.subTest(mode=mode):
                completed=subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--format","json",*mode],
                                         cwd=WORK,env=env,capture_output=True,text=True,timeout=120)
                self.assertEqual(completed.returncode,0,completed.stdout+completed.stderr)
                self.assertEqual(subprocess.run([str(output)]).returncode,42)

    def test_cache_links_are_refused(self):
        """A checkout may ship `.crux` (or anything below it) as a link: cruxc must refuse it with
        E9000 instead of emptying staging or renaming artifacts through it, and the link target
        stays byte for byte unchanged. Windows plants both a junction (always allowed) and a
        directory symlink (when the privilege is held)."""
        import shutil
        text="module guard; fn main():i32{return 0;}"
        exe=".exe" if os.name=="nt" else ""
        kinds=("junction","symlink") if os.name=="nt" else ("symlink",)
        def plant(link,target,kind):
            if kind=="junction":
                subprocess.run(["cmd","/d","/c","mklink","/J",str(link),str(target)],check=True,capture_output=True)
                return
            try:
                os.symlink(target,link,target_is_directory=True)
            except OSError as error:
                if os.name!="nt":
                    raise
                self.skipTest("no symlink privilege: %s"%error)
        def unlink(link):
            # A junction is removed as a directory entry, never through its target.
            os.rmdir(link) if os.name=="nt" and not link.is_symlink() else link.unlink()
        def files(root):
            return {p.relative_to(root).as_posix():p.read_bytes() for p in root.rglob("*") if p.is_file()}
        def build(tree,*extra):
            result=subprocess.run([str(COMPILER),"build","main.cx",*map(str,extra),"--format","json"],cwd=tree,
                                  capture_output=True,text=True,encoding="utf-8",timeout=120)
            data=json.loads(result.stdout);validate(data,SCHEMA)
            return result.returncode,data
        def refused(result):
            code,data=result
            self.assertEqual(code,1,data)
            self.assertEqual(data["diagnostics"][0]["code"],"E9000",data)
            self.assertIn("symbolic link or junction",data["diagnostics"][0]["message"])
        def setup(name):
            tree=self.fixture(text,"link guard "+name).parent
            self.assertEqual(build(tree,"-o","out"+exe)[0],0)
            slots=list((tree/".crux/compiler/cache").iterdir())
            self.assertEqual(len(slots),1,slots)
            # Victim holds a sentinel at every depth a link could land the cache slot on.
            victim=RUN/("victim "+name);victim.mkdir()
            fp=slots[0].name
            for rel in ("s","staging/s",fp+"/staging/s","cache/"+fp+"/staging/s","compiler/cache/"+fp+"/staging/s",
                        "build/s"):
                (victim/rel).parent.mkdir(parents=True,exist_ok=True);(victim/rel).write_bytes(b"victim "+rel.encode())
            return tree,fp,victim
        cases=[(".crux",["-o","out"+exe]),(".crux",[]),(".crux/compiler",["-o","out"+exe]),
               (".crux/compiler/cache/{fp}",["-o","out"+exe]),(".crux/compiler/cache/{fp}/staging",["-o","out"+exe]),
               # P1c 14b/14c: the shared object store is written (put renames into it) the same way.
               (".crux/compiler/objects",["-o","out"+exe])]
        for (at,extra),kind in [(case,kind) for case in cases for kind in kinds]:
            with self.subTest(link=at,default_output=not extra,kind=kind):
                tree,fp,victim=setup(at.replace("/","_").replace("{fp}","fp")+("_default" if not extra else "")+"_"+kind)
                link=tree/at.format(fp=fp)
                if link.exists():
                    shutil.rmtree(link)
                plant(link,victim,kind)
                before=files(victim)
                result=build(tree,*extra)
                self.assertEqual(files(victim),before)
                refused(result)
                unlink(link)
        # P1c 15 (D42): the no-op fast path refuses links too. The real default output directory /
        # cache slot is moved behind a link (its content intact, so the input manifest would vouch
        # for it): refused, never a hit read or run through the link.
        for at,extra in ((".crux/build",[]),(".crux/compiler/cache/{fp}",["-o","out"+exe])):
            with self.subTest(link=at+" (no-op)",kind=kinds[0]):
                tree=self.fixture(text,"link guard noop "+at.replace("/","_").replace("{fp}","fp")).parent
                self.assertEqual(build(tree,*extra)[0],0)
                fp=next((tree/".crux/compiler/cache").iterdir()).name
                link=tree/at.format(fp=fp)
                moved=RUN/("victim noop "+link.name)
                shutil.move(str(link),str(moved))
                plant(link,moved,kinds[0])
                before=files(moved)
                result=build(tree,*extra)
                self.assertEqual(files(moved),before)
                refused(result)
                unlink(link)
        # An absolute (user-chosen) cache root is checked from its own last component down.
        for kind in kinds:
            with self.subTest(link="--cache-root",kind=kind):
                tree,fp,victim=setup("explicit_root_"+kind)
                root=tree/"linked root";plant(root,victim,kind)
                before=files(victim)
                result=build(tree,"-o","out"+exe,"--cache-root",root)
                self.assertEqual(files(victim),before)
                refused(result)
                unlink(root)
        # Links inside real cache directories are never followed: a planted file link is a miss
        # replaced by a real file, a link left inside staging is removed as an entry.
        with self.subTest(link="entries inside the slot",kind=kinds[0]):
            tree,fp,victim=setup("inner_entries")
            slot=tree/".crux/compiler/cache"/fp
            (slot/"manifest").unlink()
            try:
                os.symlink(victim/"s",slot/"manifest")
            except OSError:
                if os.name!="nt":
                    raise
                (slot/"manifest").write_bytes(b"stale")  # no file symlink without the privilege
            (slot/"staging").mkdir(exist_ok=True);plant(slot/"staging"/"escape",victim,kinds[0])
            before=files(victim)
            code,data=build(tree,"-o","out"+exe)
            self.assertEqual(files(victim),before)
            self.assertEqual(code,0,data)
            self.assertFalse((slot/"manifest").is_symlink())
            self.assertFalse((slot/"staging").exists())
        # File links at the predictable sibling names the slot writes (`<record>.staged`) and at
        # the output lock: never written through, and a dangling lock link creates nothing at its
        # target (POSIX refuses it, Windows locks the link itself).
        with self.subTest(link="staged record and lock names"):
            tree,fp,victim=setup("staged_names")
            slot=tree/".crux/compiler/cache"/fp
            source=tree/"main.cx";source.write_text(text.replace("return 0","return 3"))  # force a rebuild
            lock=tree/(".out"+exe+".crux-lock");lock.unlink()
            try:
                for record in ("manifest","metadata.json"):
                    os.symlink(victim/"s",slot/(record+".staged"))
                os.symlink(victim/"lock target",lock)
            except OSError as error:
                if os.name!="nt":
                    raise
                self.skipTest("no symlink privilege: %s"%error)
            before=files(victim)
            code,data=build(tree,"-o","out"+exe)
            self.assertEqual(files(victim),before)
            self.assertFalse(os.path.lexists(victim/"lock target"))
            if os.name=="nt":
                self.assertEqual(code,0,data)
                for record in ("manifest","metadata.json"):
                    self.assertFalse((slot/record).is_symlink())
                    self.assertFalse(os.path.lexists(slot/(record+".staged")))
            else:
                self.assertEqual(code,1,data)
                self.assertIn("symbolic link",data["diagnostics"][0]["message"])
                lock.unlink()
                code,data=build(tree,"-o","out"+exe)
                self.assertEqual(files(victim),before)
                self.assertEqual(code,0,data)
                for record in ("manifest","metadata.json"):
                    self.assertFalse((slot/record).is_symlink())
                    self.assertFalse(os.path.lexists(slot/(record+".staged")))

    def test_embedded_runtime(self):
        """The panic runtime is precompiled into cruxc: no runtime compile, slot or C headers."""
        source=self.fixture("module embedded_runtime; fn main():i32{return 42;}","embedded runtime $ with spaces")
        output=source.parent/("program.exe" if os.name=="nt" else "program")
        timing=source.parent/"timings.json"
        # A private cache root keeps the cold build cold regardless of earlier tests.
        cache_root=source.parent/"cache root"
        # Leftovers of the old shared runtime cache (crux-runtime-3) are never read: a damaged
        # slot object would fail the link if it were.
        stale=cache_root/"runtime"/("0"*32)
        stale.mkdir(parents=True)
        (stale/"panic.o").write_bytes(b"damaged runtime")
        (stale/"runtime-inputs").write_text("crux-runtime-3\n")
        # C header search overrides cannot matter: nothing is compiled from C at build time.
        poisoned=source.parent/"poisoned include"
        poisoned.mkdir()
        for header in ("stdio.h","stdlib.h","stdint.h","stddef.h"):
            (poisoned/header).write_text("#error poisoned header\n")
        env=dict(os.environ);env["CPATH"]=env["C_INCLUDE_PATH"]=env["INCLUDE"]=str(poisoned)
        def build(*extra,target=output,expected=42):
            result=subprocess.run([str(COMPILER),"build",str(source),"-o",str(target),"--timings",str(timing),"--cache-root",str(cache_root),"--format","json",*extra],cwd=WORK,env=env,capture_output=True,text=True,timeout=60 * SCALE)
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(subprocess.run([str(target)],capture_output=True).returncode,expected)
            data=json.loads(timing.read_text())
            self.assertNotIn("runtime_compilation",data["milliseconds"])
            self.assertNotIn("runtime_cache_validation",data["milliseconds"])
            self.assertNotIn("runtime_cache_hit",data)
            return data
        cold=build()
        self.assertFalse(cold["cache_hit"])
        self.assertEqual(cold["counters"]["processes_spawned"],1)  # link only (in-process codegen)
        self.assertIn("link",cold["milliseconds"])
        self.assertTrue(build()["cache_hit"])
        self.assertEqual((stale/"panic.o").read_bytes(),b"damaged runtime")
        self.assertEqual(sorted(p.name for p in (cache_root/"runtime").iterdir()),[stale.name])
        # Every embedded variant (O0/O2 x resource tracing) links and runs; a panic reaches the
        # runtime's handler (exit status and message from runtime/panic.c).
        build("--release",target=source.parent/("release.exe" if os.name=="nt" else "release"))
        traced=source.parent/("traced.exe" if os.name=="nt" else "traced")
        for extra in ((),("--release",)):
            build("--trace-resources",*extra,target=traced)
        source.write_text("module embedded_runtime; fn main():i32{var x:i32=2147483647;x=x+1;return x;}")
        for extra in ((),("--release",)):
            result=subprocess.run([str(COMPILER),"build",str(source),"-o",str(output),"--cache-root",str(cache_root),"--format","json",*extra],cwd=WORK,env=env,capture_output=True,text=True,timeout=60 * SCALE)
            self.assertEqual(result.returncode,0,self.envelope(result))
            run=subprocess.run([str(output)],capture_output=True,text=True,timeout=10 * SCALE)
            self.assertNotEqual(run.returncode,0)
            self.assertIn("P0001",run.stderr)
        # Analysis-only profiles never need an embedded runtime: check passes, build is refused
        # before any runtime lookup.
        for target in json.loads(self.invoke("capabilities","--format","json").stdout)["targets"]:
            if target["code_generation"]=="host_only":continue
            name=target["name"]
            self.envelope(self.invoke("check",source,"--target",name,"--format","json"))
            refused=self.invoke("build",source,"--target",name,"--format","json")
            self.assertNotEqual(refused.returncode,0)
            self.assertIn("E0901",refused.stdout)

    def test_concurrent_builds(self):
        """Simultaneous builds must serialize per output and never record a stale binary."""
        source=self.fixture("module racing; fn main():i32{return 1;}","concurrent builds")
        suffix=".exe" if os.name=="nt" else ""
        shared=source.parent/("shared"+suffix)
        cache_root=source.parent/"cache"
        def start(target):
            return subprocess.Popen([str(COMPILER),"build",str(source),"-o",str(target),"--cache-root",str(cache_root),"--format","json"],
                                    cwd=WORK,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        def finish(process):
            out,err=process.communicate(timeout=60 * SCALE)
            self.assertEqual(process.returncode,0,out+err)
        def rewrite(text):
            # Replace, never truncate in place: a build still reading the old source must see a
            # whole file, not the empty one write_text leaves between truncate and write.
            staged=source.with_suffix(".staged")
            staged.write_text(text)
            os.replace(staged,source)
        for round in range(8):
            # Same source path and output, different content: the cache directory, key and
            # output are contended; the final cached result must match the final source.
            first,second=10+2*round,11+2*round
            rewrite(f"module racing; fn main():i32{{return {first};}}")
            a=start(shared)
            time.sleep(0.05*(round%4))
            rewrite(f"module racing; fn main():i32{{return {second};}}")
            b=start(shared)
            finish(a);finish(b)
            self.envelope(self.invoke("build",source,"-o",shared,"--cache-root",cache_root,"--format","json"))
            self.assertEqual(subprocess.run([str(shared)],timeout=10 * SCALE).returncode,second,f"round {round}")
            # Same content, distinct outputs: concurrent cold builds share the cache root. Each
            # links the embedded runtime from its own staging directory; the published panic.o
            # copies are never read back, so damaging them (later rounds) changes nothing.
            if round:
                copies=list((cache_root/"cache").glob("*/panic.o"))
                self.assertTrue(copies)
                for copy in copies:
                    copy.write_bytes(b"damaged runtime")
            outputs=[source.parent/f"copy{round}_{i}{suffix}" for i in range(3)]
            for process in [start(target) for target in outputs]:
                finish(process)
            for target in outputs:
                self.assertEqual(subprocess.run([str(target)],timeout=10 * SCALE).returncode,second,f"round {round}")

    def test_cross_root_builds_share_output_lock(self):
        """Builds with different cache roots writing one output must never cache each other's binary."""
        folder=self.fixture("module unused; fn main(){}","cross root").parent
        suffix=".exe" if os.name=="nt" else ""
        shared=folder/("shared"+suffix)
        a_source,b_source=folder/"a.cx",folder/"b.cx"
        b_source.write_text("module b; fn main():i32{return 2;}",encoding="utf-8")
        def build(source,root):
            return subprocess.Popen([str(COMPILER),"build",str(source),"-o",str(shared),"--cache-root",str(folder/root),"--format","json"],
                                    cwd=WORK,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        def finish(process):
            out,err=process.communicate(timeout=60 * SCALE)
            self.assertEqual(process.returncode,0,out+err)
        for round in range(12):
            expected=10+round
            a_source.write_text(f"module a; fn main():i32{{return {expected};}}",encoding="utf-8")
            first,second=build(a_source,"ra"),build(b_source,"rb")
            if round%2:
                first,second=second,first
            finish(first);finish(second)
            # Whatever won the race, each root's next build must yield its own program.
            finish(build(a_source,"ra"))
            self.assertEqual(subprocess.run([str(shared)],timeout=10 * SCALE).returncode,expected,f"round {round}: root ra")
            finish(build(b_source,"rb"))
            self.assertEqual(subprocess.run([str(shared)],timeout=10 * SCALE).returncode,2,f"round {round}: root rb")

    def test_staged_output_names_are_unique(self):
        """D507: the fixed staging name (exe or PDB) held by a foreign entry falls back to a
        per-process name and leaves the entry alone; a stale regular file there is removed."""
        suffix=".exe" if os.name=="nt" else ""
        prefix=".program"+suffix+".crux-staged"
        def build(name):
            source=self.fixture("module staged; fn main():i32{return 7;}",name)
            return source,source.parent/("program"+suffix)
        def run(source,output):
            result=self.invoke("build",source,"-o",output,"--cache-root",source.parent/"cache","--format","json")
            self.envelope(result)
            self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,7)
            return result
        # A non-empty directory at the staged exe name, then at the staged PDB name (a hostile
        # entry, or another tool's): kept, the build links elsewhere and says why.
        for label,staged in (("exe",prefix+"-link"+suffix),("pdb",prefix+"-link.pdb")):
            with self.subTest(blocker=label):
                source,output=build(f"staged names {label}")
                blocker=source.parent/staged
                blocker.mkdir()
                (blocker/"keep").write_text("x")
                result=run(source,output)
                self.assertTrue((blocker/"keep").is_file())
                self.assertIn("not reproducible",result.stderr)
                self.assertEqual(sorted(p.name for p in source.parent.glob(prefix+"*")),[blocker.name])
        # A link at the staged exe name: neither it nor its target is touched.
        with self.subTest(blocker="symlink"):
            source,output=build("staged names link")
            target=source.parent/"target.txt"
            target.write_text("keep")
            link=source.parent/(prefix+"-link"+suffix)
            try:
                os.symlink(target,link)
            except (OSError,NotImplementedError) as error:
                self.skipTest(f"cannot create a symlink here ({error})")
            result=run(source,output)
            self.assertTrue(link.is_symlink())
            self.assertEqual(target.read_text(),"keep")
            self.assertIn("not reproducible",result.stderr)
            self.assertEqual(sorted(p.name for p in source.parent.glob(prefix+"*")),[link.name])
        # Stale regular files at both fixed names (a killed build's): removed, fixed name used.
        with self.subTest(blocker="stale"):
            source,output=build("staged names stale")
            for staged in (prefix+"-link"+suffix,prefix+"-link.pdb"):
                (source.parent/staged).write_text("stale")
            result=run(source,output)
            self.assertNotIn("not reproducible",result.stderr)
            self.assertEqual(sorted(p.name for p in source.parent.glob(prefix+"*")),[])

    def test_staged_pdb_never_names_a_neighbour(self):
        """The staged PDB name is the staged prefix + `.pdb`: an output without an extension
        must not stage (and so delete) `.<stem>.pdb`, a file the build does not own."""
        for name in ("prog","prog.exe"):
            with self.subTest(output=name):
                source=self.fixture("module neighbour; fn main():i32{return 4;}",f"pdb neighbour {name}")
                sentinels=[source.parent/n for n in (".prog.pdb",".prog.exe.pdb")]
                for sentinel in sentinels:
                    sentinel.write_text("user")
                self.envelope(self.invoke("build",source,"-o",source.parent/name,"--cache-root",
                                          source.parent/"cache","--debug=full","--format","json"))
                for sentinel in sentinels:
                    self.assertTrue(sentinel.is_file(),f"{sentinel.name} deleted by -o {name}")
                    self.assertEqual(sentinel.read_text(),"user")

    @unittest.skipUnless(os.name=="nt","the PDB + /Brepro GUID are Windows-only (ELF: H1.3a test)")
    def test_windows_debug_build_is_reproducible(self):
        """D507: two cold debug builds of one output give byte-identical exe + PDB (same RSDS GUID)."""
        source=self.fixture("module repro; fn main():i32{return 3;}","repro debug")
        output=source.parent/"program.exe";pdb=source.parent/"program.pdb";cache=source.parent/"cache"
        runs=[]
        for _ in range(2):
            shutil.rmtree(cache,ignore_errors=True)
            for path in (output,pdb):
                path.unlink(missing_ok=True)
            self.envelope(self.invoke("build",source,"-o",output,"--cache-root",cache,"--debug=full","--format","json"))
            image=output.read_bytes()
            at=image.find(b"RSDS")
            self.assertGreater(at,0,"executable has no CodeView RSDS record")
            runs.append((image[at+4:at+20],hashlib.sha256(image).hexdigest(),hashlib.sha256(pdb.read_bytes()).hexdigest()))
        self.assertEqual(runs[0][0],runs[1][0],"RSDS PDB GUID differs between builds")
        self.assertEqual(runs[0],runs[1],"exe / PDB bytes differ between builds")
        self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,3)
        self.assertEqual(list(source.parent.glob(".program.exe.crux-staged*")),[])

    def test_lock_wait_is_reported(self):
        """A build blocked on another holder's output lock says what it waits for."""
        source=self.fixture("module waiting; fn main():i32{return 5;}","lock wait")
        output=source.parent/("program.exe" if os.name=="nt" else "program")
        lock=source.parent/("."+output.name+".crux-lock")
        holder=open(lock,"a+b")
        try:
            if os.name=="nt":
                import msvcrt
                holder.seek(0)
                msvcrt.locking(holder.fileno(),msvcrt.LK_NBLCK,1)
            else:
                import fcntl
                fcntl.flock(holder.fileno(),fcntl.LOCK_EX)
            build=subprocess.Popen([str(COMPILER),"build",str(source),"-o",str(output),"--cache-root",
                                    str(source.parent/"cache"),"--format","json"],
                                   stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
            # Event-driven: hold the lock until the notice appears (or a generous timeout), so a
            # slow start under parallel tests cannot release it before the 2 s notice is due.
            lines=[];noticed=threading.Event()
            def drain():
                for line in build.stderr:
                    lines.append(line)
                    if "waiting for lock" in line: noticed.set()
            reader=threading.Thread(target=drain,daemon=True);reader.start()
            noticed.wait(60 * SCALE)
            self.assertIsNone(build.poll(),"the build must wait for the held lock")
        finally:
            if os.name=="nt":
                holder.seek(0)
                msvcrt.locking(holder.fileno(),msvcrt.LK_UNLCK,1)
            holder.close()
        stdout=build.stdout.read();build.wait(timeout=120 * SCALE);reader.join(timeout=10 * SCALE)
        stderr="".join(lines)
        self.assertEqual(json.loads(stdout)["status"],"success",stdout)
        self.assertIn("waiting for lock",stderr)
        self.assertIn(lock.name,stderr)
        self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,5)

    @unittest.skipUnless(os.name=="nt","Windows refuses to replace a file held open")
    def test_publish_waits_for_brief_output_holds(self):
        """An output held open briefly (a just-exited program, an antivirus scan) is replaced."""
        source=self.fixture("module held; fn main():i32{return 3;}","held output")
        output=source.parent/"program.exe"
        cache=source.parent/"cache"
        self.envelope(self.invoke("build",source,"-o",output,"--cache-root",cache,"--format","json"))
        source.write_text(source.read_text().replace("return 3;","return 4;"))
        # Python opens files without delete sharing, which blocks a rename over the output.
        holder=open(output,"rb")
        release=threading.Timer(1.0,holder.close)
        release.start()
        try:
            data=self.envelope(self.invoke("build",source,"-o",output,"--cache-root",cache,"--format","json"))
            self.assertEqual(data["status"],"success",data)
        finally:
            release.join()
            holder.close()
        self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,4)

    def test_public_interface_metadata(self):
        source=self.fixture("module api; pub const answer:i32=1+1; fn hidden():i32{return 0;} fn main():i32{return answer;}")
        output=source.parent/"metadata.exe"
        def interface():
            self.envelope(self.invoke("build",source,"-o",output,"--format","json"))
            matches=[json.loads(p.read_text()) for p in (WORK/".crux/compiler/cache").glob("*/metadata.json")]
            return next(m["public_interface_fingerprint"] for m in matches if m["output"]==str(output))
        original=interface()
        source.write_text(source.read_text().replace("return 0;","return 1;"))
        self.assertEqual(interface(),original)
        source.write_text(source.read_text().replace("answer:i32=1+1","answer:i32=1+2"))
        self.assertNotEqual(interface(),original)

    def test_parenthesized_comparisons(self):
        text="module grouped; fn main():i32 { if ((1<2)==true) { return 7; } return 0; }"
        self.native(text,7)
        self.reject("module floats; fn main(){let x=1e+;}","E0003")

    def test_entry_contract(self):
        for text in ("module entry; fn main(x:i32){}", "module entry; fn main():u32{return 1;}", "module entry; fn helper(){}"):
            source=self.fixture(text)
            data=self.envelope(self.invoke("build",source,"--format","json"))
            self.assertIn("E0107",[d["code"] for d in data["diagnostics"]])

    @unittest.skipUnless(os.name=="nt","Windows SDK environment regression")
    def test_build_without_developer_environment(self):
        source=self.fixture("module ordinary_shell; fn main():i32{return 9;}")
        executable=source.parent/"ordinary.exe"
        env={key:value for key,value in os.environ.items() if key.upper() not in {"INCLUDE","LIB","LIBPATH","VCTOOLSINSTALLDIR","VCINSTALLDIR","WINDOWSSDKDIR"}}
        result=subprocess.run([str(COMPILER),"build",str(source),"-o",str(executable),"--format","json"],cwd=WORK,env=env,capture_output=True,text=True,timeout=30 * SCALE)
        self.envelope(result)
        self.assertEqual(result.returncode,0,result.stderr)
        self.assertEqual(subprocess.run([str(executable)]).returncode,9)

    def test_interface_metadata(self):
        source=self.fixture("module metadata; pub const answer:i32=1+1; fn hidden():i32{return 0;} fn main():i32{return answer;}")
        output=source.parent/"metadata.exe"
        def build():
            self.envelope(self.invoke("build",source,"-o",output,"--format","json"))
            for path in (WORK/".crux/compiler/cache").glob("*/metadata.json"):
                data=json.loads(path.read_text())
                if data["output"]==str(output): return data
            self.fail("missing build metadata")
        original=build()
        source.write_text(source.read_text().replace("return 0;","return 1;"))
        private=build()
        self.assertEqual(original["public_interface_fingerprint"],private["public_interface_fingerprint"])
        self.assertNotEqual(original["source_fingerprint"],private["source_fingerprint"])
        source.write_text(source.read_text().replace("=1+1;","=1+2;"))
        public=build()
        self.assertNotEqual(private["public_interface_fingerprint"],public["public_interface_fingerprint"])

    def module_fixture(self, files):
        source=self.fixture(files["main.cx"])
        for name,text in files.items():
            path=source.parent/name
            path.parent.mkdir(parents=True,exist_ok=True)
            path.write_text(text,encoding="utf-8")
        return source

    def import_program(self, files, exit_code=42):
        source=self.module_fixture(files)
        for mode in ([],['--release']):
            output=source.parent/('imports.exe' if os.name=='nt' else 'imports')
            data=self.envelope(self.invoke('build',source,'-o',output,'--format','json',*mode))
            self.assertEqual(data['status'],'success',data)
            self.assertEqual(subprocess.run([str(output)],capture_output=True,timeout=10 * SCALE).returncode,exit_code)
        return source

    def test_explicit_symbol_imports_and_aliases(self):
        self.import_program({
            'main.cx':'''module app;
                import kit::collection::Array;
                import kit::string::String;
                import graphics::Array as GraphicsArray;
                import math::twice as double;
                import math::bias;
                import kit::collection as collections;
                fn inspect(cpu:&Array,gpu:&GraphicsArray,label:&String):i32{
                    return double(cpu.count)+gpu.count+label.length+bias;
                }
                fn main():i32{
                    let cpu:collections::Array=kit::collection::Array{count:10};
                    let gpu=GraphicsArray{count:10}; let label=String{length:10};
                    return inspect(&cpu,&gpu,&label);
                }''',
            'kit/collection.cx':'module kit::collection; pub struct Array{pub count:i32;}',
            'kit/string.cx':'module kit::string; pub struct String{pub length:i32;}',
            'graphics.cx':'module graphics; pub struct Array{pub count:i32;}',
            'math.cx':'module math; pub const bias:i32=2; pub fn twice(x:i32):i32{return x*2;}'})

    def test_symbol_import_full_paths_without_module_import(self):
        self.import_program({'main.cx':'''module app;
            import domain::model::Value as LocalValue;
            import domain::model::make as make_value;
            import domain::model::count as amount;
            fn main():i32{
                let first=domain::model::Value.create(20);
                let second:domain::model::Value=domain::model::Value{n:20};
                return domain::model::make(first.n+second.n)+domain::model::count;
            }''', 'domain/model.cx':'''module domain::model;
                pub struct Value{pub n:i32;}
                pub fn Value.create(n:i32):Value{return {n:n};}
                pub fn make(n:i32):i32{return n;}
                pub const count:i32=2;'''})

    def test_std_public_root_fixture_layers(self):
        self.import_program({'main.cx':'''module app;
            import kit::collection::Map; import kit::collection::Set;
            import kit::string::StringView; import kit::memory::Allocator;
            import kit::option; import kit::result;
            fn main():i32{let map=Map{n:10};let set=Set{n:10};
                let view=StringView{n:10};let allocator=Allocator{n:10};
                return map.n+set.n+view.n+allocator.n+option::one()+result::one();}''',
            'kit/collection.cx':'module kit::collection; pub struct Map{pub n:i32;} pub struct Set{pub n:i32;}',
            'kit/string.cx':'module kit::string; pub struct StringView{pub n:i32;}',
            'kit/memory.cx':'module kit::memory; pub struct Allocator{pub n:i32;}',
            'kit/option.cx':'module kit::option; pub fn one():i32{return 1;}',
            'kit/result.cx':'module kit::result; pub fn one():i32{return 1;}'})

    def test_std_sources_check_as_root(self):
        # A shipped std file checked as the root unit keeps its std privileges (D556 retype):
        # `cruxc check stdlib/std/string/utf8.cx` once failed E0110 on StringView.from_utf8_unchecked.
        sources = sorted((ROOT / 'stdlib').rglob('*.cx'))
        self.assertTrue(any(p.name == 'utf8.cx' for p in sources), sources)
        for path in sources:
            with self.subTest(path=path.relative_to(ROOT).as_posix()):
                data = self.envelope(self.invoke('check', path, '--format', 'json'))
                self.assertEqual([d for d in data['diagnostics'] if d['severity'] == 'error'], [], data)
        # The privilege follows the canonical path, not the declared name: a user file outside
        # stdlib/ that declares a `std` module (even at stdlib's relative path) gets none.
        body = ('pub fn f(): i32 { var b: u8[1] = [65];'
                ' unsafe { let v = StringView.from_utf8_unchecked(b.slice(0, 1)); } return 0; }')
        for module in ('std/string/utf8.cx', 'std.cx'):
            with self.subTest(module=module):
                logical = module[:-3].replace('/', '::')
                source = self.module_fixture({'main.cx': 'module app; fn main() {}',
                                              module: 'module ' + logical + '; ' + body})
                data = self.envelope(self.invoke('check', source.parent / module, '--format', 'json'))
                self.assertIn('E0110', [d['code'] for d in data['diagnostics']], data)

    def test_std_root_reserved(self):
        # D554 (D549 lead override): a local module under `std` never shadows the shipped std.
        for module in ('std/option.cx', 'std/string/utf8.cx'):
            logical = module[:-3].replace('/', '::')
            source=self.module_fixture({'main.cx':'module app; import '+logical+'; fn main(){}',
                module:'module '+logical+'; pub fn one():i32{return 1;}'})
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual([d['code'] for d in data['diagnostics']],['E0116'],data)
            self.assertIn("reserved root 'std'",data['diagnostics'][0]['message'])
        # The shipped std still resolves when no local `std/` file exists.
        source=self.module_fixture({'main.cx':'module app; import std::string::utf8; '
            'fn main():i32{let b:u8[2]=[104,105]; if (utf8::validate(b.slice(0,2))) {return 0;} return 1;}'})
        data=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(data['status'],'success',data)

    def test_imported_enum_and_type_member_identity(self):
        self.import_program({
            'main.cx':'''module app; import model::Counter as Number;
                import model::Event as Message; import model::take; import model::make;
                fn main():i32{
                    var value=Number.create(40); value.increment();
                    let event:Message=Message.Value{n:value.value};
                    let read=match event{.Value{n}=>n,.Empty=>0,};
                    return take(make(read+1));
                }''',
            'model.cx':'''module model; pub struct Counter{pub value:i32;}
                pub fn Counter.create(n:i32):Counter{return {value:n};}
                pub fn Counter.increment(self:&mut Counter){self.value+=1;}
                pub enum Event{Value{pub n:i32},Empty}
                pub fn make(n:i32):Counter{return {value:n};}
                pub fn take(value:Counter):i32{return value.value;}'''})

    def test_import_collision_diagnostics(self):
        library='module first; pub struct Value{pub n:i32;} pub fn read():i32{return 1;} pub const count:i32=1; pub enum Event{None}'
        for first,second in [('first::Value','second::Value'),('first::read','second::read'),
                             ('first::count','second::count'),('first::Event','second::Event'),
                             ('first as Value','second::Value'),('first::Value','second as Value'),
                             ('first::Value as Same','second::read as Same'),('first::Value','first::Value')]:
            with self.subTest(first=first,second=second):
                source=self.module_fixture({'main.cx':f'module app; // Unicode: café 🪨\nimport {first};\nimport {second}; fn main(){{}}',
                    'first.cx':library,'second.cx':library.replace('module first;','module second;')})
                data=self.envelope(self.invoke('check',source,'--format','json'))
                diagnostic=data['diagnostics'][0]
                self.assertEqual(diagnostic['code'],'E0101',data)
                self.assertIn('as Alias',diagnostic['message'])
                self.assertEqual(len(diagnostic['related']),1)
                previous=diagnostic['related'][0]['span']; current=diagnostic['primary_span']
                raw=source.read_bytes()
                self.assertEqual(raw[previous['start_byte']:previous['end_byte']],f'import {first};'.encode())
                self.assertEqual(raw[current['start_byte']:current['end_byte']],f'import {second};'.encode())
                human=self.invoke('check',source)
                self.assertIn('note: conflicts with import',human.stderr)
        for declaration in ('struct Value{}','enum Value{None}','const Value:i32=1;','fn Value(){}'):
            source=self.module_fixture({'main.cx':f'module app; import first::Value; {declaration} fn main(){{}}','first.cx':library})
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(data['diagnostics'][0]['code'],'E0101',data)
            self.assertIn('declaration',data['diagnostics'][0]['related'][0]['message'])

    def test_symbol_import_visibility_and_no_reexport(self):
        for declaration,name in [('struct Hidden{}','Hidden'),('enum Hidden{None}','Hidden'),
                                 ('fn hidden(){}','hidden'),('const hidden:i32=1;','hidden')]:
            source=self.module_fixture({'main.cx':f'module app; import dep::{name}; fn main(){{}}',
                'dep.cx':f'module dep; {declaration}'})
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(data['diagnostics'][0]['code'],'E0111',data)
            self.assertIn('pub',data['diagnostics'][0]['message'])
        cases=[('import relay::Value;', 'fn main(){}', 'E0110'),
               ('import relay;', 'fn main(){let x:relay::Value={n:1};}', 'E0100'),
               ('import dep::Value;', 'fn main(){let x=Value{n:1};}', 'E0111'),
               ('import dep::Value;', 'fn main(){let x=Value.hidden();}', 'E0111')]
        for imports,body,code in cases:
            source=self.module_fixture({'main.cx':f'module app; {imports} {body}',
                'relay.cx':'module relay; import dep::Value;',
                'dep.cx':'module dep; pub struct Value{n:i32;} fn Value.hidden():Value{return {n:1};}'})
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(data['diagnostics'][0]['code'],code,data)

    def test_explicit_imports_do_not_search_or_fetch(self):
        cases=[('import dep;', 'fn main(){let x:Value={n:1};}', 'E0100'),
               ('import dep;', 'fn main():i32{return read();}', 'E0100'),
               ('import dep;', 'fn main():i32{return count;}', 'E0100'),
               ('import dep::Value;', 'fn main():i32{return dep::read();}', 'E0110'),
               ('import dep::Value;', 'fn main(){let x:Other={n:1};}', 'E0100'),
               ('', 'fn main(){let x:dep::Value={n:1};}', 'E0110'),
               ('import dep::Missing;', 'fn main(){}', 'E0110'),
               ('import std::collection::Array;', 'fn main(){}', 'E0110'),
               ('import dep::Value;', 'fn main(){let x=Value::create();}', 'E0003'),
               ('import dep::Value;', 'fn main(){let x=dep::Value::create();}', 'E0003')]
        for imports,body,code in cases:
            source=self.module_fixture({'main.cx':f'module app; {imports} {body}',
                'dep.cx':'module dep; pub struct Value{pub n:i32;} pub struct Other{pub n:i32;} pub const count:i32=1; pub fn read():i32{return 1;} pub fn Value.create():Value{return {n:1};}'})
            before={str(p.relative_to(source.parent)):p.read_bytes() for p in source.parent.rglob('*') if p.is_file()}
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(data['diagnostics'][0]['code'],code,data)
            after={str(p.relative_to(source.parent)):p.read_bytes() for p in source.parent.rglob('*') if p.is_file()}
            self.assertEqual(before,after)

    def test_symbol_import_lexical_shadowing(self):
        self.import_program({'main.cx':'''module app; import dep::count;
            import dep::read; import dep::Value; import dep as values;
            fn main():i32{
                let first=count; {let count=5; let read=Value{n:count}; let values=Value{n:read.n};
                    if(values.n!=5){return 1;}}
                return first+read()+values::count;
            }''', 'dep.cx':'module dep; pub const count:i32=10; pub fn read():i32{return 22;} pub struct Value{pub n:i32;}'})
        source=self.module_fixture({'main.cx':'module app; import dep::read; fn main(){let read=1;read();}',
            'dep.cx':'module dep; pub fn read(){}'})
        data=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0102',data)

    def test_symbol_import_borrow_contract_and_identity(self):
        source=self.import_program({'main.cx':'''module app; import dep::Value;
            import dep::select as selected; import dep::select as again;
            fn main():i32{var value=Value{n:40};let a=selected(&value);let n=a.n;
                value.n+=2;let b=again(&value);return n+b.n-40;}''',
            'dep.cx':'module dep; pub struct Value{pub n:i32;} pub fn select(value:&Value):&Value{return value;}'})
        source.write_text(source.read_text().replace('let n=a.n;\n                value.n+=2;', 'value.n+=2;let n=a.n;'))
        data=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0202',data)

    def test_v23_symbol_import_identity_and_cache(self):
        source=self.module_fixture({'main.cx':'''module app;
            import left::Value; import left::read as first; import right::read as second;
            pub fn make():Value{return {n:first()+second()};}
            fn main():i32{return make().n;}''',
            'left.cx':'module left; pub struct Value{pub n:i32;} pub fn read():i32{return 24;}',
            'right.cx':'module right; pub fn read():i32{return 18;}'})
        output=source.parent/('identity.exe' if os.name=='nt' else 'identity')
        timings=source.parent/'timings.json'
        cache_root=source.parent/'compiler-cache'
        snapshots=[]
        def build(expected):
            report=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache_root,'--timings',timings,'--format','json'))
            self.assertEqual(report['status'],'success',report)
            self.assertEqual(subprocess.run([str(output)],timeout=10 * SCALE).returncode,expected)
            records=list((cache_root/'cache').glob('*/metadata.json'))
            self.assertEqual(len(records),1)
            snapshots.append(json.loads(records[0].read_text()))
            return json.loads(timings.read_text())
        self.assertFalse(build(42)['cache_hit'])
        self.assertTrue(build(42)['cache_hit'])
        source.write_text(source.read_text().replace('as first','as renamed').replace('first()','renamed()'))
        self.assertFalse(build(42)['cache_hit'])
        (source.parent/'right.cx').write_text('module right; pub fn read():i32{return 19;}')
        self.assertFalse(build(43)['cache_hit'])
        self.assertEqual(len({item['public_interface_fingerprint'] for item in snapshots}),1)
        self.assertNotEqual(snapshots[0]['source_fingerprint'],snapshots[2]['source_fingerprint'])
        self.assertEqual({item['name'] for item in snapshots[-1]['modules']},{'app','left','right'})

    def invoke_limited(self, limit, *args):
        """invoke with the test-only CRUX_INTERNAL_SOURCE_LIMIT lowering the per-file bound (the
        real bound, INT32_MAX - 1 bytes, would need 2 GiB fixtures)."""
        env=dict(os.environ);env["CRUX_INTERNAL_SOURCE_LIMIT"]=str(limit)
        return subprocess.run([str(COMPILER), *map(str, args)], cwd=WORK, env=env,
                              capture_output=True, text=True, encoding="utf-8", timeout=20 * SCALE)

    def test_bounded_source_reads(self):
        """Entry and imported sources are size-checked before reading and must be regular files."""
        # The per-file bound is a representation limit (i32 line/column), lowered here by the
        # test-only override; boundary semantics are the same at the real bound.
        limit=64*1024
        padding="// "+"x"*(limit)+"\n"
        oversized=self.fixture("module big; fn main(){}\n"+padding)
        data=self.envelope(self.invoke_limited(limit,"check",oversized,"--format","json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]],["E0002"],data)
        self.assertIn("per-file source limit of %d bytes"%limit,data["diagnostics"][0]["message"])
        exact=self.fixture(("module edge; fn main(){}\n//").ljust(limit-1,"x")+"\n")
        self.assertEqual(exact.stat().st_size,limit)
        self.assertEqual(self.envelope(self.invoke_limited(limit,"check",exact,"--format","json"))["status"],"success")
        # limit + 1 bytes: refused.
        over=self.fixture(("module edge; fn main(){}\n//").ljust(limit,"x")+"\n")
        self.assertEqual(over.stat().st_size,limit+1)
        self.assertEqual([d["code"] for d in self.envelope(self.invoke_limited(limit,"check",over,"--format","json"))["diagnostics"]],["E0002"])
        # The override only lowers the bound: a value above it, or garbage, leaves the real bound.
        for ignored in ("99999999999999999999","4096x"):
            self.assertEqual(self.envelope(self.invoke_limited(ignored,"check",over,"--format","json"))["status"],"success")
        # A directory named like a source is refused with a usage diagnostic, not an I/O error.
        folder=self.fixture("module unused; fn main(){}").parent/"folder.cx"
        folder.mkdir()
        data=self.envelope(self.invoke("check",folder,"--format","json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]],["E0005"],data)
        # An oversized import is reported at the importing declaration.
        source=self.module_fixture({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module dep;\n"+padding})
        data=self.envelope(self.invoke_limited(limit,"check",source,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0002",data)
        self.assertIn("per-file source limit of %d bytes"%limit,data["diagnostics"][0]["message"])
        self.assertEqual(Path(data["diagnostics"][0]["primary_span"]["file"]),source,data)
        # An import resolving to a directory is not a module. Not a regression guard: the base
        # before bounded reads already reported E0110 here (is_regular_file check); kept as a
        # contract check.
        source=self.module_fixture({"main.cx":"module app; import dep; fn main(){}"})
        (source.parent/"dep.cx").mkdir()
        self.assertEqual(self.envelope(self.invoke("check",source,"--format","json"))["diagnostics"][0]["code"],"E0110")

    def test_program_size_is_not_capped(self):
        """No module-count, total-source or import-depth cap (the prototype refused > 128
        modules, > 16 MiB of source and import chains deeper than 64 with E0002)."""
        # 300 modules imported by the entry (old cap: 128).
        files={"main.cx":"module app;\n"+"".join("import m%d;\n"%i for i in range(300))+
               "fn main(){"+"".join("discard m%d::v();"%i for i in range(300))+"}"}
        files.update({"m%d.cx"%i:"module m%d; pub fn v():i32{return 1;}"%i for i in range(300)})
        source=self.module_fixture(files)
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual(data["status"],"success",data)
        # A 100-module import chain (> the old depth cap of 64, < the old count cap of 128): the
        # loader walks it without native recursion.
        files={"main.cx":"module app; import c0; fn main():i32{return c0::v();}"}
        files.update({"c%d.cx"%i:"module c%d; import c%d; pub fn v():i32{return c%d::v()+1;}"%(i,i+1,i+1) for i in range(99)})
        files["c99.cx"]="module c99; pub fn v():i32{return 0;}"
        source=self.module_fixture(files)
        self.assertEqual(self.envelope(self.invoke("check",source,"--format","json"))["status"],"success")
        # 20 MiB of source over 5 files of ~4 MiB each (old total cap: 16 MiB).
        padding="//"+"x"*(4*1024*1024-64)+"\n"
        files={"main.cx":"module app;\n"+"".join("import p%d;\n"%i for i in range(5))+"fn main(){}\n"}
        files.update({"p%d.cx"%i:"module p%d;\n"%i+padding for i in range(5)})
        source=self.module_fixture(files)
        self.assertEqual(self.envelope(self.invoke("check",source,"--format","json"))["status"],"success")
        # One 5 MiB file, no override (old per-file cap: 4 MiB), as entry and as an import.
        big="//"+"x"*(5*1024*1024)+"\n"
        source=self.module_fixture({"main.cx":"module app; import big; fn main(){}\n"+big,
                                    "big.cx":"module big;\n"+big})
        self.assertEqual(self.envelope(self.invoke("check",source,"--format","json"))["status"],"success")

    def test_link_response_file(self):
        """fast-builds P1c 12a: one object per module made the link line of a ~300-module O0
        build under a deep cache path pass Windows' 32767-character command-line limit (E9000
        "cannot launch"); a line over 30000 characters goes to staging/link.rsp instead."""
        # 301 modules: 302 objects under a cache root deep enough that the plain line would not fit.
        files={"main.cx":"module app;\n"+"".join("import m%d;\n"%i for i in range(301))+
               "fn main():i32{return "+"+".join("m%d::v()"%i for i in range(301))+";}"}
        files.update({"m%d.cx"%i:"module m%d; pub fn v():i32{return %d;}"%(i,i%2) for i in range(301)})
        source=self.module_fixture(files)
        cache=source.parent/"cache-root-deep-enough-for-a-long-link-line"/"another-level-of-depth"
        executable=source.parent/("program.exe" if os.name=="nt" else "program")
        self.assertGreater(302*len(str(cache/"cache"/("0"*64)/"staging"/"cgu-300.o")),32767)
        env={k:v for k,v in os.environ.items() if k!="CRUX_INTERNAL_LINK_RSP_THRESHOLD"}
        result=subprocess.run([str(COMPILER),"build",str(source),"-o",str(executable),"--cache-root",str(cache),
                               "--format","json"],cwd=WORK,env=env,capture_output=True,text=True,timeout=120 * SCALE)
        self.assertEqual(result.returncode,0,result.stdout+result.stderr)
        self.assertEqual(subprocess.run([str(executable)],timeout=10 * SCALE).returncode,150)
        if os.name=="nt":
            # The response file was what made it link: the same build with the threshold raised past
            # the line (the pre-response-file behaviour) cannot launch the linker.
            executable.unlink()
            env["CRUX_INTERNAL_LINK_RSP_THRESHOLD"]="1000000"
            plain=subprocess.run([str(COMPILER),"build",str(source),"-o",str(executable),"--cache-root",
                                  # Same path length as `cache`, a different directory (no cache hit).
                                  str(source.parent/"cache-root-deep-enough-for-a-long-link-lin2"/"another-level-of-depth"),
                                  "--format","json"],cwd=WORK,env=env,capture_output=True,text=True,timeout=120 * SCALE)
            self.assertNotEqual(plain.returncode,0,plain.stdout)
            self.assertIn("E9000",plain.stdout+plain.stderr)
        # Forced (threshold 0) through paths the response-file tokenizer must read back intact:
        # spaces everywhere; on POSIX also a double quote, a backslash and a single quote.
        odd="dir with spaces"+("" if os.name=="nt" else " q\"uote back\\slash it's")
        source=self.module_fixture({"main.cx":"module app; import dep; fn main():i32{return dep::v();}",
                                    "dep.cx":"module dep; pub fn v():i32{return 42;}"})
        folder=source.parent/odd
        folder.mkdir()
        executable=folder/("out program.exe" if os.name=="nt" else "out program")
        for threshold in ("0","1000000"):
            with self.subTest(threshold=threshold):
                if executable.exists():
                    executable.unlink()
                # A cache root per threshold: a hit would skip the link under test.
                cache=folder/("cache "+threshold)
                data=self.envelope(self.invoke("build",source,"-o",executable,"--cache-root",cache,
                                               "--format","json",env={"CRUX_INTERNAL_LINK_RSP_THRESHOLD":threshold}))
                self.assertEqual(data["status"],"success",data)
                self.assertEqual(subprocess.run([str(executable)],timeout=10 * SCALE).returncode,42)
                # Staging (and the response file in it) is gone after the build.
                self.assertTrue(list(cache.glob("objects/*.o")))
                self.assertEqual(list(cache.glob("*/*/staging")),[])
        # Non-ASCII path: Windows hands the compiler narrow ANSI-code-page arguments, lld-link reads
        # a response file as UTF-8, so the file must be transcoded (a cp1252 byte for "e acute"
        # read as UTF-8 failed the link: "No mapping for the Unicode character exists").
        name="café"
        try:
            name.encode(locale.getpreferredencoding(False))
        except UnicodeError:
            return
        source=self.module_fixture({"main.cx":"module app; import dep; fn main():i32{return dep::v();}",
                                    "dep.cx":"module dep; pub fn v():i32{return 42;}"})
        folder=source.parent/name
        folder.mkdir()
        executable=folder/("out.exe" if os.name=="nt" else "out")
        for threshold in ("0","1000000"):
            with self.subTest(threshold=threshold,folder=name):
                if executable.exists():
                    executable.unlink()
                data=self.envelope(self.invoke("build",source,"-o",executable,"--cache-root",folder/("cache "+threshold),
                                               "--format","json",env={"CRUX_INTERNAL_LINK_RSP_THRESHOLD":threshold}))
                self.assertEqual(data["status"],"success",data)
                self.assertEqual(subprocess.run([str(executable)],timeout=10 * SCALE).returncode,42)

    def test_buckets_large_module(self):
        """fast-builds P1c 12b (D36): a 200 KB module (> 64 KB) is lowered as K = ceil(bytes / 65536)
        = 4 buckets, each its own object; its private functions call across buckets (all external
        hidden) and the exit code equals the O2 whole-program build."""
        count=3000
        # g_i(x) = x + bit_length(i): private, so calls between buckets need the hidden linkage.
        body="module big;\npub fn g0(x:i32):i32{return x;}\n"+"".join(
            "fn g%d(x:i32):i32{return g%d(x)+1;}\n"%(i,i//2) for i in range(1,count))
        body+="pub fn total():i32{return g%d(0)+g%d(0)+g%d(0)+g1(0)+g%d(0);}\n"%(count-1,count//2,count//3,count//5)
        body+="//"+"x"*(200000-len(body.encode())-3)+"\n"
        self.assertEqual(len(body.encode()),200000)
        expected=sum(i.bit_length() for i in (count-1,count//2,count//3,1,count//5))
        source=self.module_fixture({"main.cx":"module app; import big; fn main():i32{return big::total();}",
                                    "big.cx":body})
        counts=[]
        for flags in ([],["--release"]):
            timing=source.parent/("timings%d.json"%len(flags))
            executable=source.parent/("program%d.exe"%len(flags))
            self.envelope(self.invoke("build",source,"-o",executable,*flags,"--timings",timing,"--format","json",
                                      "--cache-root",source.parent/("cache%d"%len(flags))))
            self.assertEqual(subprocess.run([str(executable)],timeout=10 * SCALE).returncode,expected,flags)
            counts.append(json.loads(timing.read_text())["counters"]["cgus_built"])
        # O0: main + 4 buckets of `big` = modules (2) + 3; O2: the one whole-program CGU.
        self.assertEqual(counts,[5,1])
        # P1c 13: the buckets built serially and on 8 threads are byte-identical.
        objects={}
        for jobs in ("1","8"):
            result,_,_=self.parallel_build(source,"bucket-j"+jobs,"-j",jobs)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)
            objects[jobs]={p.name:p.read_bytes() for p in (source.parent/("cache-bucket-j"+jobs)/"objects").glob("*.o")}
        self.assertEqual(len(objects["1"]),5)
        self.assertEqual(objects["8"],objects["1"])

    @unittest.skipIf(os.name=="nt","POSIX FIFO regression")
    def test_fifo_sources_do_not_block(self):
        # The system temp dir, not the work dir: some mounts (WSL drvfs) cannot hold FIFOs.
        with tempfile.TemporaryDirectory() as temporary:
            folder=Path(temporary)
            fifo=folder/"pipe.cx"
            os.mkfifo(fifo)
            # Opening a FIFO for reading blocks until a writer appears; the compiler must refuse it.
            data=self.envelope(self.invoke("check",fifo,"--format","json"))
            self.assertEqual([d["code"] for d in data["diagnostics"]],["E0005"],data)
            source=folder/"main.cx"
            source.write_text("module app; import dep; fn main(){}",encoding="utf-8")
            os.mkfifo(folder/"dep.cx")
            # Not a regression guard: the base already refused a FIFO import with E0110 (its
            # is_regular_file check). The entry-file FIFO above is the guard.
            self.assertEqual(self.envelope(self.invoke("check",source,"--format","json"))["diagnostics"][0]["code"],"E0110")

    def test_symbol_import_missing_modules_and_cycles(self):
        cases=[({'dep.cx':'module wrong; pub struct Value{}'}, 'import dep::Value;', 'E0112'),
               ({'dep.cx':'module dep; import app::value; pub struct Value{}'}, 'import dep::Value;', 'E0901'),
               ({'dep.cx':'module dep; pub struct Value{}'}, 'import dep::;', 'E0003')]
        for extra,imports,code in cases:
            source=self.module_fixture({'main.cx':f'module app; {imports} pub const value:i32=1; fn main(){{}}',**extra})
            data=self.envelope(self.invoke('check',source,'--format','json'))
            self.assertEqual(data['diagnostics'][0]['code'],code,data)

    def test_target_os_selection_native(self):
        expected=1 if os.name=='nt' else 2
        self.native(f'''module targets;
            @target::os("windows") fn selected():i32{{return 1;}}
            @target::os("linux") fn selected():i32{{return 2;}}
            @target::os("macos") fn selected():i32{{return 3;}}
            fn main():i32{{if(selected()=={expected}){{return 42;}}return 1;}}''',42)
        self.native(f'''module targets;
            @target::os("windows") fn selected():i32{{return 1;}}
            @target::os("linux") fn selected():i32{{return 2;}}
            @target::os("macos") fn selected():i32{{return 3;}}
            fn main():i32{{if(selected()=={expected}){{return 42;}}return 1;}}''',42,mode='release')

    def test_target_cross_os_and_arch_analysis(self):
        profiles=json.loads(self.invoke('capabilities').stdout)['targets']
        for target in profiles:
            name=target['name']; architecture=target['arch']; operating=target['os']
            with self.subTest(target=name):
                types={'windows':'bool','linux':'i32','macos':'u32'}
                source=self.fixture(f'''module target_check;
                    @target::os("windows") const value:bool=true;
                    @target::os("linux") const value:i32=1;
                    @target::os("macos") const value:u32=1;
                    @target::arch("x86_64") fn choose(x:i32){{}}
                    @target::arch("aarch64") fn choose(x:bool){{}}
                    fn check(){{let actual:{types[operating]}=value;choose({'1' if architecture=='x86_64' else 'true'});}}''')
                data=self.envelope(self.invoke('check',source,'--target',name,'--format','json'))
                self.assertEqual(data['status'],'success',data)
                self.assertEqual(data['target'],name)
                self.assertNotIn('code_generation',data['checks'])

    def test_target_stacked_and_conditions(self):
        targets=json.loads(self.invoke('capabilities').stdout)['targets']
        alternatives=[]
        for target in targets:
            field=target['name'].replace('-','_')
            alternatives.append(f'@target::os("{target["os"]}") @target::arch("{target["arch"]}") pub struct Selected{{pub {field}:i32;}}')
        for target in targets:
            source=self.fixture('module targets;'+''.join(alternatives)+f'fn check(){{let value:Selected={{{target["name"].replace("-","_")}:42}};}}')
            data=self.envelope(self.invoke('check',source,'--target',target['name'],'--format','json'))
            self.assertEqual(data['status'],'success',data)

    def test_target_family_is_not_os(self):
        source=self.fixture('''module family;
            @target::family("posix") fn selected(x:bool){}
            @target::family("windows") fn selected(x:i32){}
            fn check(){selected(true);}''')
        for target in ('linux-x64','linux-arm64','macos-x64','macos-arm64'):
            data=self.envelope(self.invoke('check',source,'--target',target,'--format','json'))
            self.assertEqual(data['status'],'success',data)
        data=self.envelope(self.invoke('check',source,'--target','windows-x64','--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0102',data)

    def test_target_conditional_import_aliases(self):
        self.import_program({'main.cx':'''module app;
            @target::os("windows") import platform::windows as backend;
            @target::os("linux") import platform::posix as backend;
            @target::os("macos") import platform::posix as backend;
            fn main():i32{return backend::value();}''',
            'platform/windows.cx':'module platform::windows; pub fn value():i32{return 42;}',
            'platform/posix.cx':'module platform::posix; pub fn value():i32{return 42;}'})
        for target in ('windows-x64','linux-x64','macos-arm64'):
            chosen='win' if target.startswith('windows') else 'posix'
            inactive='posix' if chosen=='win' else 'win'
            source=self.module_fixture({'main.cx':f'''module app;
                @target::os("windows") import win::value as selected;
                @target::family("posix") import posix::value as selected;
                fn check(){{let n:i32=selected();}}''',f'{chosen}.cx':f'module {chosen}; pub fn value():i32{{return 42;}}',
                f'{inactive}.cx':'deliberately invalid SDK source'})
            data=self.envelope(self.invoke('check',source,'--target',target,'--format','json'))
            self.assertEqual(data['status'],'success',data)

    def test_target_inactive_declarations_and_globals(self):
        native='windows' if os.name=='nt' else 'linux'
        other='linux' if native=='windows' else 'windows'
        self.import_program({'main.cx':f'''module app;
            @target::os("{other}") import missing::sdk;
            @target::os("{other}") fn broken(x:Missing):Unknown{{return unavailable;}}
            @target::os("{other}") struct Hidden{{field:Missing;}}
            @target::os("{other}") enum State{{Value{{field:Missing}}}}
            @target::os("{other}") const bad:Missing=unknown;
            @target::os("{other}") var bad_global:Missing=Unknown{{}};
            @target::os("{other}") let other_global:Missing=Unknown{{}};
            fn main():i32{{return 42;}}'''})
        source=self.fixture('module active_global;@target::os("'+native+'") var value:i32=1;fn main(){}')
        data=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0901',data)
        self.assertIn('global',data['diagnostics'][0]['message'])

    def test_declaration_and_name_counts_are_not_capped(self):
        # Old caps: 64 target predicates per declaration, 64 KiB per type name, 128 projection
        # path components (with 64 aggregate levels).
        self.accept("module predicates;"+'@target::os("windows")'*70+" fn f(){} fn main(){}")
        name="A"*70000
        self.accept(f"module long_name; struct {name}{{x:i32;}} fn f(v:{name}){{}} fn main(){{}}")
        chain="enum E{bad,} struct T0{r:Result<i32,E>;}"+"".join(f"struct T{i}{{n:T{i-1};}}" for i in range(1,131))
        self.accept("module long_path;"+chain+" fn take(v:T130){discard v;} fn main(){}")

    def test_target_invalid_predicates_values_and_syntax(self):
        for annotation,code in [('@target::cpu("fast")','E0120'),('@target::os("posix")','E0121'),
                                ('@target::os("win64")','E0121'),('@target::arch("guess")','E0121'),
                                ('@target::family("guess")','E0121'),('@target::os(1)','E0122'),
                                ('@target::os("linux", "windows")','E0003'),('@json::object','E0901')]:
            with self.subTest(annotation=annotation):
                source=self.fixture('module invalid;@target::os("macos")'+annotation+' fn missing(){}')
                data=self.envelope(self.invoke('check',source,'--target','windows-x64','--format','json'))
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
        source=self.fixture('module invalid;@target::os("macos") fn bad(){let x=;}fn main(){}')
        data=self.envelope(self.invoke('check',source,'--target','windows-x64','--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0003',data)

    def test_builtin_layout_annotations_registry(self):
        # H3.1a: every non-target directive goes through src/annotations.cpp. Before it all of
        # these were E0901 (only @target parsed). D695: a valid layout directive whose engine has
        # not landed is refused (E0901 naming the step), never accepted with no effect.
        # H3.1b: align is effective on struct, H3.1b2 on fields; static (H4.3) stays refused.
        # H3.2b: packed effective on c struct too (test_layout_c_packed_vs_clang).
        # H3.3b: bits effective on native struct fields too (D-C58, test_layout_bitfields_*).
        not_yet=[('@layout::align(8) let X: i32 = 1;','align','H4.3')]
        for text,name,step in not_yet:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text+' fn main(){}','E0901','unsupported')
                self.assertEqual(data['diagnostics'][0]['code'],'E0901',data)
                self.assertIn(f"'@layout::{name}' parsed but has no layout effect yet ({step})",
                              data['diagnostics'][0]['message'],data)
        # H3.1a refused this (E0901); H3.1b lays S out at align 16 (the twins pin the bytes).
        self.accept('module lay; import std::memory; @layout::align(16) struct S{x:i32;}'
                    ' static_assert(memory::align_of<S>() == 16, "raised"); fn main(){}')
        # H3.1b2: H3.1b refused a field's align (E0901 "(H3.1b2)"); now it places the field.
        self.accept('module lay; import std::memory; struct S{a:u8; @layout::align(8) x:u8;}'
                    ' static_assert(memory::offset_of<S>(.x) == 8, "placed"); fn main(){}')
        # gpu / vec / cb_element have no attachable decl yet (c struct, H3.1b) -> E0801 rows below.
        # Target directives stay effective next to the registry.
        self.accept('module lay; @target::os("windows") struct T{a:u8;} fn main():i32{ return 0; }')
        # Integer literals have no upper-case prefix (`let x = 0X10;` is E0003 "invalid digit"), so
        # the directive refuses `0X10` the same way: not an integer literal.
        self.reject('module bad; @layout::align(0X10) struct S{x:i32;} fn main(){}','E0802')
        cases=[('@layout::foo struct S{x:i32;}','E0801'),('@link::name("x") fn f(){}','E0801'),
               ('@layout::align(8) fn f(){}','E0801'),('@layout::align(8) import x;','E0801'),
               ('@layout::gpu("std140") struct S{x:i32;}','E0801'),
               ('struct S{ @layout::packed x:i32; }','E0801'),('@layout::bits(2) struct S{x:i32;}','E0801'),
               ('@layout::align(3) struct S{x:i32;}','E0802'),('@layout::align struct S{x:i32;}','E0802'),
               ('@layout::align(0) struct S{x:i32;}','E0802'),('@layout::align(8u32) struct S{x:i32;}','E0802'),
               ('@layout::align(0x200000000) struct S{x:i32;}','E0802'),('@layout::align("8") struct S{x:i32;}','E0802'),
               ('@layout::align(1,2) struct S{x:i32;}','E0802'),('@layout::align(N) struct S{x:i32;}','E0802'),
               ('@layout::gpu("bogus") struct S{x:i32;}','E0802'),('@layout::vec(1) struct S{x:i32;}','E0802'),
               ('c struct S{ @layout::bits(0) x:u8; }','E0842'),('c struct S{ @layout::bits(129) x:u8; }','E0842'),
               ('@layout::align(8) @layout::align(16) struct S{x:i32;}','E0803'),
               ('struct S{ @layout::align(8) @layout::align(8) x:i32; }','E0803'),
               ('struct S{ @layout::vec x:f32; }','E0801'),('@layout::cb_element struct S{x:i32;}','E0801'),
               ('struct S{ @target::os("windows") x:i32; }','E0122'),('@json::object struct S{x:i32;}','E0901')]
        for text,code in cases:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text+' fn main(){}',code,'unsupported' if code=='E0901' else 'error')
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
        # E0803 points at the repeated `@layout::align`, not only its `@`.
        span=self.reject('module bad; @layout::align(8) @layout::align(16) struct S{x:i32;} fn main(){}',
                         'E0803')['diagnostics'][0]['primary_span']
        self.assertEqual((span['start_byte'],span['end_byte']),(30,44),span)
        # A decl at end of file keeps its unattached directive refused too.
        self.reject('module bad; @layout::align(8) fn main(){}','E0801')
        # h3-1a nit: E0801 fires before the declaration parses, so a syntax error in its body no
        # longer drops it (old: E0003 only).
        data=self.reject('module bad; @layout::align(8) fn f(){ ) } fn main(){}','E0801')
        self.assertEqual(data['diagnostics'][0]['code'],'E0801',data)
        # h3-1a nit: a static's directive is the D695 refusal (the parser's), pinned by message.
        data=self.reject('module bad; @layout::align(8) let X: i32 = 1; fn main(){}','E0901','unsupported')
        self.assertIn("'@layout::align' parsed but has no layout effect yet (H4.3)",
                      data['diagnostics'][0]['message'],data)
        # h3-1a nit: a stacked declaration's span starts at its first `@` (old: at `@target`, 31).
        data=self.reject('module bad; @layout::align(16) @target::os("windows") struct S{x:i32;}'
                         ' @layout::align(16) @target::os("windows") struct S{x:i32;} fn main(){}','E0123')
        self.assertEqual(data['diagnostics'][0]['related'][0]['span']['start_byte'],12,data)
        caps=json.loads(self.invoke('capabilities','--format','json').stdout)
        rows={row['name']:row for row in caps['builtin_annotations']}
        self.assertEqual(set(rows),{'target::os','target::arch','target::family','layout::align','layout::packed',
                                    'layout::bits','layout::gpu','layout::vec','layout::cb_element',
                                    'build::embed','build::embed_text'})  # L4: expression directives
        self.assertEqual(rows['layout::gpu']['choices'],['std140','std430','scalar','hlsl_cbuffer'])
        self.assertEqual({name for name,row in rows.items() if row['effective']},
                         {'target::os','target::arch','target::family','layout::align',
                          'layout::packed','layout::bits','layout::gpu','layout::vec',
                          'build::embed','build::embed_text'})  # bits: c struct since H3.3a; gpu + vec H3.4a

    def test_layout_align_records(self):
        # H3.1b (layout-control.md L5, L6, L30): the size / offset bytes are pinned against
        # clang in test_layout_queries_vs_clang (Ab .. Ap). Old compilers: E0901 for every
        # `@layout::align`.
        # L5: an over-aligned local is 64-aligned at every frame depth (Windows stacks are 16-
        # aligned, so this needs LLVM's stack realignment), O0 + O2; the type carries the marker.
        program=('module main; @layout::align(64) struct Big{v:i32;}'
                 'fn deep(n:i32,pad:u8):i32{ var big=Big{v:n}; let at:Big*=&raw mut big;'
                 ' if(at.addr()%64!=0){return 100+n;} if(n==0){return big.v;}'
                 ' return deep(n-1,pad+1); }'
                 'fn main():i32{ return deep(9,0)+42; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode):
                self.native(program,42,mode=mode)
        source=self.fixture(program)
        cache=source.parent/'cache'
        output=source.parent/('big.exe' if os.name=='nt' else 'big')
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format','json','--emit-llvm'))
        self.assertEqual(data['status'],'success',data)
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertRegex(ir,r'%crux_user_main\.Big = type \{i32, \[0 x <64 x i8>\]\}')
        # L2: align at or below natural never lowers and adds no marker.
        source=self.fixture('module main; @layout::align(1) struct W{a:u8;b:u64;} fn main():i32{ let w=W{a:1,b:2}; return w.a as i32; }')
        cache=source.parent/'cache'
        output=source.parent/('w.exe' if os.name=='nt' else 'w')
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format','json','--emit-llvm'))
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertIn('%crux_user_main.W = type {i8, i64}',ir)
        # L6 (D-C55): `new` of a type aligned above 16 is refused until R5's aligned allocation;
        # 16 itself is fine.
        data=self.reject('module main; @layout::align(32) struct A{v:i32;} fn main(){ let a=new A{v:1}; }','E0843')
        self.assertIn("type alignment 32 exceeds the allocator's 16",data['diagnostics'][0]['message'],data)
        self.accept('module main; @layout::align(16) struct A{v:i32;} fn main(){ let a=new A{v:1}; }')
        # H3.1b2 (D698): a field's align puts a zero-byte marker before it; reads, writes,
        # literals, by-value calls, arrays, nested and generic records use source field numbers.
        # Old compilers: E0901 "(H3.1b2)".
        program=('module main; struct Fa{a:u8; @layout::align(16) b:u8; c:u8;}'
                 'struct Fn{x:u8; f:Fa; @layout::align(32) y:u16;}'
                 'struct Fg<T>{a:u8; @layout::align(8) v:T; w:u8;}'
                 'fn pass(v:Fa):Fa{ return Fa{a:v.c,b:v.a,c:v.b}; }'
                 'fn main():i32{ var n=Fn{x:1,f:Fa{a:2,b:3,c:4},y:5};'
                 ' n.f.b=n.f.b+10; n.y=n.y+(n.x as u16);'
                 ' let p=pass(n.f); if(p.a!=4||p.b!=2||p.c!=13){return 1;}'
                 ' if(n.y!=6||n.f.c!=4){return 2;}'
                 ' var arr:Fa[2]=[p,n.f]; arr[1].c=9; if(arr[0].c!=13||arr[1].c!=9||arr[1].b!=13){return 3;}'
                 ' let g=Fg<u16>{a:7,v:300,w:8}; if(g.a!=7||g.v!=300||g.w!=8){return 4;}'
                 ' let at=&raw n; let y=&raw n.y; if(y.addr()-at.addr()!=64){return 5;}'
                 ' return 42; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode, case='field'):
                self.native(program,42,mode=mode)
        source=self.fixture(program)
        cache=source.parent/'cache'
        output=source.parent/('fa.exe' if os.name=='nt' else 'fa')
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format','json','--emit-llvm'))
        self.assertEqual(data['status'],'success',data)
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertIn('%crux_user_main.Fa = type {i8, [0 x <16 x i8>], i8, i8}',ir)
    def test_layout_packed_records(self):
        # H3.2a (layout-control.md "Packed", L9-L12, D708): native `@layout::packed[(N)]` caps
        # field alignment at N (1 bare) like clang `__attribute__((packed))` / `#pragma pack(N)`;
        # packed field reads / writes carry `align <cap>`; references to an under-aligned place
        # are E0833. Old compilers: E0901 "(H3.2)" for every packed struct.
        program=('module main;'
                 '@layout::packed struct P{a:u8; b:u32; c:u16; d:u64;}'
                 '@layout::packed(2) struct Q{a:u8; b:u32; c:u8; d:u64;}'
                 'struct Inner{x:u32; y:u8;}'
                 '@layout::packed struct N{t:u8; inner:Inner; arr:u32[2];}'
                 'struct Outer{h:u8; q:Q; z:u8;}'
                 'fn P.sum(self:&P):u64{ return (self.a as u64)+(self.b as u64)+(self.d as u64); }'
                 'fn pass(p:P):P{ return P{a:p.a+1,b:p.b+1,c:p.c+1,d:p.d+1}; }'
                 'fn main():i32{'
                 ' var p=P{a:1,b:0x01020304,c:5,d:6}; p.b=p.b+1; p.d=p.d*7;'
                 ' let q2=pass(p); if(q2.b!=0x01020306||q2.d!=43||q2.a!=2||q2.c!=6){return 1;}'
                 ' let base=&raw p; let pb=&raw p.b; let pd=&raw p.d;'
                 ' if(pb.addr()-base.addr()!=1||pd.addr()-base.addr()!=7){return 2;}'
                 ' var q=Q{a:1,b:2,c:3,d:4}; let qb=&raw q; let qd=&raw q.d; let qbb=&raw q.b;'
                 ' if(qbb.addr()-qb.addr()!=2||qd.addr()-qb.addr()!=8){return 3;}'
                 ' var n=N{t:1,inner:Inner{x:7,y:8},arr:[9,10]}; n.inner.x=n.inner.x+1; n.arr[1]=n.arr[1]+1;'
                 ' let v=n.inner.x; if(v!=8||n.arr[1]!=11||n.arr[0]!=9||n.inner.y!=8){return 4;}'
                 ' var o=Outer{h:1,q:Q{a:5,b:6,c:7,d:8},z:9}; o.q.d=o.q.d+1; let ob=&raw o; let oq=&raw o.q;'
                 ' if(oq.addr()-ob.addr()!=2||o.q.d!=9||o.z!=9){return 5;}'
                 ' var arr:P[2]=[p,q2]; arr[1].d=99; if(arr[1].d!=99||arr[0].b!=0x01020305){return 6;}'
                 ' if(p.sum()!=1+0x01020305+42){return 7;}'
                 ' return 42; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode):
                self.native(program,42,mode=mode)
        source=self.fixture(program)
        cache=source.parent/'cache'
        report=source.parent/'layout.json'
        output=source.parent/('pk.exe' if os.name=='nt' else 'pk')
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format','json',
                                       '--emit-llvm','--emit-layout',report))
        self.assertEqual(data['status'],'success',data)
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertIn('%crux_user_main.P = type {i8, [4 x i8], [2 x i8], [8 x i8]}',ir)
        self.assertIn('%crux_user_main.Q = type {i8, [0 x <2 x i8>], [4 x i8], i8, [0 x <2 x i8>], [8 x i8]}',ir)
        self.assertRegex(ir,r'load i32, ptr %v\d+, align 1')
        self.assertRegex(ir,r'store i64 %v\d+, ptr %v\d+, align 1')
        self.assertRegex(ir,r'store i64 4, ptr %v\d+, align 2')
        # Offsets = clang pack: P 15/1 (1,5,7), Q pack(2) 16/2 (2,6,8), Outer q at 2, size 20.
        records={r['name']:r for r in json.loads(report.read_text())['records']}
        shape=lambda name:(records[name]['size'],records[name]['align'],
                           [(f['offset'],f['align']) for f in records[name]['fields']])
        self.assertEqual(shape('main.P'),(15,1,[(0,1),(1,1),(5,1),(7,1)]))
        self.assertEqual(shape('main.Q'),(16,2,[(0,1),(2,2),(6,1),(8,2)]))
        self.assertEqual(shape('main.N'),(17,1,[(0,1),(1,1),(9,1)]))
        self.assertEqual(shape('main.Outer'),(20,2,[(0,1),(2,2),(18,1)]))
        head=('module main; @layout::packed struct P{a:u8; b:u32;} struct I{x:u32;}'
              ' @layout::packed struct N{t:u8; i:I; arr:u32[2];} fn I.get(self:&I):u32{ return self.x; }')
        lit=' let s=N{t:1,i:I{x:2},arr:[1,2]};'
        # L10 + copy-out: a u8 field (natural align 1) borrows; reads / writes / `&raw` are fine.
        self.accept(head+' fn main():u32{ var p=P{a:1,b:2}; let r=&p.a; let v=p.b; p.b=v+1;'+lit+
                    ' let w=&raw s.i; let x=s.i; let rv=*r; return x.get()+(rv as u32); }')
        self.accept('module main; @layout::packed(4) struct Q{a:u8; b:u32; c:u64;}'
                    ' fn main(){ let s=Q{a:1,b:2,c:3}; let r=&s.b; }')
        rejects=[(' fn main(){ let p=P{a:1,b:2}; let r=&p.b; }','field \'b\' for `&`'),          # L9
                 (' fn main(){ var p=P{a:1,b:2}; let r=&mut p.b; }','`&mut`'),                  # L9
                 (' fn main(){'+lit+' let v=s.i.get(); }','for the method receiver'),          # L9
                 (' fn main(){'+lit+' let r=&s.i; }','field \'i\''),                            # L12
                 (' fn main(){'+lit+' let r=&s.i.x; }','field \'x\''),                          # L12
                 (' fn main(){'+lit+' let r=&s.arr[0]; }','packed place'),
                 (' fn main(){'+lit+' let v=s.arr.slice(0,1); }','a view (`slice`)'),
                 (' fn P.get(self:&P):u32{ let r=&self.b; return *r; } fn main(){}','field \'b\''),
                 (' struct D{v:u8;} drop fn D(self:&mut D){} @layout::packed struct O{a:u8; d:D;}'
                  ' fn main(){}','needs cleanup'),                                              # L11
                 (' @layout::packed struct O{a:u8; o:own u32;} fn main(){}','needs cleanup'),  # L11
                 (' drop fn P(self:&mut P){} fn main(){}','cannot have a destructor')]
        for text,needle in rejects:
            with self.subTest(text=text):
                data=self.reject(head+text,'E0833')
                self.assertIn(needle,data['diagnostics'][0]['message'],data)
        data=self.reject(head+' fn main(){ let p=P{a:1,b:2}; let r=&p.b; }','E0833')
        self.assertIn('copy the field out (`let v = s.f;`) or use `&raw`',data['diagnostics'][0]['message'],data)
        self.assertIn('needs alignment 4, the packed place has 1',data['diagnostics'][0]['message'],data)

    # H3.2b twins: (crux decl, C decl, name, fields). packed(N) = #pragma pack(N), bare packed =
    # __attribute__((packed)), field @layout::align = _Alignas (clang-cl: __declspec(align)).
    C_PACKED_TWINS = [
        ('@layout::packed(2) c struct L13{a:u8; @layout::align(8) b:u64; c:u8;}',
         '#pragma pack(push,2)\nstruct L13{char a;_Alignas(8) long long b;char c;};\n#pragma pack(pop)\n',
         'L13', ['a', 'b', 'c']),
        ('@layout::packed(2) c struct Lb{a:u8; @layout::align(8) b:u8;}',
         '#pragma pack(push,2)\nstruct Lb{char a;_Alignas(8) char b;};\n#pragma pack(pop)\n',
         'Lb', ['a', 'b']),
        ('@layout::packed(2) c struct Pk2{a:u8; b:u32; c:u8; d:u64;}',
         '#pragma pack(push,2)\nstruct Pk2{char a;int b;char c;long long d;};\n#pragma pack(pop)\n',
         'Pk2', ['a', 'b', 'c', 'd']),
        ('@layout::packed(1) c struct Pk1{a:u8; @layout::align(4) b:u32;}',
         '#pragma pack(push,1)\nstruct Pk1{char a;_Alignas(4) int b;};\n#pragma pack(pop)\n',
         'Pk1', ['a', 'b']),
        ('@layout::packed(4) c struct Pk4{a:u8; @layout::align(16) b:u32; c:u64;}',
         '#pragma pack(push,4)\nstruct Pk4{char a;_Alignas(16) int b;long long c;};\n#pragma pack(pop)\n',
         'Pk4', ['a', 'b', 'c']),
        ('@layout::packed c struct Pa{a:u8; @layout::align(8) b:u64; c:u8;}',
         'struct __attribute__((packed)) Pa{char a;_Alignas(8) long long b;char c;};\n',
         'Pa', ['a', 'b', 'c']),
        ('@layout::packed c struct Pb{a:u8; b:u32; c:u16; d:f64[2];}',
         'struct __attribute__((packed)) Pb{char a;int b;short c;double d[2];};\n',
         'Pb', ['a', 'b', 'c', 'd']),
        ('@layout::align(8) @layout::packed(2) c struct Pr{a:u8; b:u32;}',
         '#pragma pack(push,2)\nstruct __attribute__((aligned(8))) Pr{char a;int b;};\n#pragma pack(pop)\n',
         'Pr', ['a', 'b']),
        ('c struct Ou{h:u8; l:L13; t:Pk2;}', 'struct Ou{char h;struct L13 l;struct Pk2 t;};\n',
         'Ou', ['h', 'l', 't']),
    ]
    C_PACKED_PROFILES = {'windows-x64': 'x86_64-pc-windows-msvc',
                         'windows-arm64': 'aarch64-pc-windows-msvc',
                         'linux-x64': 'x86_64-unknown-linux-gnu',
                         'linux-arm64': 'aarch64-unknown-linux-gnu',
                         'macos-x64': 'x86_64-apple-macosx',
                         'macos-arm64': 'arm64-apple-macosx'}

    def test_layout_c_packed_vs_clang(self):
        # H3.2b (layout-control.md "Packed", L13): `@layout::packed[(N)]` on a `c struct`
        # follows clang per target: Itanium (linux / macos) `#pragma pack(N)` caps a field
        # `_Alignas` too, MSVC (clang-cl) lets `__declspec(align)` raise past the pack; a bare
        # packed keeps the raise on both. size_of / align_of / offset_of fold to clang's answers
        # under `check --target` for all 6 profiles; the host runs reads / writes / `&raw`
        # offsets O0 + O2. Old compilers: E0901 "(H3.2b)" for every packed c struct.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        folder = RUN / "c_packed_twins"
        folder.mkdir(exist_ok=True)
        c_source = folder / "twins.c"
        queries = []  # (crux query, C expression)
        for _, _, name, fields in self.C_PACKED_TWINS:
            queries.append((f'memory::size_of<{name}>()', f'sizeof(struct {name})'))
            queries.append((f'memory::align_of<{name}>()', f'_Alignof(struct {name})'))
            for f in fields:
                queries.append((f'memory::offset_of<{name}>(.{f})',
                                f'__builtin_offsetof(struct {name},{f})'))
        c_source.write_text("".join(c for _, c, _, _ in self.C_PACKED_TWINS) + "".join(
            f"unsigned long long q{i}={c};\n" for i, (_, c) in enumerate(queries)))
        decls = "".join(crux for crux, _, _, _ in self.C_PACKED_TWINS)
        per_profile = {}
        for profile, triple in self.C_PACKED_PROFILES.items():
            with self.subTest(profile=profile):
                emitted = subprocess.run([clang, "-target", triple, "-x", "c", "-S", "-emit-llvm",
                                          "-o", "-", str(c_source)], capture_output=True, text=True)
                self.assertEqual(emitted.returncode, 0, emitted.stderr)
                found = dict(re.findall(r"^@(q\d+) = .*global i64 (\d+)", emitted.stdout, re.M))
                self.assertEqual(len(found), len(queries), emitted.stdout)
                answers = [int(found[f"q{i}"]) for i in range(len(queries))]
                per_profile[profile] = answers
                asserts = "".join(f'static_assert({q} == {answers[i]}, "q{i}");'
                                  for i, (q, _) in enumerate(queries))
                source = self.fixture("module main; import std::memory;" + decls + asserts +
                                      "fn main(){}")
                data = self.envelope(self.invoke("check", source, "--target", profile,
                                                 "--format", "json"))
                self.assertEqual(data["status"], "success", (profile, data))
        # The two rules really differ (L13 on windows: b at 8, size 24; linux: b at 2, size 12).
        self.assertEqual(per_profile['windows-x64'][:5], [24, 8, 0, 8, 16])
        self.assertEqual(per_profile['linux-x64'][:5], [12, 2, 0, 2, 10])
        self.assertEqual(per_profile['macos-arm64'], per_profile['linux-x64'])
        self.assertEqual(per_profile['windows-arm64'], per_profile['windows-x64'])
        # E0833 follows the target's rule: L13.b is under-aligned only on Itanium profiles.
        borrow = self.fixture("module main;" + decls +
                              "fn main(){ let l=L13{a:1,b:2,c:3}; let r=&l.b; }")
        windows = self.envelope(self.invoke("check", borrow, "--target", "windows-x64",
                                            "--format", "json"))
        self.assertEqual(windows["status"], "success", windows)
        linux = self.envelope(self.invoke("check", borrow, "--target", "linux-x64",
                                          "--format", "json"))
        self.assertEqual([d["code"] for d in linux["diagnostics"]], ["E0833"], linux)
        self.assertIn("needs alignment 8, the packed place has 2",
                      linux["diagnostics"][0]["message"], linux)
        data = self.reject("module main;" + decls +
                           "fn main(){ let p=Pk2{a:1,b:2,c:3,d:4}; let r=&p.d; }", "E0833")
        self.assertIn("field 'd'", data["diagnostics"][0]["message"], data)
        # Host run: values round-trip, `&raw` offsets = clang's for the host profile.
        host = per_profile['windows-x64' if os.name == 'nt' else 'linux-x64']
        at = {}
        index = 0
        for _, _, name, fields in self.C_PACKED_TWINS:
            index += 2
            for f in fields:
                at[(name, f)] = host[index]
                index += 1
        program = ("module main; import std::memory;" + decls +
                   "fn main():i32{"
                   " var l=L13{a:1,b:0x0102030405060708,c:3}; l.b=l.b+1; l.c=l.c+1;"
                   " let lb=&raw l; let pb=&raw l.b; let pc=&raw l.c;"
                   f" if(pb.addr()-lb.addr()!={at[('L13','b')]}||pc.addr()-lb.addr()!={at[('L13','c')]}){{return 1;}}"
                   " if(l.b!=0x0102030405060709||l.c!=4||l.a!=1){return 2;}"
                   " var p=Pk2{a:1,b:2,c:3,d:4}; p.d=p.d*5; p.b=p.b+1;"
                   " let pp=&raw p; let pd=&raw p.d;"
                   f" if(pd.addr()-pp.addr()!={at[('Pk2','d')]}||p.d!=20||p.b!=3){{return 3;}}"
                   " var o=Ou{h:9,l:l,t:p}; o.l.b=o.l.b+1; o.t.d=o.t.d+1;"
                   " if(o.l.b!=0x010203040506070a||o.t.d!=21||o.h!=9||o.l.c!=4){return 4;}"
                   " var k=Pk1{a:1,b:7}; k.b=k.b*2; let kb=&raw k; let kbb=&raw k.b;"
                   f" if(k.b!=14||kbb.addr()-kb.addr()!={at[('Pk1','b')]}){{return 5;}}"
                   " var b=Pb{a:1,b:2,c:3,d:[1.5,2.5]}; b.d[1]=b.d[1]+1.0;"
                   " if(b.d[1]!=3.5||b.c!=3){return 6;}"
                   " var arr:Pk2[2]=[p,p]; arr[1].d=99; if(arr[1].d!=99||arr[0].d!=20){return 7;}"
                   " return 42; }")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)

    # H3.3a bitfield twins: (crux decl, C decl, name, whole fields, bitfields).
    C_BITS_TWINS = [
        ('c struct L16{@layout::bits(4) a:u8; @layout::bits(4) b:u32;}',
         'struct L16{unsigned char a:4;unsigned int b:4;};\n', 'L16', [], ['a', 'b']),
        ('c struct L17{@layout::bits(30) a:u32; @layout::bits(4) b:u32;}',
         'struct L17{unsigned int a:30;unsigned int b:4;};\n', 'L17', [], ['a', 'b']),
        ('c struct Mx{x:u8; @layout::bits(3) s:i8; @layout::bits(13) t:i16; y:u32;'
         ' @layout::bits(40) w:u64; @layout::bits(30) v:u64; z:u16;}',
         'struct Mx{unsigned char x;signed char s:3;short t:13;unsigned int y;'
         'unsigned long long w:40;unsigned long long v:30;unsigned short z;};\n',
         'Mx', ['x', 'y', 'z'], ['s', 't', 'w', 'v']),
        ('c struct Sg{@layout::bits(5) a:i32; @layout::bits(33) b:i64; @layout::bits(1) c:u8;}',
         'struct Sg{int a:5;long long b:33;unsigned char c:1;};\n', 'Sg', [], ['a', 'b', 'c']),
        ('c struct St{@layout::bits(12) a:u16; @layout::bits(6) b:u8; @layout::bits(20) c:u32;'
         ' d:u8;}',
         'struct St{unsigned short a:12;unsigned char b:6;unsigned int c:20;unsigned char d;};\n',
         'St', ['d'], ['a', 'b', 'c']),
        ('@layout::align(16) c struct Ra{@layout::bits(7) a:u8; @layout::bits(7) b:u8; c:u32;}',
         'struct __attribute__((aligned(16))) Ra{unsigned char a:7;unsigned char b:7;'
         'unsigned int c;};\n', 'Ra', ['c'], ['a', 'b']),
        # H3.3b: spec section 15 x86-64 page table entry, verbatim.
        ('c struct PageEntry{@layout::bits(1) present:u64; @layout::bits(1) writable:u64;'
         ' @layout::bits(10) flags:u64; @layout::bits(40) frame:u64; @layout::bits(12) high:u64;}',
         'struct PageEntry{unsigned long long present:1;unsigned long long writable:1;'
         'unsigned long long flags:10;unsigned long long frame:40;unsigned long long high:12;};\n',
         'PageEntry', [], ['present', 'writable', 'flags', 'frame', 'high']),
        # Vulkan VkAccelerationStructureInstanceKHR (VkTransformMatrixKHR = float[3][4]).
        ('c struct VkTm{m:f32[12];} c struct VkAsi{transform:VkTm;'
         ' @layout::bits(24) instanceCustomIndex:u32; @layout::bits(8) mask:u32;'
         ' @layout::bits(24) sbtOffset:u32; @layout::bits(8) flags:u32; asRef:u64;}',
         'struct VkTm{float m[12];};struct VkAsi{struct VkTm transform;'
         'unsigned int instanceCustomIndex:24;unsigned int mask:8;unsigned int sbtOffset:24;'
         'unsigned int flags:8;unsigned long long asRef;};\n',
         'VkAsi', ['transform', 'asRef'], ['instanceCustomIndex', 'mask', 'sbtOffset', 'flags']),
        # H3.3b native struct (D-C58): the target's C rule, same mixed shape as Mx.
        ('struct Nb{x:u8; @layout::bits(3) s:i8; @layout::bits(13) t:i16; y:u32;'
         ' @layout::bits(40) w:u64; z:u16; @layout::bits(1) on:bool;}',
         'struct Nb{unsigned char x;signed char s:3;short t:13;unsigned int y;'
         'unsigned long long w:40;unsigned short z;_Bool on:1;};\n',
         'Nb', ['x', 'y', 'z'], ['s', 't', 'w', 'on']),
        # H3.3b packed (D814): Itanium straddles units under any pack, MSVC keeps units.
        ('@layout::packed c struct Pa{@layout::bits(4) a:u8; @layout::bits(30) b:u32;'
         ' @layout::bits(9) c:u16; d:u8;}',
         'struct __attribute__((packed)) Pa{unsigned char a:4;unsigned int b:30;'
         'unsigned short c:9;unsigned char d;};\n', 'Pa', ['d'], ['a', 'b', 'c']),
        ('@layout::packed(2) c struct Pb{@layout::bits(4) a:u8; @layout::bits(30) b:u32;'
         ' @layout::bits(9) c:u16; d:u8;}',
         '#pragma pack(push,2)\nstruct Pb{unsigned char a:4;unsigned int b:30;'
         'unsigned short c:9;unsigned char d;};\n#pragma pack(pop)\n', 'Pb', ['d'], ['a', 'b', 'c']),
        # D814 'any pack': packed(8) >= every natural alignment still never pads a bitfield.
        ('@layout::packed(8) c struct Pc{@layout::bits(4) a:u8; @layout::bits(30) b:u32;'
         ' @layout::bits(9) c:u16; d:u8;}',
         '#pragma pack(push,8)\nstruct Pc{unsigned char a:4;unsigned int b:30;'
         'unsigned short c:9;unsigned char d;};\n#pragma pack(pop)\n', 'Pc', ['d'], ['a', 'b', 'c']),
        ('@layout::packed struct Np{@layout::bits(4) a:u8; @layout::bits(4) b:u32; d:u8;}',
         'struct __attribute__((packed)) Np{unsigned char a:4;unsigned int b:4;'
         'unsigned char d;};\n', 'Np', ['d'], ['a', 'b']),
    ]

    def test_layout_bitfields_vs_clang(self):
        # H3.3a (layout-control.md "Bitfields", L16-L20, D-C54): `@layout::bits(W)` on a
        # `c struct` follows clang per target: Itanium (linux / macos) shares a unit across
        # declared types, MSVC opens a new unit when the declared size changes. size_of /
        # align_of / offset_of fold to clang's answers under `check --target` (6 profiles);
        # `--emit-layout` bit places = `clang -fdump-record-layouts`. Old compilers: E0901
        # "(H3.3a)" for every bits directive.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        folder = RUN / "c_bits_twins"
        folder.mkdir(exist_ok=True)
        c_source = folder / "twins.c"
        queries = []
        for _, _, name, whole, _ in self.C_BITS_TWINS:
            queries.append((f'memory::size_of<{name}>()', f'sizeof(struct {name})'))
            queries.append((f'memory::align_of<{name}>()', f'_Alignof(struct {name})'))
            for f in whole:
                queries.append((f'memory::offset_of<{name}>(.{f})',
                                f'__builtin_offsetof(struct {name},{f})'))
        c_source.write_text("".join(c for _, c, _, _, _ in self.C_BITS_TWINS) + "".join(
            f"unsigned long long q{i}={c};\n" for i, (_, c) in enumerate(queries)))
        decls = "".join(crux for crux, _, _, _, _ in self.C_BITS_TWINS)
        per_profile = {}
        for profile, triple in self.C_PACKED_PROFILES.items():
            with self.subTest(profile=profile):
                emitted = subprocess.run([clang, "-target", triple, "-x", "c", "-S", "-emit-llvm",
                                          "-Xclang", "-fdump-record-layouts", "-o", "-",
                                          str(c_source)], capture_output=True, text=True)
                self.assertEqual(emitted.returncode, 0, emitted.stderr)
                found = dict(re.findall(r"^@(q\d+) = .*global i64 (\d+)", emitted.stdout, re.M))
                self.assertEqual(len(found), len(queries), emitted.stdout)
                answers = [int(found[f"q{i}"]) for i in range(len(queries))]
                per_profile[profile] = answers
                # clang dump: `  byte:first-last |   type name` per bitfield.
                places = {}
                record = None
                for line in emitted.stdout.splitlines():
                    header = re.match(r"^\s+0 \| struct (\w+)$", line)
                    if header:
                        record = header.group(1)
                        continue
                    bit = re.match(r"^\s+(\d+):(\d+)-(\d+) \|\s+.* (\w+)$", line)
                    if bit and record:
                        first = int(bit.group(1)) * 8 + int(bit.group(2))
                        places[(record, bit.group(4))] = (
                            first, int(bit.group(1)) * 8 + int(bit.group(3)) - first + 1)
                asserts = "".join(f'static_assert({q} == {answers[i]}, "q{i}");'
                                  for i, (q, _) in enumerate(queries))
                source = self.fixture("module main; import std::memory;" + decls + asserts +
                                      "fn main(){}")
                report = source.parent / f"bits_{profile}.json"
                data = self.envelope(self.invoke("check", source, "--target", profile,
                                                 "--emit-layout", report, "--format", "json"))
                self.assertEqual(data["status"], "success", (profile, data))
                engine = {}
                for rec in json.loads(report.read_text())["records"]:
                    for f in rec["fields"]:
                        if "bit_width" in f:
                            engine[(rec["name"].split(".")[-1], f["name"])] = (
                                f["offset"] * 8 + f["bit_offset"], f["bit_width"])
                expected = {(name, f): places[(name, f)]
                            for _, _, name, _, bits in self.C_BITS_TWINS for f in bits}
                self.assertEqual(engine, expected, profile)
        # L16: Itanium one unit (size 4), MSVC two (1 + pad + 4 = 8); L17 b in a new unit on both.
        self.assertEqual(per_profile['linux-x64'][:4], [4, 4, 8, 4])
        self.assertEqual(per_profile['windows-x64'][:4], [8, 4, 8, 4])
        self.assertEqual(per_profile['macos-arm64'], per_profile['linux-x64'])
        self.assertEqual(per_profile['windows-arm64'], per_profile['windows-x64'])
        self.assertNotEqual(per_profile['linux-x64'], per_profile['windows-x64'])
        rejects = [('c struct S{@layout::bits(3) f:f32;}', 'E0842', 'integer field type'),  # L8
                   ('c struct S{@layout::bits(0) f:u8;}', 'E0842', 'from 1 to 8'),  # L20
                   ('c struct S{@layout::bits(9) f:u8;}', 'E0842', 'from 1 to 8'),  # L20
                   ('c struct S{@layout::bits(2) f:bool;}', 'E0842', 'from 1 to 1'),  # L20
                   ('struct S{@layout::bits(9) f:u8;}', 'E0842', 'from 1 to 8'),  # native
                   ('c union S{@layout::bits(2) f:u8;}', 'E0801', 'fields of struct'),
                   ('import std::memory; c struct S{@layout::bits(2) flags:u8;}'
                    ' const O: usize = memory::offset_of<S>(.flags);', 'E0834', 'bitfield'),
                   ('c struct S{@layout::align(4) @layout::bits(2) f:u8;}', 'E0901',
                    'not modelled')]  # clang rounds to the explicit align after the straddle test
        for decl, code, text in rejects:
            with self.subTest(reject=decl):
                data = self.reject("module main; " + decl + " fn main(){}", code,
                                   status="unsupported" if code == "E0901" else "error")
                self.assertIn(text, json.dumps(data["diagnostics"]), data)
        # A bitfield record covering every bit is Plain: it bitcasts, passes by value and
        # round-trips its bytes on the host (O0 + O2); one with padding bits is not Plain.
        program = ("module main; import std::memory;" + decls +
                   "c struct Fl{@layout::bits(8) a:u32; @layout::bits(24) b:u32;}"
                   "fn id(m:Fl):Fl{ return m; }"
                   "fn main():i32{ let m = memory::bitcast<Fl>(0x12345678 as u32); let n=id(m);"
                   " let r:u32=memory::bitcast<u32>(n); if(r!=0x12345678){return 1;}"
                   " if(memory::size_of<Mx>()!=" + str(per_profile['windows-x64' if os.name == 'nt'
                                                                    else 'linux-x64'][4]) +
                   "){return 2;} return 42; }")
        data = self.reject("module main; import std::memory;" + decls +
                           "fn main(){ let l = memory::zeroed<L17>(); }", "E0832")
        self.assertIn("padding bits (bitfield record)", json.dumps(data["diagnostics"]), data)
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)

    # (record, initializer values in field order) for test_layout_bitfields_access: signed
    # min / max, all-ones, sign bits; field names come from C_BITS_TWINS.
    C_BITS_VALUES = [
        ('L16', ['15', '5']),
        ('L17', ['0x2AAAAAAA', '9']),
        ('Mx', ['1', '-4', '4095', '7', '0xFFFFFFFFFF', '0x2AAAAAAA', '9']),
        ('Sg', ['-16', '-4294967296', '1']),
        ('St', ['0xABC', '0x2A', '0xFFFFF', '0x5A']),
        ('Ra', ['0x7F', '0x55', '0xDEADBEEF']),
        # H3.3b; a tuple = (crux, C[, no read-back compare]).
        ('PageEntry', ['1', '0', '0x2AA', '0xFFFFFFFFFF', '0xABC']),
        ('VkAsi', [('VkTm{m:[1.0,-2.0,0.5,3.25,4.0,5.0,6.0,7.0,8.0,9.0,10.0,11.0]}',
                    '(struct VkTm){{1.0f,-2.0f,0.5f,3.25f,4.0f,5.0f,6.0f,7.0f,8.0f,9.0f,10.0f,'
                    '11.0f}}', False),
                   '0xABCDEF', '0xFF', '0x123456', '0x5A', '0x1122334455667788']),
        ('Nb', ['7', '-4', '4095', '0xDEADBEEF', '0x123456789A', '0xBEEF', ('true', '1')]),
        ('Pa', ['9', '0x2AAAAAAA', '0x1FF', '0x5A']),
        ('Pb', ['9', '0x2AAAAAAA', '0x1FF', '0x5A']),
        ('Np', ['15', '5', '0x77']),
    ]

    def test_layout_bitfields_access(self):
        # H3.3a slice 2 (layout-control.md "Bitfields", L18 / L19): bitfield reads shift / mask
        # / sign-extend, writes read-modify-write the covering bytes, initializers start from
        # zero bytes. Byte image of each initialized C_BITS_TWINS record = clang's (memset 0,
        # then field stores; folded per byte at -O2) on the host profile, O0 + O2; writes,
        # compound assign and signed edges read back; P0004 on an out-of-range run-time
        # store; E0842 for a constant; E0833 for `&` / `&mut` / `&raw`. Old compilers: E0901
        # "H3.3a slice 2" on any member access / initializer of a bitfield record.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        if (os.environ.get("PROCESSOR_ARCHITECTURE", "") if os.name == "nt"
                else os.uname().machine).lower() not in ("amd64", "x86_64"):
            self.skipTest("byte images pinned for x64 hosts")
        profile = 'windows-x64' if os.name == 'nt' else (
            'macos-x64' if sys.platform == 'darwin' else 'linux-x64')
        twins = {name: (crux, c, whole + bits) for crux, c, name, whole, bits in self.C_BITS_TWINS}
        # Field order = declaration order: re-read it from the Crux decl.
        order = {name: re.findall(r"(\w+):\w+;", crux) for name, (crux, _, _) in twins.items()}
        folder = RUN / "c_bits_access"
        folder.mkdir(exist_ok=True)
        c_source = folder / "bytes.c"
        c_text = "".join(c for _, (_, c, _) in twins.items())
        for name, values in self.C_BITS_VALUES:
            stores = "".join(f"u.s.{f}={v if isinstance(v, str) else v[1]};"
                             for f, v in zip(order[name], values))
            c_text += f"unsigned long long size_{name}=sizeof(struct {name});\n"
            for k in range(64):  # VkAsi = 64 bytes
                c_text += (f"unsigned char q_{name}_{k}(void){{union{{struct {name} s;"
                           f"unsigned char b[sizeof(struct {name})];}}u;"
                           f"__builtin_memset(&u,0,sizeof u);{stores}"
                           f"return {k}<sizeof u?u.b[{k}]:0;}}\n")
        c_source.write_text(c_text)
        emitted = subprocess.run([clang, "-target", self.C_PACKED_PROFILES[profile], "-x", "c",
                                  "-O2", "-S", "-emit-llvm", "-o", "-", str(c_source)],
                                 capture_output=True, text=True)
        self.assertEqual(emitted.returncode, 0, emitted.stderr)
        sizes = {n: int(v) for n, v in
                 re.findall(r"^@size_(\w+) = .*global i64 (\d+)", emitted.stdout, re.M)}
        folded = {(n, int(k)): int(v) & 0xFF for n, k, v in
                  re.findall(r"@q_(\w+?)_(\d+)\(\)[^{]*\{\s*(?:\w+:\s*)?ret i8 (-?\d+)",
                             emitted.stdout)}
        checks = []
        for name, values in self.C_BITS_VALUES:
            init = ",".join(f"{f}:{v if isinstance(v, str) else v[0]}"
                            for f, v in zip(order[name], values))
            image = [folded[(name, k)] for k in range(sizes[name])]
            checks.append(f"{{let r={name}{{{init}}};let p=(&raw r).cast<u8>();unsafe{{" +
                          "".join(f"if(p.add({k}).read()!={b}){{return {len(checks) + 1};}}"
                                  for k, b in enumerate(image)) + "}}")
            checks.append(f"{{let r={name}{{{init}}};if(" + "||".join(
                f"r.{f}!={v if isinstance(v, str) else v[0]}" for f, v in zip(order[name], values)
                if isinstance(v, str) or len(v) == 2) +
                f"){{return {len(checks) + 1};}}}}")
        decls = "".join(crux for _, (crux, _, _) in twins.items())
        program = ("module main; import std::memory;" + decls +
                   "fn bump(m:&mut Mx){ m.t+=1; m.w+=1; m.s=m.s+7; }"
                   "fn get(): Sg { return Sg{a:15,b:4294967295,c:0}; }"
                   "fn main():i32{" + "".join(checks) +
                   # Writes keep neighbours; compound assign; signed max / min; rvalue base.
                   "var m=Mx{x:1,s:-4,t:4094,y:7,w:0xFFFFFFFFFE,v:5,z:9}; bump(&mut m);"
                   "if(m.s!=3||m.t!=4095||m.w!=0xFFFFFFFFFF||m.x!=1||m.y!=7||m.v!=5||m.z!=9)"
                   "{return 90;}"
                   "m.v=0x3FFFFFFF; m.s=-1; if(m.v!=0x3FFFFFFF||m.w!=0xFFFFFFFFFF||m.s!=-1)"
                   "{return 91;}"
                   "if(get().a!=15||get().b!=4294967295||get().c!=0){return 92;}"
                   "var l=L16{a:0,b:0}; l.b=15; l.a+=3; if(l.a!=3||l.b!=15){return 93;}"
                   "return 42; }")
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        # L18: a run-time out-of-range store traps; constants are checked statically.
        trap = ("module main; c struct B{@layout::bits(3) s:i8; @layout::bits(4) u:u8;}"
                "fn put(b:&mut B, v:i8){ b.s=v; }"
                "fn main():i32{ var b=B{s:-4,u:15}; put(&mut b,-4); put(&mut b,4); return 0; }")
        self.native(trap, panic="P0004")
        compound = ("module main; c struct B{@layout::bits(4) u:u8;}"
                    "fn main():i32{ var b=B{u:15}; b.u+=1; return 0; }")
        self.native(compound, panic="P0004")
        b = 'c struct B{@layout::bits(3) s:i8; @layout::bits(4) u:u8; n:u8;} '
        rejects = [(b + 'fn f(){ let x=B{s:4,u:0,n:0}; }', 'E0842', 'range -4 to 3'),
                   (b + 'fn f(){ var x=B{s:0,u:0,n:0}; x.u=16; }', 'E0842', 'range 0 to 15'),
                   (b + 'fn f(){ var x=B{s:-5,u:0,n:0}; }', 'E0842', 'range -4 to 3'),
                   (b + 'fn f(){ let x=B{s:0,u:0,n:0}; let r=&x.s; }', 'E0833', "bitfield 's'"),
                   (b + 'fn f(){ var x=B{s:0,u:0,n:0}; let r=&mut x.u; }', 'E0833',
                    "bitfield 'u'"),
                   (b + 'fn f(){ let x=B{s:0,u:0,n:0}; let r=&raw x.s; }', 'E0833',
                    "bitfield 's'")]
        for decl, code, text in rejects:
            with self.subTest(reject=decl):
                data = self.reject("module main; " + decl + " fn main(){}", code)
                self.assertIn(text, json.dumps(data["diagnostics"]), data)
        # A whole field of a bitfield record borrows normally.
        self.native("module main; " + b + "fn main():i32{ var x=B{s:0,u:0,n:5};"
                    " let r=&mut x.n; *r=42; return x.n as i32; }", 42)

    def test_c_struct_decls(self):
        # H3.1b2 (D-C57, D699): `c struct` decls (layout bytes pinned against clang in
        # test_layout_queries_vs_clang Ch .. Cn). Old compilers: E0901 "declaration feature 'c'".
        program=('module main; pub c struct Vec2{pub x:f32; pub y:f32;}'
                 'c struct Pair{v:Vec2; @layout::align(16) n:u32; k:u8[3];}'
                 'fn swap(v:Vec2):Vec2{ return Vec2{x:v.y,y:v.x}; }'
                 'fn main():i32{ var p=Pair{v:Vec2{x:1.0,y:2.0},n:7,k:[1,2,3]};'
                 ' p.v=swap(p.v); p.n=p.n+1;'
                 ' if(p.v.x!=2.0||p.v.y!=1.0||p.n!=8){return 1;} return 42; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode):
                self.native(program,42,mode=mode)
        rejects=[('c struct S{b:bool;}','E0609','has no C layout'),
                 ('c struct S{c:char;}','E0609','has no C layout'),
                 ('struct N{x:i32;} c struct S{n:N;}','E0609','has no C layout'),
                 ('c struct S{o:own i32;}','E0609','has no C layout'),
                 ('c struct S{o:i32?;}','E0609','has no C layout'),
                 ('c struct S{p:u8*?;}','E0609','has no C layout'),
                 ('c struct S<T>{v:T;}','E0609','cannot be generic'),
                 ('c struct S{v:u8;} drop fn S(self:&mut S){}','E0609','no custom destructor'),
                 ('@layout::gpu("hlsl_cbuffer") c struct S{v:u32;}','E0901','(H3.4b)'),
                 ('@layout::cb_element c struct S{v:u32;}','E0901','(H3.4b)'),
                 ('c enum E{a}','E0901',"'c'")]
        for text,code,needle in rejects:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text+' fn main(){}',code,
                                 'unsupported' if code=='E0901' else 'error')
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
                self.assertIn(needle,data['diagnostics'][0]['message'],data)

    def test_layout_gpu_rules(self):
        # H3.4a (layout-control.md "GPU check", L22-L26): `@layout::gpu` checks the engine
        # layout against std140 / std430 / scalar, never pads. Old compilers: E0901 "(H3.4)".
        accepts = ['@layout::gpu("std430") c struct S{ @layout::vec p:f32[3]; w:f32; }',  # L22
                   '@layout::gpu("std140") c struct S{ @layout::vec p:f32[3]; w:f32; }',  # L22
                   '@layout::gpu("std430") c struct S{ a:f32; xs:f32[2]; }',  # L23b
                   '@layout::gpu("scalar") c struct S{ a:f32; @layout::vec p:f32[3]; }',  # L26
                   '@layout::gpu("std140") c struct L{ @layout::vec p:f32[4]; }'
                   ' @layout::gpu("std140") c struct S{ l:L; }',  # nested last member, sizes agree
                   '@layout::gpu("std140") c struct L{ @layout::vec p:f32[4]; }'
                   ' @layout::gpu("std140") c struct S{ t:f32; _pad:u32[3]; l:L; ls:L[2]; m:f64; }']
        for decl in accepts:
            with self.subTest(accept=decl):
                self.accept('module main; ' + decl + ' fn main(){}')
        rejects = [('@layout::gpu("std140") c struct S{ xs:f32[8]; }', 'E0841',
                    'array stride 4 on the CPU, std140 needs 16'),  # L23
                   ('@layout::gpu("std140") c struct S{ xs:f32[4]; }', 'E0841',
                    'write `@layout::vec f32[4]`'),  # L23b
                   ('@layout::gpu("std140") c struct S{ @layout::vec xs:f32[5]; }', 'E0802',
                    'T[2..4]'),  # L23c
                   ('@layout::gpu("std140") c struct S{ @layout::vec xs:bool[2]; }', 'E0802',
                    'bool[2]'),  # L23c
                   ('c struct S{ @layout::vec xs:f32[2]; }', 'E0801', '@layout::gpu c struct'),
                   ('c struct I{ a:f32; } @layout::gpu("std140") c struct S{ a:f32; i:I; }',
                    'E0841', "'i' (c struct I) at offset 4: std140 needs a multiple of 16"),  # L24
                   ('@layout::gpu("std430") c struct S{ b:bool; }', 'E0841', 'use u32'),  # L25
                   ('@layout::gpu("std430") c struct S{ a:f32; @layout::vec p:f32[3]; }', 'E0841',
                    'std430 needs a multiple of 16'),  # L26
                   ('c struct I{ a:f32; } @layout::gpu("std140") c struct S{ i:I; b:f32; }',
                    'E0841', "sits in the padding after 'i'"),
                   ('c struct I{ a:f32; } @layout::gpu("std140") c struct S{ i:I; }',
                    'E0841', 'c struct is 4 bytes on the CPU, std140 makes it 16'),  # last member
                   ('@layout::align(32) @layout::gpu("std140") c struct I{ @layout::vec a:f32[4]; }'
                    ' @layout::gpu("std140") c struct S{ i:I; }',
                    'E0841', 'c struct is 32 bytes on the CPU, std140 makes it 16'),
                   ('@layout::gpu("std140") c struct S{ _w:f32[4]; }', 'E0841',  # D815 narrowed
                    'array stride 4 on the CPU, std140 needs 16'),
                   ('@layout::gpu("std430") c struct S{ p:u32*; }', 'E0841',
                    'not GPU-representable'),
                   ('@layout::gpu("std430") c struct S{ @layout::bits(3) f:u32; }', 'E0841',
                    'bitfields')]
        for decl, code, text in rejects:
            with self.subTest(reject=decl):
                data = self.reject('module main; ' + decl + ' fn main(){}', code)
                self.assertEqual(data['diagnostics'][0]['code'], code, data)
                self.assertIn(text, data['diagnostics'][0]['message'], data)

    def test_gpu_layout_fixtures(self):
        # H3.4a (D815): scripts/gen_gpu_layout_fixtures.py reflects each case's GLSL block
        # (glslangValidator + spirv-reflect). Per case: the `@layout::gpu` twin gets one
        # generated static_assert(offset_of) per reflected member (+ array stride = element
        # size). Verdict ok -> checks clean (CPU == oracle); E0841 -> the checker refuses, and
        # without the directives the static_asserts fail (E0835: CPU really differs).
        data = json.loads((ROOT / 'tests/fixtures/gpu_layout/cases.json').read_text())
        self.assertGreaterEqual(len(data['cases']), 10)
        for case in data['cases']:
            with self.subTest(case=case['name']):
                asserts = ''
                for m in case['members']:
                    asserts += (f' static_assert(memory::offset_of<S>(.{m["name"]}) == '
                                f'{m["offset"]}, "{m["name"]}");')
                    if 'stride' in m:
                        element = re.search(r'\b' + m['name'] + r':\s*(\w+)\[', case['crux'])[1]
                        asserts += (f' static_assert(memory::size_of<{element}>() == '
                                    f'{m["stride"]}, "{m["name"]} stride");')
                program = 'module main; import std::memory; {} {} fn main(){{}}'
                if case['verdict'] == 'ok':
                    self.accept(program.format(case['crux'], asserts))
                    continue
                data_ = self.reject(program.format(case['crux'], ''), 'E0841')
                self.assertEqual(data_['diagnostics'][0]['code'], 'E0841', data_)
                plain = re.sub(r'@layout::\w+(\("[^"]*"\))?\s*', '', case['crux'])
                self.reject(program.format(plain, asserts), 'E0835')

    def test_c_union_decls(self):
        # H3.1b3 (spec section 15 C unions, D701): `c union` decl, every member at offset 0
        # (bytes pinned against clang in test_layout_queries_vs_clang Un .. Uo), one-member
        # initializer, member read / write / borrow only in `unsafe` (E0612), by-value copies
        # keep every byte. Old compilers: E0901 "declaration feature 'c'".
        program=('module main; c union NumberBits{pub integer:u32; pub real:f32;}'
                 'c struct Pt{x:u8;y:u32;} c union Mix{p:Pt;w:u64;b:u8[3];}'
                 'c struct Outer{tag:u8;m:Mix;z:u16;}'
                 'fn pass(m:Mix):Mix{ return m; }'
                 'fn main():i32{ var n=NumberBits{real:1.0}; var bits:u32=0;'
                 ' unsafe{ bits=n.integer; } if(bits!=0x3f800000){return 1;}'
                 ' unsafe{ n.integer=0x40000000; } var r:f32=0.0; unsafe{ r=n.real; }'
                 ' if(r!=2.0){return 2;}'
                 ' var o=Outer{tag:1,m:Mix{w:0x1122334455667788},z:9}; let c=pass(o.m);'
                 ' var y:u32=0; var lo:u8=0; unsafe{ y=c.p.y; lo=o.m.b[0]; let q=&mut o.m.w; *q=7; }'
                 ' if(y!=0x11223344||lo!=0x88||o.z!=9){return 3;}'
                 ' unsafe{ if(o.m.p.x!=7){return 4;} } return 42; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode):
                self.native(program,42,mode=mode)
        u='c union U{a:u32;b:f32;} '
        rejects=[(u+'fn main(){ let v=U{a:1}; let x=v.a; }','E0612',"member 'a'"),
                 (u+'fn main(){ var v=U{a:1}; v.b=2.0; }','E0612',"member 'b'"),
                 (u+'fn main(){ var v=U{a:1}; let p=&v.a; }','E0612',"member 'a'"),
                 (u+'unsafe fn f(v:U):u32{ return v.a; } fn main(){}','E0612',"member 'a'"),
                 (u+'fn main(){ let v=U{a:1,b:2.0}; }','E0103','exactly one member, got 2'),
                 (u+'fn main(){ let v=U{}; }','E0103','exactly one member, got 0'),
                 ('c union U{} fn main(){}','E0609','at least one member'),
                 ('c union U{a:bool;} fn main(){}','E0609','has no C layout'),
                 ('c union U<T>{a:T;} fn main(){}','E0609','cannot be generic'),
                 ('c union U{a:u8;} drop fn U(self:&mut U){} fn main(){}','E0609',
                  'c union has no custom destructor'),
                 ('import std::memory; '+u+'fn main(){ let w=memory::bitcast<u32>(U{a:1}); }',
                  'E0832','c union'),
                 (u+'fn main(){ var v=U{a:1}; unsafe{ let p=&mut v.a; let q=&v.b; *p=3; } }',
                  'E0202','conflicts'),
                 ('@layout::packed c union U{a:u8;} fn main(){}','E0801','struct, c struct')]
        for text,code,needle in rejects:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text,code,'error')
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
                self.assertIn(needle,data['diagnostics'][0]['message'],data)

    def test_layout_directive_constants(self):
        # H3.1b3 (D702, D692 leftover): a directive argument may name a const item (this
        # module or `m::NAME`), folded before layouts with the literal's range rules, O0 + O2.
        # Old compilers: E0802 "named constants are not supported yet".
        source=self.module_fixture({
            'main.cx':('module main; import std::memory; import data as d;'
                       'const PAGE: usize = 64;'
                       '@layout::align(PAGE) struct A{x:u8;}'
                       'c union U{a:u8; @layout::align(d::LINE) b:u16;}'
                       'struct G<T>{ @layout::align(PAGE) v:T; }'
                       'static_assert(memory::align_of<A>()==64 && memory::size_of<U>()==32,"k");'
                       'static_assert(memory::offset_of<G<u8>>(.v)==0 && memory::align_of<G<u8>>()==64,"g");'
                       'fn main():i32{ var xs:A[2]=[A{x:1},A{x:2}];'
                       ' if(xs[1].x!=2||memory::size_of<A[2]>()!=128){return 1;} return 42; }'),
            'data.cx':'module data; pub const LINE: u32 = 32; const HIDDEN: u32 = 8;'})
        executable=source.parent/('dc.exe' if os.name=='nt' else 'dc')
        for flags in ([],['--release']):
            with self.subTest(flags=flags):
                result=self.invoke('build',source,'-o',executable,'--format','json',*flags)
                self.assertEqual(result.returncode,0,self.envelope(result))
                self.assertEqual(subprocess.run([str(executable)]).returncode,42)
        rejects=[('const P: usize = 24; @layout::align(P) struct S{x:u8;}','is 24'),
                 ('const P: usize = 0; @layout::align(P) struct S{x:u8;}','is 0'),
                 ('const P: f64 = 16.0; @layout::align(P) struct S{x:u8;}','non-negative integer'),
                 ('const P: i32 = -16; @layout::align(P) struct S{x:u8;}','non-negative integer'),
                 ('import std::memory; const P: usize = memory::size_of<S>();'
                  ' @layout::align(P) struct S{x:u8;}','is a cycle'),
                 ('@layout::align(Q) struct S{x:u8;}','names no visible const'),
                 ('fn Q():usize{return 8;} @layout::align(Q) struct S{x:u8;}','names no visible const'),
                 ('struct S{ @layout::align(memory::X) x:u8;}','names no visible const'),
                 ('const G: usize = 4; @layout::gpu(G) c struct S{x:u8;}','takes no const name')]
        for text,needle in rejects:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text+' fn main(){}','E0802')
                self.assertEqual(data['diagnostics'][0]['code'],'E0802',data)
                self.assertIn(needle,data['diagnostics'][0]['message'],data)
        # A private const of another module is not visible either.
        source.write_text('module main; import data as d; @layout::align(d::HIDDEN) struct S{x:u8;}'
                          ' fn main(){}')
        data=self.envelope(self.invoke('check',source,'--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0802',data)

    def test_emit_layout(self):
        # H3.1b3 (D703, D-C54 oracle input): `--emit-layout PATH` writes the engine's record
        # layouts (non-generic structs / c structs / c unions of non-std modules, sorted by
        # name) on check and on build (a no-op build still writes it). Old compilers: E0005
        # unknown option.
        program=('module main; c struct Pt{x:u8;y:u32;} c union Mix{p:Pt;w:u64;b:u8[3];}'
                 'struct Outer{tag:u8;m:Mix; @layout::align(16) z:u16;} struct G<T>{v:T;}'
                 'fn main():i32{ return 42; }')
        source=self.fixture(program)
        report=source.parent/'layout.json'
        expected={'records':[
            {'name':'main.Mix','kind':'c union','size':8,'align':8,'fields':[
                {'name':'p','offset':0,'size':8,'align':4},{'name':'w','offset':0,'size':8,'align':8},
                {'name':'b','offset':0,'size':3,'align':1}]},
            {'name':'main.Outer','kind':'struct','size':32,'align':16,'fields':[
                {'name':'tag','offset':0,'size':1,'align':1},{'name':'m','offset':8,'size':8,'align':8},
                {'name':'z','offset':16,'size':2,'align':16}]},
            {'name':'main.Pt','kind':'c struct','size':8,'align':4,'fields':[
                {'name':'x','offset':0,'size':1,'align':1},{'name':'y','offset':4,'size':4,'align':4}]}]}
        result=self.invoke('check',source,'--emit-layout',report,'--format','json')
        self.assertEqual(result.returncode,0,self.envelope(result))
        self.assertEqual(json.loads(report.read_text()),expected)
        executable=source.parent/('el.exe' if os.name=='nt' else 'el')
        cache=source.parent/'cache'
        for _ in range(2):  # the second build is a no-op candidate: the report still appears
            report.unlink()
            result=self.invoke('build',source,'-o',executable,'--cache-root',cache,
                               '--emit-layout',report,'--format','json')
            self.assertEqual(result.returncode,0,self.envelope(result))
            self.assertEqual(json.loads(report.read_text()),expected)
        self.assertEqual(self.invoke('check',source,'--emit-layout',source,'--format','json')
                         .returncode!=0,True)

    def test_distinct_types(self):
        # H3.1c (spec section 5 + 15 C ABI rule 5, D-C63): `distinct D: T` is nominal, converts
        # only via `D.from_repr(t)` / `d.repr()`, inherits only `==` / `!=`, and is T in the IR
        # (size / align / call ABI). Old compilers: E0901 "declaration feature 'distinct'".
        program=('module main; import std::memory;'
                 'distinct Id: u64; distinct Ratio: f32; distinct Key: Id; distinct Quad: u32[4];'
                 'c struct S{a:u8; id:Id;} struct Holder{k:Key; r:Ratio;}'
                 'fn Id.next(self:Id):Id{ return Id.from_repr(self.repr()+1); }'
                 'fn pass(i:Id):Id{ return i; }'
                 'fn twice(r:Ratio):Ratio{ return Ratio.from_repr(r.repr()*2.0); }'
                 'fn quad(q:Quad):u32{ let a=q.repr(); return a[3]; }'
                 'static_assert(memory::size_of<Id>()==8 && memory::align_of<Quad>()==4'
                 ' && memory::size_of<S>()==16,"layout");'
                 'fn main():i32{ let a=Id.from_repr(40); let b=pass(a).next();'
                 ' if(b==a || b!=Id.from_repr(41)){return 1;}'
                 ' let h=Holder{k:Key.from_repr(b), r:twice(Ratio.from_repr(1.5))};'
                 ' if(h.k.repr().repr()!=41 || h.r.repr()!=3.0){return 2;}'
                 ' let s=S{a:1, id:Id.from_repr(7)}; if(s.id.repr()!=7){return 3;}'
                 ' if(quad(Quad.from_repr([1,2,3,4]))!=4){return 4;}'
                 ' if(Key.from_repr(b)!=Key.from_repr(b) || Key.from_repr(b)==Key.from_repr(a)){return 5;}'
                 # fix-distinct-eq nit: borrowed operands compare their pointees (`&D == &D`).
                 ' let ra=&a; let rb=&b; if(ra==rb || !(ra!=rb) || !(ra==&a) || a!=ra){return 6;}'
                 ' let r=&a; return (r.repr()+2) as i32; }')
        for mode in ('debug','release'):
            with self.subTest(mode=mode):
                self.native(program,42,mode=mode)
        # ABI = T (L31, L32; C twins wait for `extern C`): same IR signature / field as T,
        # never a wrapper struct; --emit-layout reports T's size / align.
        source=self.fixture('module main; distinct H: u64; distinct F: f32;'
                            'c struct CS{a:u8; h:H;} struct Pair{x:F; y:F;}'
                            'fn ph(h:H):H{ return h; } fn pt(h:u64):u64{ return h; }'
                            'fn pf(f:F):F{ return f; } fn ps(s:CS):CS{ return s; }'
                            'distinct Dev: u8*; fn pd(d:Dev):Dev{ return d; }'
                            'fn main():i32{ let s=ps(CS{a:1,h:ph(H.from_repr(2))});'
                            ' let f=pf(F.from_repr(1.0)); let p=Pair{x:f,y:f}; return pt(0) as i32; }')
        cache=source.parent/'cache'
        output=source.parent/('di.exe' if os.name=='nt' else 'di')
        report=source.parent/'layout.json'
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format',
                                       'json','--emit-llvm','--emit-layout',report))
        self.assertEqual(data['status'],'success',data)
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertIn('define internal i64 @crux_fn_main$ph(i64 %arg0)',ir)
        self.assertIn('define internal float @crux_fn_main$pf(float %arg0)',ir)
        self.assertIn('define internal ptr @crux_fn_main$pd(ptr %arg0)',ir)  # VkDevice shape
        self.assertIn('%crux_user_main.CS = type {i8, i64}',ir)
        self.assertIn('%crux_user_main.Pair = type {float, float}',ir)
        self.assertNotIn('crux_user_main.H',ir)
        records={r['name']:r for r in json.loads(report.read_text())['records']}
        self.assertEqual((records['main.H']['kind'],records['main.H']['size'],records['main.H']['align']),
                         ('distinct',8,8))
        self.assertEqual(records['main.CS']['fields'][1],{'name':'h','offset':8,'size':8,'align':8})
        d='distinct Id: u64; fn take(x:u64){} fn want(i:Id){} '
        rejects=[(d+'fn main(){ take(Id.from_repr(1)); }','E0102','expected u64, found bad::Id'),
                 (d+'fn main(){ let x:u64=3; want(x); }','E0102','expected bad::Id, found u64'),
                 (d+'fn main(){ want(5); }','E0102','expected bad::Id'),
                 (d+'distinct O: u64; fn main(){ let a:O=Id.from_repr(1); }','E0102',
                  'expected bad::O, found bad::Id'),
                 (d+'fn main(){ let a=Id.from_repr(1); let b=a+a; }','E0102',"operator '+' is not defined"),
                 (d+'fn main(){ let a=Id.from_repr(1); let b=a<a; }','E0102',"operator '<' is not defined"),
                 (d+'fn main(){ let a=Id{repr:1}; }','E0102','has no fields'),
                 (d+'fn main(){ let a=Id.from_repr(1); let b=a.repr; }','E0102','has no fields'),
                 (d+'fn main(){ let a=Id.from_repr(1); let b=a as u64; }','E0102',"'as' requires numeric"),
                 (d+'fn main(){ let a=Id.from_repr(true); }','E0102','expected u64, found bool'),
                 (d+'fn main(){ let a=Id.from_repr(1,2); }','E0102','takes one u64'),
                 ('struct P{x:u8;} distinct H: P; fn main(){ let a=H.from_repr(P{x:1}); let b=a==a; }',
                  'E0102',"'==' on distinct type 'H' needs it on"),
                 ('struct B{v:u8;} drop fn B(self:&mut B){} distinct H: B; fn main(){}','E0901',
                  'non-Copy representation'),
                 ('@layout::align(8) distinct H: u64; fn main(){}','E0801','does not attach'),
                 ('distinct H: H; fn main(){}','E0102','recursive by-value'),
                 # a distinct cycle as a c struct field must report, not recurse forever
                 ('distinct A: A; c struct S{a:A;} fn main(){}','E0102','recursive by-value'),
                 ('distinct A: B; distinct B: A; c struct S{a:A;} fn main(){}','E0102',
                  'recursive by-value')]
        for text,code,needle in rejects:
            with self.subTest(text=text):
                data=self.reject('module bad; '+text,code,'unsupported' if code=='E0901' else 'error')
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
                self.assertIn(needle,data['diagnostics'][0]['message'],data)

    def test_test_declarations(self):
        # L3 (D637-D640): `test "name" [panics P....] { }` is checked in every build and lowered
        # only by `--test`, whose `main` is crux_test_main (list / run protocol of `crux test`).
        # `assert` panics P0009 with the message, the condition text and the call's location.
        program=('module main; fn add(a:i32,b:i32):i32{ return a+b; }'
                 'fn main():i32{ return add(1,2); }'
                 'test "adds" { assert(add(1,2)==3); }'
                 'test "broken" { assert(add(1,2)==4, "math is broken"); }'
                 'test "overflow" panics P0001 { let x:i32=2147483647; let y=add(x,1); }')
        source=self.fixture(program)
        suffix='.exe' if os.name=='nt' else ''
        cache=source.parent/'cache'
        plain=source.parent/('plain'+suffix)
        data=self.envelope(self.invoke('build',source,'-o',plain,'--cache-root',cache,
                                       '--format','json','--emit-llvm'))
        self.assertEqual(data['status'],'success',data)
        ir=''.join(path.read_text() for path in (cache/'cache').glob('*/ir/*.ll'))
        self.assertNotIn('$test',ir)  # zero cost outside test builds
        self.assertNotIn('crux_test_main',ir)
        self.assertEqual(subprocess.run([str(plain)],timeout=10*SCALE).returncode,3)
        runner=source.parent/('tests'+suffix)
        data=self.envelope(self.invoke('build',source,'-o',runner,'--test','--format','json'))
        self.assertEqual(data['status'],'success',data)
        listed=subprocess.run([str(runner),'--crux-test-list'],capture_output=True,text=True,
                              timeout=10*SCALE)
        self.assertEqual(listed.stdout.splitlines(),
                         ['main\t-\tadds','main\t-\tbroken','main\tP0001\toverflow'])
        passed=subprocess.run([str(runner),'--crux-test-run','0'],capture_output=True,text=True,
                              timeout=10*SCALE)
        self.assertEqual(passed.returncode,0,passed.stderr)
        self.assertIn('crux-test-end 0',passed.stdout)
        failed=subprocess.run([str(runner),'--crux-test-run','1','0'],capture_output=True,
                              text=True,timeout=10*SCALE)
        self.assertNotEqual(failed.returncode,0)
        self.assertNotIn('crux-test-begin 0',failed.stdout)  # the abort ends the run
        self.assertIn('main.cx:1:',failed.stderr)
        self.assertIn('P0009: assertion failed: math is broken (add(1,2)==4)',failed.stderr)
        overflow=subprocess.run([str(runner),'--crux-test-run','2'],capture_output=True,
                                text=True,timeout=10*SCALE)
        self.assertIn('P0001',overflow.stderr)
        self.native('module main; fn main():i32{ assert(1+1==2); assert(true, "m"); return 7; }',7)
        self.native('module main; fn main():i32{ let n=3; assert(n<2); return 0; }',
                    panic='P0009: assertion failed: n<2')
        rejects=[('test "a" {} test "a" {}','E0880','duplicate test name'),
                 ('test "" {}','E0880','non-empty string'),
                 ('test "a\\tb" {}','E0880','without control characters'),
                 ('test "a" panics X1 {}','E0880','expected a panic code'),
                 ('test "a" { assert(1); }','E0102','expected bool'),
                 ('test "a" { assert(true, 1); }','E0102','optional string literal'),
                 ('test "a" { let x:i32=true; }','E0102','expected i32')]
        for text,code,needle in rejects:
            with self.subTest(text=text):
                data=self.reject('module bad; fn main(){} '+text,code)
                self.assertEqual(data['diagnostics'][0]['code'],code,data)
                self.assertIn(needle,data['diagnostics'][0]['message'],data)

    def test_distinct_interface_cache(self):
        # H3.1c: a pub distinct's representation is in the module interface: changing it
        # rebuilds the dependent module and its layout follows.
        source=self.module_fixture({
            'main.cx':'module app; import std::memory; import data;'
                      ' fn main():i32{ return memory::size_of<data::Id>() as i32 + data::make().repr() as i32; }',
            'data.cx':'module data; pub distinct Id: u32; pub fn make():Id{ return Id.from_repr(30); }'})
        dependency=source.parent/'data.cx'
        executable=source.parent/('dic.exe' if os.name=='nt' else 'dic')
        def build(expected):
            result=self.invoke('build',source,'-o',executable,'--format','json')
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,expected)
            metadata=next(json.loads(p.read_text()) for p in (WORK/'.crux/compiler/cache').glob('*/metadata.json') if json.loads(p.read_text())['output']==str(executable))
            return next(m['public_interface_fingerprint'] for m in metadata['modules'] if m['name']=='data')
        original=build(34)
        dependency.write_text(dependency.read_text().replace('Id: u32','Id: u64'))
        widened=build(38)
        self.assertNotEqual(widened,original)

    def test_layout_align_interface_cache(self):
        # L30 (D693): a pub struct's `@layout::align` is in the module interface, so editing it
        # changes the fingerprint, rebuilds the dependent module and the offsets follow. Old
        # compilers: E0901 (align had no effect) / an unchanged fingerprint.
        source=self.module_fixture({
            'main.cx':'module app; import std::memory; import data;'
                      ' struct Holder{c:u8;v:data::Value;}'
                      ' fn main():i32{ return memory::offset_of<Holder>(.v) as i32 + memory::size_of<data::Value>() as i32; }',
            'data.cx':'module data; @layout::align(16) pub struct Value{pub v:u8;}'})
        dependency=source.parent/'data.cx'
        executable=source.parent/('align.exe' if os.name=='nt' else 'align')
        timing=source.parent/'timing.json'
        def build(expected):
            result=self.invoke('build',source,'-o',executable,'--timings',timing,'--format','json')
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,expected)
            metadata=next(json.loads(p.read_text()) for p in (WORK/'.crux/compiler/cache').glob('*/metadata.json') if json.loads(p.read_text())['output']==str(executable))
            interface=next(m['public_interface_fingerprint'] for m in metadata['modules'] if m['name']=='data')
            return json.loads(timing.read_text())['cache_hit'],interface
        hit,original=build(32); self.assertFalse(hit)
        self.assertEqual(build(32),(True,original))
        dependency.write_text(dependency.read_text().replace('align(16)','align(32)'))
        hit,raised=build(64); self.assertFalse(hit); self.assertNotEqual(raised,original)
        # L30 private field (H3.1b2): `w` is private, but its align sizes the pub Value, so the
        # edit is an interface change too (old: field align refused, E0901 "(H3.1b2)").
        dependency.write_text('module data; pub struct Value{pub v:u8; @layout::align(8) w:u8;}')
        hit,private=build(24); self.assertFalse(hit); self.assertNotEqual(private,raised)
        self.assertEqual(build(24),(True,private))
        dependency.write_text(dependency.read_text().replace('align(8)','align(32)'))
        hit,widened=build(96); self.assertFalse(hit); self.assertNotEqual(widened,private)

    def test_target_overlapping_definitions_have_no_precedence(self):
        for first,second,target in [('family("posix")','os("linux")','linux-x64'),
                                    ('os("macos")','family("posix")','macos-arm64'),
                                    ('arch("x86_64")','os("windows")','windows-x64')]:
            for conditions in ((first,second),(second,first)):
                source=self.fixture(f'module overlap;@target::{conditions[0]} fn selected(){{}}@target::{conditions[1]} fn selected(){{}}')
                data=self.envelope(self.invoke('check',source,'--target',target,'--format','json'))
                diagnostic=data['diagnostics'][0]
                self.assertEqual(diagnostic['code'],'E0123',data)
                self.assertEqual(len(diagnostic['related']),1)
                self.assertIn('no precedence',diagnostic['message'])
        source=self.module_fixture({'main.cx':'module overlap;@target::family("posix") import a as backend;@target::os("linux") import b as backend;',
            'a.cx':'module a;','b.cx':'module b;'})
        data=self.envelope(self.invoke('check',source,'--target','linux-x64','--format','json'))
        self.assertEqual(data['diagnostics'][0]['code'],'E0123',data)

    def test_target_metadata_and_llvm_settings(self):
        native='windows' if os.name=='nt' else 'linux';other='linux' if native=='windows' else 'windows'
        source=self.fixture(f'module metadata;@target::os("{other}") fn unused():Missing{{return bad;}}fn main():i32{{return 42;}}')
        cache=source.parent/'cache';output=source.parent/('target.exe' if os.name=='nt' else 'target')
        data=self.envelope(self.invoke('build',source,'-o',output,'--cache-root',cache,'--format','json','--emit-llvm'))
        self.assertEqual(data['status'],'success',data)
        path=next((cache/'cache').glob('*/metadata.json'));metadata=json.loads(path.read_text())
        self.assertEqual(metadata['target_model']['os'],native)
        self.assertIn(f'target triple = "{metadata["target_model"]["llvm_triple"]}"',slot_ir(path.parent))
        spans=metadata['modules'][0]['inactive_spans'];self.assertEqual(len(spans),1)
        self.assertEqual(source.read_bytes()[spans[0]['start_byte']:spans[0]['end_byte']],f'@target::os("{other}") fn unused():Missing{{return bad;}}'.encode())
        caps=json.loads(self.invoke('capabilities','--target','macos-arm64').stdout)
        self.assertEqual(caps['target_model']['os'],'macos');self.assertIn('posix',caps['target_model']['families'])
        self.assertTrue(all(target['native_execution']=='unavailable' for target in caps['targets'] if target['name']!=caps['host']))

    def test_local_module_execution(self):
        source=self.module_fixture({
            "main.cx":'module app; import game::math; import game::other as more; fn main():i32{return math::twice(more::value)+math::bias;}',
            "game/math.cx":'module game::math; import game::shared as common; pub const bias:i32=common::bias; fn helper(x:i32):i32{return x*2;} pub fn twice(x:i32):i32{return helper(x);}',
            "game/other.cx":'module game::other; import game::shared; pub const value:i32=shared::bias+17; fn helper():i32{return 99;}',
            "game/shared.cx":'module game::shared; pub const bias:i32=2;',
        })
        for release in (False,True):
            executable=source.parent/("module.exe" if os.name=="nt" else "module")
            args=["build",source,"-o",executable,"--format","json"]+(["--release"] if release else [])
            result=self.invoke(*args); self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            self.assertEqual(subprocess.run([str(executable)]).returncode,40)
        # An explicit module root can differ from the entry source directory.
        nested=source.parent/"entry/main.cx"; nested.parent.mkdir(); nested.write_text(source.read_text())
        result=self.invoke("check",nested,"--module-root",source.parent,"--format","json")
        self.envelope(result); self.assertEqual(result.returncode,0)

    def test_module_diagnostics(self):
        cases=[
            ({"main.cx":"module app; import dep as main; fn main(){}","dep.cx":"module dep;"},"E0101","main.cx"),
            ({"main.cx":'module app; import dep; fn main(){let x=dep::hidden;}',"dep.cx":"module dep; const hidden:i32=1;"},"E0111","main.cx"),
            ({"main.cx":"module app; import missing; fn main(){}"},"E0110","main.cx"),
            ({"main.cx":'module app; import dep; fn main(){dep::hidden();}',"dep.cx":"module dep; fn hidden(){}"},"E0111","main.cx"),
            ({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module wrong;"},"E0112","main.cx"),
            ({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module dep; fn broken(){let x:bool=3;}"},"E0102","dep.cx"),
            ({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module dep; fn broken(}"},"E0003","dep.cx"),
            ({"main.cx":"module app; import dep; import dep; fn main(){}","dep.cx":"module dep;"},"E0101","main.cx"),
            ({"main.cx":"module app; import dep; fn dep(){}","dep.cx":"module dep;"},"E0101","main.cx"),
            ({"main.cx":"module app; import dep; fn main(){let dep=1; dep.f();}","dep.cx":"module dep; pub fn f(){}"},"E0102","main.cx"),
            ({"main.cx":"module app; import dep; fn main(){let x=unknown.f();}","dep.cx":"module dep;"},"E0110","main.cx"),
        ]
        for files,code,file in cases:
            with self.subTest(code=code,files=files):
                source=self.module_fixture(files)
                result=self.invoke("check",source,"--format","json"); data=self.envelope(result)
                self.assertNotEqual(result.returncode,0)
                d=data["diagnostics"][0]; self.assertEqual(d["code"],code,data)
                self.assertEqual(Path(d["primary_span"]["file"]).name,file)
                if code=="E0102" and file=="dep.cx":
                    text=files[file]; span=d["primary_span"]
                    self.assertEqual(text.encode()[span["start_byte"]:span["end_byte"]],b"3")
                    human=self.invoke("check",source)
                    self.assertIn(str(source.parent/"dep.cx"),human.stderr)
        source=self.module_fixture({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module dep; import app;"})
        data=self.envelope(self.invoke("check",source,"--format","json"))
        self.assertEqual(data["status"],"unsupported")
        self.assertEqual(data["diagnostics"][0]["code"],"E0901")

    def test_imported_panic_location(self):
        source=self.module_fixture({"main.cx":'module app; import dep; fn main(){let x=dep::inc(255);}',"dep.cx":"module dep;\npub fn inc(x:u8):u8 {return x+1;}"})
        for mode in ([],["--release"]):
            executable=source.parent/("panic.exe" if os.name=="nt" else "panic")
            result=self.invoke("build",source,"-o",executable,"--format","json",*mode)
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            run=subprocess.run([str(executable)],capture_output=True,text=True)
            self.assertNotEqual(run.returncode,0); self.assertIn("dep.cx:2:",run.stderr); self.assertIn("P0001",run.stderr)

    def test_module_cache_and_output_protection(self):
        source=self.module_fixture({"main.cx":'module app; import dep; fn main():i32{return dep::value();}',"dep.cx":"module dep; pub fn value():i32{return hidden();} fn hidden():i32{return 1;}"})
        dep=source.parent/"dep.cx"; executable=source.parent/"cache.exe"; timing=source.parent/"timing.json"
        def build():
            result=self.invoke("build",source,"-o",executable,"--timings",timing,"--format","json")
            self.envelope(result); self.assertEqual(result.returncode,0,result.stderr)
            return json.loads(timing.read_text())
        self.assertFalse(build()["cache_hit"]); self.assertTrue(build()["cache_hit"])
        dep.write_text(dep.read_text().replace("return 1;","return 2;"))
        self.assertFalse(build()["cache_hit"])
        self.assertEqual(subprocess.run([str(executable)]).returncode,2)
        raw=dep.read_bytes()
        data=self.envelope(self.invoke("build",source,"-o",dep,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0005"); self.assertEqual(dep.read_bytes(),raw)
        for command in ("check","build"):
            data=self.envelope(self.invoke(command,source,"--timings",dep,"--format","json"))
            self.assertEqual(data["diagnostics"][0]["code"],"E0005"); self.assertEqual(dep.read_bytes(),raw)
        data=self.envelope(self.invoke("build",source,"-o",executable,"--timings",executable,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0005")
        dep.unlink()
        data=self.envelope(self.invoke("build",source,"-o",executable,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0110")

    def test_output_hardlink_protection(self):
        source=self.fixture("module protect; fn main(){}")
        alias=source.parent/"linked-source.exe"
        try: os.link(source,alias)
        except OSError as error: self.skipTest("filesystem denied hard-link creation: "+str(error))
        original=source.read_bytes()
        data=self.envelope(self.invoke("build",source,"-o",alias,"--format","json"))
        self.assertEqual(data["diagnostics"][0]["code"],"E0005")
        self.assertEqual(source.read_bytes(),original)

    @unittest.skipIf(os.name=="nt","POSIX PATH lookup regression")
    def test_invocation_through_path(self):
        source=self.fixture("module path_lookup; fn main():i32{return 7;}")
        env=dict(os.environ); env["PATH"]=str(COMPILER.parent)+os.pathsep+env.get("PATH","")
        result=subprocess.run([COMPILER.name,"run",str(source)],cwd=WORK,env=env,capture_output=True,text=True,timeout=30 * SCALE)
        self.assertEqual(result.returncode,7,result.stdout+result.stderr)

    def test_floating_programs(self):
        programs=[
            ("fn main():i32{return (1.5+2.5) as i32;}",4),
            ("fn half(x:f32):f32{return x/2;} fn main():i32{return half(15) as i32;}",7),
            ("fn main():i32 {let x=1_250.0e-2; return x as i32;}",12),
            ("fn main():i32 {var x:f32=3.25; x*=2.0; return x as i32;}",6),
            ("fn reciprocal(x:f64):f64{return 1.0/x;} fn main():i32{if(reciprocal(-0.0)<0.0){return 3;}return 9;}",3),
            ("fn nan(x:f64):f64{return x/x;} fn main():i32{let n=nan(0.0);if(n!=n && !(n<n) && !(n==n)){return 5;}return 9;}",5),
            ("const infinity:f64=1.0/0.0; fn main():i32{if(infinity>1e300){return 8;}return 0;}",8),
            ("fn f(x:u64):f32{return x as f32;} const input:u64=9223372586610589697; const rounded:f32=input as f32; fn main():i32{if(rounded==f(input)){return 1;}return 2;}",1),
            ("fn ordered(a:f64,b:f64,c:f64):f64{return (a+b)+c;} fn main():i32{return ordered(1e30,-1e30,1.0) as i32;}",1),
            ("fn f(x:f32):f64{return x as f64;} fn main():i32{return f(12.5) as i32;}",12),
            ("fn narrow(x:f64):f32{return x as f32;} fn main():i32{return narrow(7.5) as i32;}",7),
            ("fn f(x:i64):f64{return x as f64;} fn main():i32{return f(-12) as i32+20;}",8),
            ("fn f(x:f64):i64{return x as i64;} fn main():i32{if(f(-9223372036854775808.0)==-9223372036854775808){return 9;}return 0;}",9),
            ("fn main():i32{let x:f32=0xff;return x as i32;}",255),
            ("fn main():i32{let x:f64=0x1_0000_0000_0000_0000;let y:f64=0b10000000000000000000000000000000000000000000000000000000000000000;if(x==y && y==18446744073709551616.0){return 2;}return 0;}",2),
            ("fn main():i32{let x:f32=1;let y:f32=2;return (x+y) as i32;}",3),
            ("fn main():i32{let x:f32=1e-50;let y:f64=1e-5000;if(x==0.0 && y==0.0){return 4;}return 0;}",4),
            ("fn narrow(x:f64):f32{return x as f32;} fn main():i32{let x=narrow(1.0/0.0);if(x>1e30){return 6;}return 0;}",6),
        ]
        for body,expected in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native("module floats; "+body,expected,mode=mode)

    def test_floating_cast_traps(self):
        programs=[
            "fn f(x:f64):u8{return x as u8;} fn main(){let x=f(256.0);}",
            "fn f(x:f64):u8{return x as u8;} fn main(){let x=f(-1.0);}",
            "fn f(x:f64):i8{return x as i8;} fn main(){let x=f(-129.0);}",
            "fn f(x:f32):u8{return x as u8;} fn main(){let x=f(-1.0);}",
            "fn f(x:f64):i64{return x as i64;} fn main(){let x=f(9223372036854775808.0);}",
            "fn f(x:f64):u64{return x as u64;} fn main(){let x=f(18446744073709551616.0);}",
            "fn f(x:f32):i32{return x as i32;} fn main(){let x=f(2147483648.0);}",
            # Lower bounds where min - 1 is not exact (the `v < min` test) and -infinity.
            "fn f(x:f64):i64{return x as i64;} fn main(){let x=f(-9223372036854777856.0);}",
            "fn f(x:f32):i32{return x as i32;} fn main(){let x=f(-2147483904.0);}",
            "fn f(x:f64):i32{return x as i32;} fn main(){let x=f(-1.0/0.0);}",
            "fn f(x:f64):i32{return x as i32;} fn main(){let x=f(0.0/0.0);}",
            "fn f(x:f64):i32{return x as i32;} fn main(){let x=f(1.0/0.0);}",
            "fn f(x:f64):f32{return x as f32;} fn main(){let x=f(1e300);}",
        ]
        for body in programs:
            for mode in ("debug","release"):
                with self.subTest(body=body,mode=mode): self.native("module float_traps; "+body,panic="P0004",mode=mode)
        # Casts truncate toward zero, then check the range: runtime and constant folding agree.
        truncating = """module float_values;
fn u(x: f64): u8 { return x as u8; }
fn s(x: f64): i8 { return x as i8; }
fn w(x: f64): i64 { return x as i64; }
fn h(x: f32): u8 { return x as u8; }
fn main(): i32 {
    if (u(255.5) != 255 || u(-0.5) != 0 || u(-0.999) != 0 || h(255.75) != 255) { return 1; }
    if (s(-128.5) != -128 || s(127.9) != 127 || s(-0.5) != 0) { return 2; }
    if (w(-9223372036854775808.0) != -9223372036854775807 - 1) { return 3; }
    let a = (-0.5) as u8;
    let b = 255.5 as u8;
    let c = (-128.5) as i8;
    if (a != 0 || b != 255 || c != -128) { return 4; }
    return 42;
}
"""
        for mode in ("debug","release"):
            with self.subTest(mode=mode): self.native(truncating,42,mode=mode)

    def test_floating_diagnostics(self):
        cases=[
            ("let x=1e400;","E0501"),("let x:f32=1e100;","E0501"),
            ("let x=(0.0/0.0) as i32;","E0501"),("let x=256.0 as u8;","E0501"),
            ("let x=1e300 as f32;","E0501"),("let x=(-1.0) as u8;","E0501"),("let x=(-129.0) as i8;","E0501"),("let x=1.0%2.0;","E0102"),
            ("let x=~1.0;","E0102"),("if(1.0){}","E0102"),
            ("let a:f32=1.0;let b:f64=a;","E0102"),
            ("let x=1e+;","E0003"),("let x=1._5;","E0003"),("let x=1e_2;","E0003"),
        ]
        for body,code in cases:
            with self.subTest(body=body):self.reject("module float_errors; fn main(){"+body+"}",code)

    def test_pointer_width_scalars(self):
        for mode in ("debug","release"):
            self.native("module sized; fn f(x:usize):usize{return x+1;} fn main():i32 {let x:usize=41;return f(x) as i32;}",42,mode=mode)
            self.native("module sized; fn shift(x:u8,n:u64):u8{return x<<n;} fn main():i32{return shift(3,2) as i32;}",12,mode=mode)
            self.native("module sized; fn f(x:isize):isize{return -x;} fn main(){let x=f(-9223372036854775808);}",panic="P0001",mode=mode)

    C_INTEROP_IN_LANGUAGE = {"c_union_access_in_unsafe", "c_union_member_access_requires_unsafe"}

    def test_c_interop_contract_and_unsupported_cases(self):
        capabilities=json.loads(self.invoke("capabilities","--format","json").stdout)
        self.assertEqual(capabilities["language_version"],"0.2-draft")
        self.assertEqual(capabilities["supported_c_interop_seed_cases"],[],"implement real mixed-language fixture execution before advertising C support")
        self.assertEqual(capabilities["c_interop_checkpoints"],{"M3a":"unsupported","M3b":"unsupported","M3c":"unsupported"})
        results=[]
        for case in C_INTEROP["cases"]:
            with self.subTest(case=case["id"]):
                folder=self.fixture("module probe; fn main(){}").parent
                for name,content in case["files"].items():
                    path=folder/name; path.parent.mkdir(parents=True,exist_ok=True)
                    path.write_text(adapt_legacy_source(content) if name.endswith((".crn",".cx")) else content,encoding="utf-8")
                if case["id"] in self.C_INTEROP_IN_LANGUAGE:
                    # H3.1b3 (D704): pure-Crux C-union cases (no C file, no extern C) run against
                    # their expected outcome now; mixed-language support stays unadvertised.
                    (name,_),=case["files"].items()
                    expected=case["expected"]
                    if expected["status"]=="run_success":
                        self.native(adapt_legacy_source(case["files"][name]),expected["exit_code"])
                    else:
                        data=self.reject(adapt_legacy_source(case["files"][name]),expected["diagnostic_code"])
                        self.assertEqual(data["diagnostics"][0]["code"],expected["diagnostic_code"],data)
                    results.append({"id":case["id"],"minimum_checkpoint":case["minimum_checkpoint"],"status":"passed","reason":"pure Crux (c union, H3.1b3)"})
                    continue
                if case["kind"]=="header_binding":
                    result=self.invoke("bind-c","--header",folder/case["binding_request"]["header"],"--module",case["binding_request"]["module"],"--format","json")
                    data=self.envelope(result)
                    self.assertEqual(data["status"],"unsupported"); self.assertEqual(data["diagnostics"][0]["code"],"E0901")
                else:
                    checked=0
                    for name in case["files"]:
                        if name.endswith((".crn",".cx")):
                            checked+=1
                            data=self.envelope(self.invoke("check",folder/name,"--format","json"))
                            self.assertEqual(data["status"],"unsupported"); self.assertEqual(data["diagnostics"][0]["code"],"E0901")
                    self.assertGreater(checked,0,"every C source case must actually be checked")
                results.append({"id":case["id"],"minimum_checkpoint":case["minimum_checkpoint"],"status":"unsupported","reason":"entire C extension absent; intended ABI/importer assertions not executed"})
        (REPORT_WORK/"c-interop-seed-results.json").write_text(json.dumps({"schema_version":"0.1","cases":results},indent=2))
        missing=self.envelope(self.invoke("check",WORK/"missing-again.cx","--format","json"))
        self.assertEqual(missing["diagnostics"][0]["code"],"E9000")

    def test_semantic_recovery_per_declaration(self):
        # R3b.1 (editor-tooling-r3.md D201): every phase keeps checking after a failed
        # declaration and reports each one; uses of a failed declaration stay silent.
        def codes(source, *options):
            data = self.envelope(self.invoke("check", source, "--format", "json", *options))
            self.assertEqual(data["status"], "error", data)
            return [d["code"] for d in data["diagnostics"]]
        phases = {
            "declare": ("module p; struct A{n:i32;} struct A{n:i32;} fn f(){} fn f(){} fn main(){}",
                        ["E0101", "E0101"]),
            # D223: the first declaration stays usable, so a use checks against it.
            "declare_first": ("module p; fn f():i32{return 1;} fn f():bool{return true;} "
                              "fn main(){let x:bool=f();}", ["E0101", "E0102"]),
            "const": ("module p; const A: i32 = nope(); const B: i32 = missing(); "
                      "fn g(a: u8[A]){} struct S{a:u8[B];} fn main():i32{let c: u8[A] = [0; A]; return A + B;}",
                      ["E0100", "E0100"]),
            "signature": ("module p; fn f(x: Unknown1){} fn g(): Unknown2 {} struct S{v:Unknown3;} "
                          "fn h(s:S){} fn main(){f(1); let s:S=S{v:1};}",
                          ["E0100", "E0100", "E0100"]),
            "layout": ("module p; struct A{a:A;} struct B{b:B;} struct C{a:A;} "
                       "fn use(c:&C){} fn main(){}", ["E0102", "E0102"]),
            # A user declared before the recursive type: the failing chain is poisoned whole,
            # so the cycle reports once (D224).
            "layout_user_first": ("module p; struct C{a:A;} struct A{a:A;} fn main(){}", ["E0102"]),
            "layout_optional": ("module p; struct C{a:A?;} struct A{a:A?;} fn main(){}", ["E0102"]),
            "layout_array": ("module p; struct C{a:A[2];} struct A{a:A[2];} fn main(){}", ["E0102"]),
            "layout_mutual": ("module p; struct C{a:A;} struct A{b:B;} struct B{a:A;} fn main(){}",
                              ["E0102"]),
            "body": ("module p; fn a():i32{return true;} fn b(){let x:bool=1;} fn main(){a(); b();}",
                     ["E0102", "E0102"]),
            "borrow": ("module p; struct Item{n:i32;} fn take(x:own Item){} "
                       "fn a():i32{let x=new Item{n:1};take(move x);return x.n;} "
                       "fn b():i32{let y=new Item{n:2};take(move y);return y.n;} fn main(){}",
                       ["E0201", "E0201"]),
        }
        for phase, (text, expected) in phases.items():
            with self.subTest(phase=phase):
                self.assertEqual(codes(self.fixture(text)), expected)
        # Loader: each failed import reports; later imports still load.
        source = self.module_fixture({"main.cx": "module app; import missing_one; import data; "
                                                 "import missing_two; fn main(){}",
                                      "data.cx": "module data; pub fn answer():i32{return 1;}"})
        self.assertEqual(codes(source), ["E0110", "E0110"])
        # An import error recovered from earlier stays ahead of a later unit's E0123 (D202).
        source = self.module_fixture({"main.cx": "module app; import missing_one; import dep; fn main(){}",
                                      "dep.cx": 'module dep; @target::family("posix") fn s(){} '
                                                '@target::os("linux") fn s(){}'})
        self.assertEqual(codes(source, "--target", "linux-x64"), ["E0110", "E0123"])
        # An imported unit's errors come first (dependency order); the importer's uses of its
        # failed declarations stay silent, its own errors still report.
        source = self.module_fixture({"main.cx": "module app; import dep; "
                                                 "fn main(){dep::f(1);} fn g(){let x:bool=1;}",
                                      "dep.cx": "module dep; pub fn f(x: Missing){}"})
        data = self.envelope(self.invoke("check", source, "--format", "json"))
        self.assertEqual([d["code"] for d in data["diagnostics"]], ["E0100", "E0102"], data)
        self.assertTrue(data["diagnostics"][0]["primary_span"]["file"].endswith("dep.cx"), data)
        # The per-file cutoff (D204) applies to semantic errors too.
        many = self.fixture("module p; " + "".join(f"fn case{i}(){{let x:bool={i};}} " for i in range(40)))
        default = codes(many)
        self.assertEqual(default.count("E0102"), 32, default)
        self.assertEqual(default[-1], "E0002", default)
        limited = codes(many, "--error-limit", "3")
        self.assertEqual(limited, ["E0102"] * 3 + ["E0002"])
        self.assertEqual(codes(many, "--error-limit", "0"), ["E0102"] * 40)
        # Any error -> no object (D203).
        executable = many.parent / "must-not-exist.exe"
        self.envelope(self.invoke("build", many, "-o", executable, "--format", "json"))
        self.assertFalse(executable.exists())
        capabilities = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        self.assertEqual(capabilities["semantic_recovery"], "declarations")

    def test_parser_recovery_never_generates_code(self):
        source=self.fixture("module recovery; fn main(){let first=; let second=; return;}")
        executable=source.parent/"must-not-exist.exe"
        result=self.invoke("build",source,"-o",executable,"--format","json")
        data=self.envelope(result)
        self.assertEqual([d["code"] for d in data["diagnostics"]],["E0003","E0003"])
        self.assertEqual(data["checks"]["syntax"],"failed"); self.assertEqual(data["checks"]["types"],"partial")
        self.assertFalse(executable.exists())
        self.assertEqual(result.stdout,self.invoke("build",source,"-o",executable,"--format","json").stdout)
        declaration=self.fixture("module recovery; fn broken(value:){} fn main(){let value=;}")
        data=self.envelope(self.invoke("check",declaration,"--format","json"))
        self.assertEqual(len(data["diagnostics"]),2)
        limited=self.fixture("module recovery; fn main(){"+"let x=;"*100+"}")
        data=self.envelope(self.invoke("check",limited,"--format","json"))
        self.assertEqual(data["diagnostics"][-1]["code"],"E0002")
        self.assertLessEqual(len(data["diagnostics"]),33)
        imported=self.module_fixture({"main.cx":"module app; import dep; fn main(){}","dep.cx":"module dep; fn f(){let x=; let y=;}"})
        data=self.envelope(self.invoke("check",imported,"--format","json"))
        self.assertEqual(len(data["diagnostics"]),2)
        self.assertTrue(all(Path(d["primary_span"]["file"]).name=="dep.cx" for d in data["diagnostics"]))

    def test_syntax_recovery_checks_what_parsed(self):
        # R3b.2 (editor-tooling-r3.md D203, D227): past recovered syntax errors the file still
        # type-checks; a resynced body is skipped, a declaration that failed to parse stays as a
        # silent placeholder, and nothing is ever lowered.
        def run(command, text, *options):
            source = self.fixture(text)
            data = self.envelope(self.invoke(command, source, "--format", "json", *options))
            self.assertEqual(data["status"], "error", data)
            return source, [d["code"] for d in data["diagnostics"]], data["checks"]
        # A syntax error in a() and a type error in b(): both report, syntax first (D202);
        # b() still calls a() through its signature.
        _, codes, checks = run("check", "module p; fn a(): i32 { let x = ; return x; } "
                                        "fn b() { let n: i32 = a(); let y: bool = n; } fn main() {}")
        self.assertEqual(codes, ["E0003", "E0102"])
        self.assertEqual((checks["syntax"], checks["types"], checks["ownership"]),
                         ("failed", "failed", "not_run"))
        # Broken signatures and declarations: uses stay silent (no E0100 cascade); an
        # unrelated body still reports.
        broken = ("module p; fn a(x: ): i32 { return 1; } struct S { v: ; } const C: i32 = ; "
                  "type T = ; enum E { , } fn use() { let r: i32 = a(1); } fn s() { let s = S{v: 1}; } "
                  "fn c(): i32 { return C; } fn t(v: T) {} fn e(): E { return E::q; } "
                  "fn main() { let z: bool = 2; }")
        _, codes, _ = run("check", broken)
        self.assertEqual(codes, ["E0003"] * 5 + ["E0102"])
        # A placeholder never makes a real declaration of its name a duplicate (no E0101
        # cascade), before or after it, across kinds; real duplicates still report.
        for text in ("module p; fn a(: ) {} fn a() {} fn main() { a(); }",
                     "module p; fn a() {} fn a(: ) {} fn main() { a(); }",
                     "module p; struct a { v: ; } fn a() {} fn main() {}",
                     "module p; fn a() {} struct a { v: ; } fn main() {}",
                     "module p; const a: i32 = ; fn a(: ) {} fn main() {}"):
            with self.subTest(text=text):
                _, codes, _ = run("check", text)
                self.assertTrue(codes and all(code == "E0003" for code in codes), codes)
        _, codes, _ = run("check", "module p; fn x(: ) {} fn a() {} fn a() {} fn main() {}")
        self.assertEqual(codes, ["E0003", "E0101"])
        # An incomplete file never produces an object, even when what parsed type-checks.
        for text in ("module p; fn main() { let z: i32 = 2; ",
                     "module p; fn main(): i32 { let z: i32 = ; return 0; }",
                     "module p; fn helper( fn main() {}"):
            with self.subTest(text=text):
                source = self.fixture(text)
                executable = source.parent / "must-not-exist.exe"
                data = self.envelope(self.invoke("build", source, "-o", executable, "--format", "json"))
                self.assertEqual(data["status"], "error", data)
                self.assertTrue(all(d["code"] == "E0003" for d in data["diagnostics"]), data)
                self.assertEqual(data["checks"]["types"], "partial", data)
                self.assertNotEqual(data["checks"].get("code_generation"), "passed", data)
                self.assertFalse(executable.exists())

    def test_syntax_recovery_interface_impl(self):
        # c2 slice 4: a failed interface / impl member resyncs inside its block, so later members
        # keep Self in scope and the block's uses stay quiet (no cascade); others still report.
        # IS1 A5: a legacy `impl` block is one E0701 (head to its balanced `}`, any depth or
        # broken member inside) and parsing resumes at the next item.
        def codes(text):
            data = self.envelope(self.invoke("check", self.fixture(text), "--format", "json"))
            self.assertEqual(data["status"], "error", data)
            return [d["code"] for d in data["diagnostics"]]
        head = "module p; interface I { fn a(self: &Self): i32; fn b(): Self; }\nstruct S impl I { v: i32; }\n"
        cases = {
            # Broken requirement: the interface is a quiet placeholder for its conformance.
            "requirement": "module p; interface I { fn a(self: &Self,): ; fn b(): Self; }\nstruct S impl I { v: i32; }\n"
                           "fn S.b(): Self { return Self { v: 1 }; }\nfn main() {}",
            "unclosed interface": "module p; struct S impl J { v: i32; } interface J { fn a(self: &Self): i32;",
        }
        for label, text in cases.items():
            with self.subTest(case=label):
                found = codes(text)
                self.assertTrue(found and all(c == "E0003" for c in found), found)
        methods = "fn S.a(self: &S): i32 { return 1; }\nfn S.b(): Self { return Self { v: 1 }; }\n"
        legacy = {
            "broken member": "impl I for S { fn a(self: &S): i32 { let x = ; return 1; } }\n",
            "deep nesting": "impl I for S { fn a(self: &S): i32 { " + "{ " * 3000 + "}" * 3000 + " return 1; } }\n",
            "pub": "pub impl I for S { }\n",
            "generic": "impl<T> I for S { fn a(self: &S): i32 { return 1; } }\n",
            # is1-a5 nit: a head cut by a stray `}` consumes it (one E0701, no E0003).
            "stray brace": "impl I for S }\n",
        }
        for label, block in legacy.items():
            with self.subTest(legacy=label):
                # A type error after the block still reports (recovery progressed).
                self.assertEqual(codes(head + methods + block + "fn main() { let k: bool = 1; }"),
                                 ["E0701", "E0102"])
        self.assertEqual(codes(head + methods + "fn main() {}\nimpl I for S { fn a(self: &S): i32 { return 1; }"),
                         ["E0701"])

    def test_syntax_addendum_seeds(self):
        capabilities=json.loads(self.invoke("capabilities","--format","json").stdout)
        self.assertEqual(capabilities["syntax_addendum_version"],"0.3-draft")
        supported=set(capabilities["supported_syntax_seed_cases"])
        results=[]
        for case in SYNTAX["cases"]:
            text=adapt_legacy_source(case["files"]["main.crn"])
            with self.subTest(case=case["id"]):
                if case["id"] not in supported:
                    self.reject(text,"E0901","unsupported")
                    results.append({"id":case["id"],"status":"unsupported","reason":"ownership or interfaces not implemented"})
                else:
                    expected=case["expected"]
                    if expected["status"]=="compile_error":
                        self.reject(text,expected["diagnostic_code"])
                    else:
                        for mode in ("debug","release"):
                            self.native(text,expected.get("exit_code"),expected.get("diagnostic_code"),mode)
                    results.append({"id":case["id"],"status":"passed"})
        # IS1 A4: the M4 interface cases run in the conformance form (`struct T impl I` + `fn T.m`);
        # multiple_compatible_interfaces now runs (reverses D593); `pending_step` ones wait (R4d d1 `&I`).
        self.assertEqual(supported,{case["id"] for case in SYNTAX["cases"] if case["minimum_stage"] in ("M1","M2","M4") and "pending_step" not in case})
        (REPORT_WORK/"syntax-seed-results.json").write_text(json.dumps({"schema_version":"0.1","cases":results},indent=2))

    def test_inline_hints_are_checked_functions(self):
        for mode in ("debug","release"):
            self.native("module hints; noinline fn twice(x:i32):i32{return x*2;} fn main():i32{return twice(21);}",42,mode=mode)
            self.native("module hints; inline fn sum(a:u8,b:u8):u8{return a+b;} fn first(x:u8):u8{return x+1;} fn second(x:u8):u8{return 1/x;} fn main(){let x=sum(first(255),second(0));}",panic="P0001",mode=mode)
        self.reject("module hints; inline fn invalid():i32{return true;} fn main(){let x=invalid();}","E0102")
        self.reject("module hints; inline noinline fn invalid(){} fn main(){}","E0003")
        self.reject("module hints; inline const x:i32=1; fn main(){}","E0003")


    ARRAY_BASICS = """module main;

struct Pixel {
    r: u8;
    g: u8;
}

fn sum(values: Slice<u8>): u32 {
    var total: u32 = 0;
    var i: usize = 0;
    while (i < values.len()) {
        total += values[i];
        i += 1;
    }
    return total;
}

fn first(values: Slice<u8>): u8 {
    return values[0];
}

fn fill(target: &mut u8[4], value: u8) {
    var i: usize = 0;
    while (i < target.len()) {
        target[i] = value;
        i += 1;
    }
}

fn copy_change(values: u8[4]): u8 {
    var local = values;
    local[0] = 99;
    return local[0];
}

fn main(): i32 {
    var bytes: u8[4] = [1, 2, 3, 4];
    bytes[1] = 20;
    let total = sum(&bytes);
    if (total != 28) { return 1; }
    if (copy_change(bytes) != 99 || bytes[0] != 1) { return 2; }
    fill(&mut bytes, 7);
    if (sum(&bytes) != 28) { return 3; }
    let grid: i32[2][3] = [[1, 2], [3, 4], [5, 6]];
    if (grid[2][1] != 6 || grid.len() != 3 || grid[0].len() != 2) { return 4; }
    let pixels: Pixel[2] = [Pixel { r: 1, g: 2 }, { r: 3, g: 4 }];
    if (pixels[1].g != 4) { return 5; }
    let view: Slice<u8> = &bytes;
    if (first(view) != 7 || view.len() != 4) { return 6; }
    return 42;
}
"""

    ARRAY_VIEWS = """module main;

struct Buffer {
    data: u8[4];
    used: usize;
}

fn id(values: Slice<u8>): Slice<u8> {
    return values;
}

fn view(source: &u8[4]): Slice<u8> {
    return &*source;
}

fn pick(a: Slice<u8>, b: Slice<u8>): Slice<u8> from b {
    return b;
}

fn push(buffer: &mut Buffer, value: u8) {
    buffer.data[buffer.used] = value;
    buffer.used += 1;
}

fn main(): i32 {
    var buffer = Buffer { data: [0, 0, 0, 0], used: 0 };
    push(&mut buffer, 5);
    push(&mut buffer, 6);
    if (buffer.data[1] != 6 || buffer.used != 2) { return 1; }
    let held = new Buffer { data: [9, 8, 7, 6], used: 4 };
    if (held.data[3] != 6) { return 2; }
    let s = id(&buffer.data);
    if (s[0] != 5) { return 3; }
    let raw: u8[4] = [1, 2, 3, 4];
    let v = view(&raw);
    if (v[3] != 4) { return 4; }
    let other: u8[2] = [7, 8];
    let p = pick(&raw, &other);
    if (p.len() != 2 || p[1] != 8) { return 5; }
    var maybe: (u8?)[2] = [null, 3];
    if (maybe[0] != null) { return 6; }
    maybe[0] = 1;
    if let got = maybe[1] { if (got != 3) { return 7; } } else { return 8; }
    var total: u32 = 0;
    for (var i: usize = 0; i < raw.len(); i += 1) { total += raw[i]; }
    if (total != 10) { return 9; }
    let empty: u8[0] = [];
    if (empty.len() != 0) { return 10; }
    let opt: (u8[2])? = [4, 5];
    if let arr = opt { if (arr[1] != 5) { return 11; } }
    return 42;
}
"""

    def test_fixed_arrays_and_slices_execute(self):
        caps = json.loads(self.invoke("capabilities", "--format", "json").stdout)
        for feature in ("fixed_arrays", "array_literals", "checked_indexing", "shared_slices",
                        "repeat_literals", "constant_lengths", "mutable_slices", "subslicing",
                        "type_aliases", "inprocess_llvm"):
            self.assertIn(feature, caps["features"])
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.ARRAY_BASICS, 42, mode=mode)
                self.native(self.ARRAY_VIEWS, 42, mode=mode)
                self.native("""module main;
fn get(values: Slice<u8>, i: usize): u8 { return values[i]; }
fn main(): i32 { let bytes: u8[3] = [1, 2, 3]; var i: usize = 3; return get(&bytes, i) as i32; }
""", panic="P0006", mode=mode)
                self.native("""module main;
fn main(): i32 { var a: u8[2] = [1, 2]; var i: usize = 2; a[i] = 0; return 0; }
""", panic="P0006", mode=mode)

    def test_large_constant_array_literal_compiles_quickly(self):
        # A 4096-element insertvalue chain took 20 s in LLVM -O0; constant literals stay constant.
        values = ", ".join(["1"] * 4096)
        started = time.monotonic()
        self.native("module main; fn main(): i32 { var a: u8[4096] = [" + values +
                    "]; a[5] = 2; return a[5] as i32; }", 2)
        self.assertLess(time.monotonic() - started, 8.0)
        # No element count cap (the old one was 65536): storage bounds literals.
        values = ", ".join(["1"] * 70000)
        self.native("module main; fn main(): i32 { let a: u8[70000] = [" + values +
                    "]; return (a[69999] as i32) + 41; }", 42)

    AGGREGATE_COPIES = """module main;
struct Inner { v: u8[3]; w: i32; }
struct S { x: i32; d: u8[3]; inner: Inner; }
struct P { a: S; b: S; }
fn make(x: i32): S { return S { x: x, d: [1, 2, 3], inner: Inner { v: [4, 5, 6], w: x } }; }
fn alias(s: S, m: &mut S): i32 { m.x = 100; m.d[0] = 50; return s.x + s.d[0] as i32; }
fn record(out: &mut i32, s: S) { *out = s.x * 10 + s.d[1] as i32; }
fn captured(out: &mut i32) { var x = make(3); defer record(out, x); x.x = 9; x.d[1] = 9; }
fn main(): i32 {
    var a = make(1);
    var b = a;
    b.x = 5; b.d[0] = 9; b.inner.v[2] = 0;
    if (a.x != 1 || a.d[0] != 1 || a.inner.v[2] != 6) { return 1; }
    let c = b.inner;
    b.inner.w = 77;
    if (c.w != 1 || c.v[2] != 0) { return 2; }
    var s = make(4);
    if (alias(s, &mut s) != 5 || s.x != 100 || s.d[0] != 50) { return 3; }
    var p = P { a: make(1), b: make(2) };
    p = P { a: p.b, b: p.a };
    if (p.a.x != 2 || p.b.x != 1) { return 4; }
    p.a = p.b;
    p.b.x = 8;
    if (p.a.x != 1) { return 5; }
    var arr: u8[3] = [1, 2, 3];
    var arr2 = arr;
    arr2[0] = 7;
    arr = arr2;
    arr2[1] = 0;
    if (arr[0] != 7 || arr[1] != 2) { return 6; }
    var grid: u8[2][2] = [[1, 2], [arr[0], 4]];
    let row = grid[1];
    grid[1][0] = 0;
    if (row[0] != 7 || grid[0][1] != 2) { return 7; }
    var out: i32 = 0;
    captured(&mut out);
    if (out != 32) { return 8; }
    if (make(6).inner.w != 6 || make(6).d[2] != 3) { return 9; }
    return 42;
}
"""

    def test_aggregate_copy_semantics(self):
        # Arrays and structs live in memory; every by-value read must still be a snapshot.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.AGGREGATE_COPIES, 42, mode=mode)
                # A `new` payload is built before its own allocation, so nested `new` goes first.
                self.resources("""struct Leaf { data: u8[4]; tag: i32; }
struct Node { leaf: own Leaf; data: u8[4]; next: own Leaf; }
fn leaf(tag: i32): Leaf { return Leaf { data: [1, 2, 3, 4], tag: tag }; }
fn main(): i32 {
    let n = new Node { leaf: new Leaf { data: [5, 6, 7, 8], tag: 1 }, data: [9, 9, 9, 9], next: new Leaf { data: [0, 0, 0, 0], tag: 2 } };
    var copy = n.leaf.data;
    copy[0] = 0;
    let held = Node { leaf: new Leaf { data: leaf(3).data, tag: 3 }, data: copy, next: new Leaf { data: n.data, tag: 4 } };
    return n.leaf.tag + n.next.tag + held.leaf.tag + held.next.tag + n.leaf.data[0] as i32 + held.data[1] as i32 + held.next.data[0] as i32 + 7;
}
""", exit_code=37, frees=[5, 4, 2, 1, 3], drops=["Node", "Node"], mode=mode)
        for ir in self.generated_ir(self.AGGREGATE_COPIES):
            self.assert_memory_values(ir)
            self.assertIn("@llvm.memcpy.p0.p0.i64", ir)
            self.assertIn("private unnamed_addr constant [3 x i8] [i8 1, i8 2, i8 3]", ir)

    def generated_ir(self, text):
        source = self.fixture(text)
        executable = source.parent / ("program.exe" if os.name == "nt" else "program")
        result = self.invoke("build", source, "-o", executable, "--format", "json", "--emit-llvm")
        self.assertEqual(result.returncode, 0, self.envelope(result))
        records = [path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                   if json.loads(path.read_text())["output"] == str(executable)]
        self.assertTrue(records, "the lowering assertion must inspect a generated artifact")
        return [slot_ir(path.parent) for path in records]

    # Struct, enum, array, optional and result types; slices `{ ptr, i64 }` and overflow pairs
    # `{ iN, i1 }` stay first-class. `{ i32, i32` is the flat leaf literal of a nested Direct
    # result (D26: `{ i32, {i32}, {i32} }` -> `{ i32, i32, i32 }`); `{ i32, {` is the pre-D26
    # nested spelling.
    MEMORY_TYPES = (" %crux_user_", " [", " { i1, ", " { i32, {", " { i32, i32")

    # A Direct call result is unpacked at the boundary: one single-index extractvalue per scalar
    # leaf straight off the `call` (fast-builds step 6 (a); FastISel selects no aggregate store;
    # D26 keeps results flat, so never a multi-index path). No aggregate value flows anywhere else.
    BOUNDARY_EXTRACT = re.compile(r"= extractvalue .* (%v\d+), \d+$")

    def assert_memory_values(self, ir):
        calls = set()
        for line in ir.splitlines():
            # `%vN` numbering restarts in each function: a call in one must not exempt a
            # same-named value in the next.
            if line.startswith("define "):
                calls = set()
            defined = re.match(r"\s*(%v\d+) = call ", line)
            if defined:
                calls.add(defined.group(1))
            boundary = self.BOUNDARY_EXTRACT.search(line)
            if boundary and boundary.group(1) in calls:
                continue
            for operation in ("insertvalue", "extractvalue", "phi"):
                for aggregate in self.MEMORY_TYPES:
                    self.assertNotIn(f"= {operation}{aggregate}", line,
                                     "aggregate values must stay in memory")

    AGGREGATE_BRANCHES = """module main;
struct S { x: i32; d: u8[3]; }
enum Shape { dot { pos: S }, line { from: S, to: S }, none, }
enum Fault { bad { code: i32 }, }
fn make(x: i32): S { return S { x: x, d: [1, 2, 3] }; }
fn pick(on: bool): S? { if (on) { return make(7); } return null; }
fn bump(s: &mut S): i32 { s.x = s.x + 1; return s.x; }
fn check(x: i32): Result<S, Fault> { if (x < 0) { return err(Fault.bad { code: x }); } return ok(make(x)); }
fn sum(a: S, b: S): i32 { return a.x + b.x; }
fn chain(x: i32): Result<i32, Fault> { let v = sum(make(1), try check(x)); return ok(v); }
fn width(s: Shape): i32 {
    return match s { .dot { pos } => pos.x, .line { from, to } => to.x - from.x, .none => 0, };
}
fn main(): i32 {
    var shape = Shape.line { from: make(2), to: make(9) };
    let chosen = match shape { .dot { pos } => pos, .line { from, to } => to, .none => make(0), };
    shape = Shape.dot { pos: chosen };
    if (width(shape) != 9 || chosen.d[2] != 3) { return 1; }
    var s = make(3);
    let seen = match (Shape.dot { pos: s }) { .dot { pos } => bump(&mut s) + pos.x, .line { from, to } => 0, .none => 0, };
    if (seen != 7 || s.x != 4) { return 2; }
    let a = pick(true) ?? make(1);
    let b = pick(false) ?? make(5);
    if (a.x != 7 || b.x != 5 || b.d[0] != 1) { return 3; }
    var opt = pick(true);
    if let v = opt { opt = null; if (v.x != 7) { return 4; } } else { return 5; }
    if (opt != null) { return 6; }
    let good = chain(4);
    let bad = chain(-3);
    let g = match good { ok(v) => v, err(e) => -100, };
    let c = match bad { ok(v) => -100, err(e) => match e { .bad { code } => code, }, };
    if (g - c != 8) { return 9; }
    var maybe: u8[2]? = [4, 5];
    if let arr = maybe { maybe = null; if (arr[1] != 5) { return 10; } }
    return 42;
}
"""

    def test_aggregate_branch_values(self):
        # Enums, optionals and results live in memory too: match arms, `??` and `try` write
        # their result into the destination instead of merging aggregates with phi.
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.AGGREGATE_BRANCHES, 42, mode=mode)
                # Owned payloads: `??` fallbacks, `if let` over a condition with temporaries,
                # and match arms moving a field out keep their allocation and drop order.
                self.resources("""struct Item { n: i32; }
struct Holder { item: own Item; tag: i32; }
enum Slot { full { item: own Item }, empty, }
fn get(on: bool, n: i32): (own Item)? { if (on) { return new Item { n: n }; } return null; }
fn boxed(n: i32): Holder { return Holder { item: new Item { n: n }, tag: n }; }
fn fill(n: i32): Slot { if (n > 0) { return Slot.full { item: new Item { n: n } }; } return Slot.empty; }
fn main(): i32 {
    let a = get(false, 1) ?? new Item { n: 2 };
    let b = get(true, 3) ?? new Item { n: 4 };
    var total = a.n + b.n;
    if let c = get(boxed(5).tag > 0, 6) { total = total + c.n; }
    let s = match fill(7) { .full { item } => move item, .empty => new Item { n: 8 }, };
    let t = match fill(0) { .full { item } => move item, .empty => new Item { n: 9 }, };
    total = total + s.n + t.n;
    return total + 13;
}
""", exit_code=40, frees=[3, 4, 6, 5, 2, 1], drops=["Holder"], mode=mode)
        for ir in self.generated_ir(self.AGGREGATE_BRANCHES):
            self.assert_memory_values(ir)

    AGGREGATE_CALLS = """module main;
struct Pair { a: i32; b: i32; }
struct Big { x: i64; y: i64; z: i64; w: i64; v: i64; }
struct Trio { a: i64; b: i64; c: i64; }
struct Holder { n: i32; d: u8[4]; }
enum Fault { bad { code: i32 }, }
fn swap(p: Pair): Pair { return Pair { a: p.b, b: p.a }; }
fn spin(t: Trio): Trio { return Trio { a: t.c, b: t.a, c: t.b }; }
fn grow(var b: Big, n: i64): Big { b.x = b.x + n; b.z = b.z * 2; return b; }
fn total(b: Big, m: &mut Big): i64 { m.x = 1000; return b.x + m.x; }
fn bytes(var d: u8[4]): u8[4] { d[0] = d[3]; return d; }
fn fib(n: i64): Big {
    if (n < 2) { return Big { x: n, y: 0, z: 1, w: 0, v: 0 }; }
    let a = fib(n - 1);
    let b = fib(n - 2);
    return Big { x: a.x + b.x, y: a.y + 1, z: 1, w: 0, v: 0 };
}
fn check(n: i64): Result<Big, Fault> {
    if (n < 0) { return err(Fault.bad { code: n as i32 }); }
    return ok(Big { x: n, y: n, z: n, w: 0, v: 0 });
}
fn twice(n: i64): Result<Big, Fault> {
    let c = try check(n - 1);
    return ok(grow(try check(n), c.x));
}
fn half(n: i32): Result<i32, i32> { if (n % 2 != 0) { return err(n); } return ok(n / 2); }
fn halves(n: i32): Result<i32, i32> { return ok(try half(n) + try half(n / 2)); }
fn opt(on: bool): Big? { if (on) { return Big { x: 5, y: 6, z: 7, w: 0, v: 0 }; } return null; }
fn small(on: bool): Pair? { if (on) { return Pair { a: 3, b: 4 }; } return null; }
fn pick(o: Holder?, i: usize): u8 { if let h = o { return h.d[i]; } return 0; }
fn record(out: &mut i64, b: Big) { *out = b.x * 10 + b.z; }
fn deferred(out: &mut i64) { var b = Big { x: 1, y: 2, z: 3, w: 0, v: 0 }; defer record(out, b); b.x = 9; }
fn ignored(out: &mut i64) { defer grow(Big { x: 1, y: 1, z: 1, w: 0, v: 0 }, 1); *out = 5; }
fn step(var b: Big): Big { b.x = b.x + 1; b.v = b.x * 2; return b; }
fn idv(b: Big): Big { return b; }
fn main(): i32 {
    let p = swap(Pair { a: 1, b: 2 });
    if (p.a != 2 || p.b != 1) { return 1; }
    let t = spin(Trio { a: 1, b: 2, c: 3 });
    if (t.a != 3 || t.c != 2) { return 12; }
    let b0 = Big { x: 1, y: 2, z: 3, w: 0, v: 0 };
    let b1 = grow(b0, 10);
    if (b0.x != 1 || b0.z != 3 || b1.x != 11 || b1.z != 6) { return 2; }
    var m = Big { x: 4, y: 0, z: 0, w: 0, v: 0 };
    if (total(m, &mut m) != 1004 || m.x != 1000) { return 3; }
    let d = bytes([1, 2, 3, 4]);
    if (d[0] != 4 || d[3] != 4) { return 4; }
    if (fib(10).x != 55) { return 5; }
    let good = match twice(5) { ok(v) => v.x, err(e) => -1, };
    let bad = match twice(0) { ok(v) => v.y, err(e) => match e { .bad { code } => code as i64, }, };
    if (good != 9 || bad != -1) { return 6; }
    let h = match halves(8) { ok(v) => v, err(e) => -1, };
    let hb = match halves(6) { ok(v) => v, err(e) => e, };
    if (h != 6 || hb != 3) { return 7; }
    let o = opt(true) ?? Big { x: 0, y: 0, z: 0, w: 0, v: 0 };
    let s = small(false) ?? Pair { a: 8, b: 9 };
    if (o.z != 7 || s.b != 9) { return 8; }
    if (pick(Holder { n: 1, d: [5, 6, 7, 8] }, 2) != 7) { return 9; }
    var out: i64 = 0;
    deferred(&mut out);
    if (out != 13) { return 10; }
    ignored(&mut out);
    if (out != 5) { return 11; }
    var w = Big { x: 1, y: 2, z: 3, w: 4, v: 5 };
    w = step(w);
    w = idv(w);
    if (w.x != 2 || w.v != 4 || w.y != 2 || w.w != 4) { return 13; }
    return 42;
}
"""

    # Direct values (at most 32 bytes) with more than 3 scalar leaves: passed one scalar per leaf,
    # returned through sret (fast-builds step 6 (d)).
    AGGREGATE_LEAVES = """module main;
struct Pair { a: i32; b: i32; }
struct Quad { a: i64; b: i64; c: i64; d: i64; }
struct Four { a: i32; b: i32; c: i32; d: i32; }
struct Nest { p: Pair; q: Pair; }
fn quad(q: Quad): Quad { return Quad { a: q.d, b: q.a, c: q.b, d: q.c }; }
fn four(f: Four): Four { return Four { a: f.d, b: f.a, c: f.b, d: f.c }; }
fn nest(n: Nest): Nest { return Nest { p: n.q, q: n.p }; }
fn res(p: Pair, bad: bool): Result<Pair, i32> {
    if (bad) { return err(p.a); }
    return ok(Pair { a: p.b, b: p.a });
}
fn relay(r: Result<Pair, i32>): Result<Pair, i32> {
    let p = try r;
    return ok(Pair { a: p.a + 1, b: p.b });
}
fn main(): i32 {
    let q = quad(Quad { a: 1, b: 2, c: 3, d: 4 });
    if (q.a != 4 || q.b != 1 || q.c != 2 || q.d != 3) { return 1; }
    let f = four(Four { a: 1, b: 2, c: 3, d: 4 });
    if (f.a != 4 || f.b != 1 || f.c != 2 || f.d != 3) { return 2; }
    let n = nest(Nest { p: Pair { a: 1, b: 2 }, q: Pair { a: 3, b: 4 } });
    if (n.p.a != 3 || n.p.b != 4 || n.q.a != 1 || n.q.b != 2) { return 3; }
    let good = match relay(res(Pair { a: 5, b: 6 }, false)) { ok(v) => v.a * 10 + v.b, err(e) => -1, };
    let bad = match relay(res(Pair { a: 7, b: 8 }, true)) { ok(v) => -1, err(e) => e, };
    if (good != 75 || bad != 7) { return 4; }
    return 42;
}
"""

    # Values up to the 1 MiB storage limit build and run in every shape that moves them, and stay
    # in memory: the IR does not grow with the value.
    def test_large_aggregate_values(self):
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        for size in (64 << 10, 1 << 20):
            for shape in benchmark_compile.SHAPES:
                text, expected, _ = benchmark_compile.program(shape, size)
                for mode in ("debug", "release"):
                    with self.subTest(size=size, shape=shape, mode=mode):
                        self.native(text, expected, mode=mode)
        text, _, _ = benchmark_compile.program("binding", 1 << 20)
        for ir in self.generated_ir(text):
            self.assertLess(len(ir), 64 << 10, "a 1 MiB value must not be spelled out in IR")
        accepted = [
            "fn f(a: u8[4097]) {}",
            "fn f(a: u8[1048576]) {}",
            "struct H { a: u8[4000]; b: u8[100]; } struct G { h: H; c: u8[131073]; }",
            "fn f() { let a: u32[2048]? = null; let o: (Result<u8[2048], u8[2049]>)? = null; }",
        ]
        for declarations in accepted:
            with self.subTest(declarations=declarations):
                source = self.fixture("module main; " + declarations + " fn main() {}")
                result = self.invoke("check", source, "--format", "json")
                self.assertEqual(result.returncode, 0, self.envelope(result))

    def test_benchmark_frame_probe(self):
        # benchmark_compile.py's frame reader (.seh_stackalloc on Windows, -fstack-size-section +
        # llvm-readobj elsewhere) must report a frame, not record an error and keep going.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        text, _, value_bytes = benchmark_compile.program("binding", 64 << 10)
        ir = self.generated_ir(text)[0]
        triple = re.search(r'target triple = "([^"]+)"', ir).group(1)
        folder = RUN / "frame_probe"
        folder.mkdir(exist_ok=True)
        (folder / "module.ll").write_text(ir)
        for level in ("-O0", "-O2"):
            with self.subTest(level=level):
                frames = benchmark_compile.frames(clang, folder / "module.ll", level, triple, folder,
                                                  dict(os.environ), 120)
                self.assertNotIn("error", frames, frames)
                self.assertGreaterEqual(frames["max_bytes"], value_bytes, frames)

    def test_aggregate_ir_gate(self):
        # Memory values cross calls Direct (at most 32 bytes, no array: first-class SSA at the
        # boundary only) or Indirect (a fresh `ptr noalias` copy, readonly and not captured when
        # the callee cannot write it; results through sret).
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.AGGREGATE_CALLS, 42, mode=mode)
                # The callee owns an Indirect argument and drops it; deferred calls hand over
                # their captured slots and drop an owned result at once.
                self.resources("""struct Item { n: i32; }
struct Pack { item: own Item; extra: i64; more: i64; most: i64; last: i64; }
fn make(n: i32): Pack {
    return Pack { item: new Item { n: n }, extra: 0, more: 0, most: 0, last: 0 };
}
fn take(p: Pack): i32 { return p.item.n; }
fn both(a: Pack, b: Pack): i32 { return a.item.n * 10 + b.item.n; }
fn later(out: &mut i32) { defer make(6); *out = take(make(7)); }
fn main(): i32 {
    let a = make(1);
    let b = make(2);
    let x = take(move a);
    let y = take(make(3));
    let z = both(make(4), make(5));
    var w = 0;
    later(&mut w);
    return x + y + z + w - 14 + b.item.n * 0;
}
""", frees=[1, 3, 5, 4, 6, 7, 2], drops=["Pack"] * 7, mode=mode)
                # Bounds checks still guard an array reached through an Indirect parameter.
                self.native("""module main;
struct Holder { n: i32; d: u8[4]; }
fn pick(o: Holder?, i: usize): u8 { if let h = o { return h.d[i]; } return 0; }
fn main(): i32 { var i: usize = 4; return pick(Holder { n: 1, d: [5, 6, 7, 8] }, i) as i32; }
""", panic="P0006", mode=mode)
        for ir in self.generated_ir(self.AGGREGATE_CALLS):
            self.assert_memory_values(ir)
            self.assert_call_boundaries(ir)
            for signature in (
                    # Direct parameters pass one scalar per leaf (fast-builds step 6 (b)).
                    r"%crux_user_main\.Pair @crux_fn_main\$swap\(i32 %arg0\.0, i32 %arg0\.1\)",
                    r"%crux_user_main\.Trio @crux_fn_main\$spin\(i64 %arg0\.0, i64 %arg0\.1, "
                    r"i64 %arg0\.2\)",
                    r"void @crux_fn_main\$grow\(ptr noalias sret\(%crux_user_main\.Big\) %ret, "
                    r"ptr noalias %s\d+, i64 %arg1\)",
                    r"i64 @crux_fn_main\$total\(ptr noalias readonly captures\(none\) %s\d+, "
                    r"ptr %arg1\)",
                    r"void @crux_fn_main\$check\(ptr noalias sret\([^)]*\) %ret, i64 %arg0\)",
                    r"void @crux_fn_main\$bytes\(ptr noalias sret\(\[4 x i8\]\) %ret, "
                    r"ptr noalias %s\d+\)",
                    r"\{ i32, i32, i32 \} @crux_fn_main\$half\(i32 %arg0\)",
                    r"i8 @crux_fn_main\$pick\(ptr noalias readonly captures\(none\) %s\d+, "
                    r"i64 %arg1\)",
                    r"void @crux_fn_main\$idv\(ptr noalias sret\(%crux_user_main\.Big\) %ret, "
                    r"ptr noalias readonly captures\(none\) %s\d+\)"):
                self.assertRegex(ir, "define internal " + signature + " ")
        # More than 3 leaves (fast-builds step 6 (d)): Direct parameters stay scalar leaves, the
        # result goes through sret; owned results of deferred calls (sret and Direct) drop at once.
        owned = """struct Item { n: i32; }
struct Held { item: own Item; a: i32; b: i32; c: i32; }
struct Duo { item: own Item; a: i32; }
fn held(n: i32): Held { return Held { item: new Item { n: n }, a: 1, b: 2, c: 3 }; }
fn duo(n: i32): Duo { return Duo { item: new Item { n: n }, a: 4 }; }
fn later(out: &mut i32) { defer held(3); defer duo(4);
    let x = held(1); let y = duo(2); *out = x.item.n + y.a * 0; }
fn main(): i32 { var w = 0; later(&mut w); let h = held(5); return w + h.c + h.item.n + 33; }
"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode, program="leaves"):
                self.native(self.AGGREGATE_LEAVES, 42, mode=mode)
                self.resources(owned, frees=[2, 1, 3, 4, 5],
                               drops=["Duo", "Held", "Duo", "Held", "Held"], mode=mode)
        for ir in self.generated_ir("module resources; " + owned):
            self.assertRegex(ir, r"define internal void @crux_fn_resources\$held\(ptr noalias "
                                 r"sret\(%crux_user_resources\.Held\) %ret, i32 %arg0\) ")
            self.assertRegex(ir, r"define internal %crux_user_resources\.Duo "
                                 r"@crux_fn_resources\$duo\(i32 %arg0\) ")
        # The boundary exemption is per function: `%v1` is a call in @a but a load in @b.
        unpacked = "  %v2 = extractvalue %crux_user_main.Pair %v1, 0\n"
        self.assert_memory_values("define void @a() {\n  %v1 = call %crux_user_main.Pair @p()\n"
                                  + unpacked + "}\n")
        with self.assertRaises(AssertionError):
            self.assert_memory_values(
                "define void @a() {\n  %v1 = call %crux_user_main.Pair @p()\n}\n"
                "define void @b() {\n  %v1 = load %crux_user_main.Pair, ptr %s\n" + unpacked + "}\n")
        # D26: a nested Direct result is the flat literal; only a single-index extract straight off
        # the call is exempt (pre-D26 `{ i32, {i32}, {i32} }` unpacked with `1, 0`).
        flat = "{ i32, i32, i32 }"
        self.assert_memory_values(f"define void @a() {{\n  %v1 = call {flat} @h(i32 1)\n"
                                  f"  %v2 = extractvalue {flat} %v1, 2\n}}\n")
        for stray in (f"  %v2 = insertvalue {flat} %v1, i32 3, 2\n",
                      f"  %v2 = phi {flat} [ %v1, %x ]\n",
                      f"  %v2 = extractvalue {flat} %v1, 1, 0\n",
                      "  %v2 = extractvalue { i32, {i32}, {i32} } %v1, 1, 0\n"):
            with self.assertRaises(AssertionError, msg=stray):
                self.assert_memory_values(
                    f"define void @a() {{\n  %v1 = call {flat} @h(i32 1)\n" + stray + "}\n")
        quad = r"%crux_user_main\.Quad"
        four = r"%crux_user_main\.Four"
        nest = r"%crux_user_main\.Nest"
        result = r"\{ i32, \{%crux_user_main\.Pair\}, \{i32\} \}"
        for ir in self.generated_ir(self.AGGREGATE_LEAVES):
            self.assert_memory_values(ir)
            self.assert_call_boundaries(ir)
            for signature in (
                    rf"void @crux_fn_main\$quad\(ptr noalias sret\({quad}\) %ret, i64 %arg0\.0, "
                    r"i64 %arg0\.1, i64 %arg0\.2, i64 %arg0\.3\)",
                    rf"void @crux_fn_main\$four\(ptr noalias sret\({four}\) %ret, i32 %arg0\.0, "
                    r"i32 %arg0\.1, i32 %arg0\.2, i32 %arg0\.3\)",
                    rf"void @crux_fn_main\$nest\(ptr noalias sret\({nest}\) %ret, i32 %arg0\.0, "
                    r"i32 %arg0\.1, i32 %arg0\.2, i32 %arg0\.3\)",
                    rf"void @crux_fn_main\$res\(ptr noalias sret\({result}\) %ret, i32 %arg0\.0, "
                    r"i32 %arg0\.1, i8 zeroext %arg1\)",
                    rf"void @crux_fn_main\$relay\(ptr noalias sret\({result}\) %ret, "
                    r"i32 %arg0\.0, i32 %arg0\.1, i32 %arg0\.2, i32 %arg0\.3\)"):
                self.assertRegex(ir, "define internal " + signature + " ")
        # An argument copy is dead once its call returns: four calls in one expression share
        # one copy slot, so -O0 frames stay bounded by the live values.
        repeated = """module main;
struct Wide { a: i64; b: i64; c: i64; d: i64; e: i64; }
noinline fn take(w: Wide): i64 { return w.a + w.e; }
fn main(): i32 { let w = Wide { a: 1, b: 2, c: 3, d: 4, e: 5 };
    return (take(w) + take(w) + take(w) + take(w)) as i32; }
"""
        self.native(repeated, 24)
        for ir in self.generated_ir(repeated):
            body = function_body(ir, "crux_fn_main$main")
            self.assertEqual(len(re.findall(r"= alloca %crux_user_main\.Wide\b", body)), 2, body)

    # Bool parameters (scalar, Direct leaves, optional payloads, deferred calls, > 3-leaf values)
    # and bool results round-trip through calls in both modes.
    BOOL_CALLS = """module main;
struct Flag { on: bool; n: i64; }
struct Wide { a: bool; b: i32; c: bool; d: i32; }
fn pick(b: bool, x: i64): bool { if (b) { return x > 0; } return x < 0; }
fn flip(f: Flag): Flag { return Flag { on: !f.on, n: f.n + 1 }; }
fn wide(w: Wide): Wide { return Wide { a: w.c, b: w.d, c: w.a, d: w.b }; }
fn some(b: bool, present: bool): bool? { if (present) { return b; } return null; }
fn take(o: bool?): i32 { if let v = o { if (v) { return 1; } return 2; } return 3; }
fn both(a: bool, b: bool, c: bool, d: bool, e: bool, f: bool): i32 {
    var r = 0;
    if (a) { r += 1; } if (b) { r += 2; } if (c) { r += 4; }
    if (d) { r += 8; } if (e) { r += 16; } if (f) { r += 32; }
    return r;
}
fn note(out: &mut i32, b: bool) { if (b) { *out += 100; } else { *out += 1000; } }
fn later(out: &mut i32, b: bool) { defer note(out, !b); }
fn mark(out: &mut i32, f: Flag) { if (f.on && f.n == 7) { *out += 10007; } else { *out += 20000; } }
fn later_flag(out: &mut i32, f: Flag) { defer mark(out, f); }
enum Bad { bad, }
fn check(x: i64): Result<bool, Bad> { if (x < 0) { return err(Bad.bad); } return ok(x > 10); }
fn score(v: bool): i32 { if (v) { return 1; } return 2; }
fn rank(r: Result<bool, Bad>): i32 { return match r { ok(v) => score(v), err(_) => 3, }; }
enum Sig { off, on{flag: bool, n: i32}, }
fn signal(b: bool): Sig { if (b) { return .on{flag: b, n: 4}; } return .off; }
fn read(s: Sig): i32 { return match s { .on{flag, n} => score(flag) + n, .off => 9, }; }
fn main(): i32 {
    if (!pick(true, 3) || pick(true, -3) || !pick(false, -3) || pick(false, 3)) { return 1; }
    let x: i64 = 5;
    if (!pick(x > 4, x) || pick(x > 9, x)) { return 2; }
    let f = flip(Flag { on: true, n: 1 });
    if (f.on || f.n != 2) { return 3; }
    let g = flip(f);
    if (!g.on || g.n != 3) { return 4; }
    let w = wide(Wide { a: true, b: 7, c: false, d: 9 });
    if (w.a || w.b != 9 || !w.c || w.d != 7) { return 5; }
    if (take(some(true, true)) != 1 || take(some(false, true)) != 2) { return 6; }
    if (take(some(true, false)) != 3) { return 7; }
    if (both(true, false, true, false, true, false) != 21) { return 8; }
    if (both(false, true, false, true, false, true) != 42) { return 9; }
    var n = 0;
    later(&mut n, true);
    if (n != 1000) { return 10; }
    later_flag(&mut n, Flag { on: true, n: 7 });
    later_flag(&mut n, Flag { on: false, n: 7 });
    if (n != 31007) { return 11; }
    if (rank(check(20)) != 1 || rank(check(5)) != 2 || rank(check(-1)) != 3) { return 12; }
    if (read(signal(true)) != 5 || read(signal(false)) != 9) { return 13; }
    return 42;
}
"""

    def test_bool_call_abi(self):
        # A bool crosses a call as `i8 zeroext` and returns as `zeroext i1`: C `bool`'s register
        # contract, and selectable by FastISel, which misses any `i1` call argument and a plain
        # `ret i1` (fast-builds step 6b).
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.BOOL_CALLS, 42, mode=mode)
        ir = self.generated_ir(self.BOOL_CALLS)[0]
        for line in ir.splitlines():
            match = re.search(r"(?:define internal|call) (.*?)@(crux_fn_\S+)\((.*)\)", line)
            if match:
                self.assertNotRegex(match.group(3), r"(^|, )i1 ", line)
                self.assertNotRegex(match.group(1), r"^i1 $", line)
        for signature in (
                r"zeroext i1 @crux_fn_main\$pick\(i8 zeroext %arg0, i64 %arg1\)",
                r"%crux_user_main\.Flag @crux_fn_main\$flip\(i8 zeroext %arg0\.0, i64 %arg0\.1\)",
                r"void @crux_fn_main\$wide\(ptr noalias sret\(%crux_user_main\.Wide\) %ret, "
                r"i8 zeroext %arg0\.0, i32 %arg0\.1, i8 zeroext %arg0\.2, i32 %arg0\.3\)",
                r"i32 @crux_fn_main\$take\(i8 zeroext %arg0\.0, i8 zeroext %arg0\.1\)",
                r"void @crux_fn_main\$mark\(ptr %arg0, i8 zeroext %arg1\.0, i64 %arg1\.1\)",
                r"i32 @crux_fn_main\$rank\(i32 %arg0\.0, i8 zeroext %arg0\.1, i32 %arg0\.2\)",
                r"i32 @crux_fn_main\$read\(i32 %arg0\.0, i8 zeroext %arg0\.1, i32 %arg0\.2\)"):
            self.assertRegex(ir, "define internal " + signature + " ")
        # Constant bool arguments fold to `i8 0` / `i8 1`; no `zext` of a constant.
        self.assertRegex(ir, r"call zeroext i1 @crux_fn_main\$pick\(i8 zeroext 1, i64 3\)")
        self.assertNotRegex(ir, r"zext i1 (true|false|0|1) to")

    def test_bool_call_isel(self):
        # FastISel lowers every call; no bool `ret` falls back to the DAG selector. Split from
        # test_bool_call_abi so a build without CRUX_CLANG skips only this check.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        if not clang:
            self.skipTest("compiler build has no CMakeCache.txt naming CRUX_CLANG")
        ir = self.generated_ir(self.BOOL_CALLS)[0]
        folder = RUN / "bool_isel"
        folder.mkdir(exist_ok=True)
        (folder / "module.ll").write_text(ir)
        remarks = subprocess.run([clang, "-O0", "-c", str(folder / "module.ll"), "-o",
                                  str(folder / "module.o"), "-Rpass-missed=isel"],
                                 capture_output=True, text=True, timeout=120)
        self.assertEqual(remarks.returncode, 0, remarks.stderr)
        self.assertNotIn("FastISel missed call", remarks.stderr)
        self.assertNotRegex(remarks.stderr, r"missed terminator: +ret i1 ")

    BOOL_C_CRUX = """module main;
noinline fn c_probe(b: bool): bool { return b; }
noinline fn take(b: bool): i32 { if (b) { return 1; } return 0; }
noinline fn give(n: i32): bool { return n != 0; }
noinline fn run(): i32 {
    if (!c_probe(true)) { return 1; }
    if (c_probe(false)) { return 2; }
    return 0;
}
fn main(): i32 { return run(); }
"""

    BOOL_C_HARNESS = r"""// No headers: linked through cruxc's own captured link line (libcmt / libc).
int printf(const char*, ...);
void abort(void);
void crux_panic(void* a, void* b, int c, int d) { (void)a; (void)b; (void)c; (void)d; abort(); }
void* crux_allocate(long long n, void* a, void* b, int c, int d) {
    (void)n; (void)a; (void)b; (void)c; (void)d; abort(); return 0; }
void crux_deallocate(void* a, void* b) { (void)a; (void)b; abort(); }
void crux_note_drop(void* a) { (void)a; }
int take(_Bool b) __asm__("crux_fn_main$take");
_Bool give(int n) __asm__("crux_fn_main$give");
int take_raw(unsigned b) __asm__("crux_fn_main$take");
int run_crux(void) __asm__("crux_fn_main$run");
static unsigned seen[2], calls, dirty;
unsigned c_probe(unsigned b) __asm__("crux_fn_main$c_probe");
unsigned c_probe(unsigned b) {
    seen[calls++ & 1] = b;
    // MSVC returns a bool in AL only; the rest of EAX is whatever the callee left there.
    return dirty ? ((b & 0xffu) | 0xabcd00u) : b;
}
int main(void) {
    printf("c-crux take %d %d\n", take(1), take(0));
    printf("c-crux give %d %d\n", (int)give(5), (int)give(0));
    int ran = run_crux();
    printf("crux-c run %d seen 0x%x 0x%x\n", ran, seen[0], seen[1]);
    // MSVC passes a bool in CL with the upper bits unspecified: 0x100 is false, 0x..01 true.
    printf("dirty c-crux take %d %d\n", take_raw(0x100u), take_raw(0xabcdef01u));
    dirty = 1;
    printf("dirty crux-c run %d\n", run_crux());
    return 0;
}
"""

    def test_bool_c_round_trip(self):
        # R6a (D-C2): bool across a C boundary both ways (`i8 zeroext` args, `zeroext i1`
        # results, step 6b), before `extern C` / `export C` exist (C_ABI_execution unsupported):
        # Crux IR with `take` / `give` / `run` made external and `c_probe` turned into a
        # declaration, a C harness defines `c_probe` and calls in, linked by cruxc's captured
        # link line. Dirty upper bits (MSVC's contract) are asserted on Windows only; on SysV
        # the caller extends to 32 bits, so a dirty caller is outside the ABI there.
        sys.path.insert(0, str(ROOT / "scripts"))
        import benchmark_compile
        clang = benchmark_compile.cache_values(COMPILER.parent).get("CRUX_CLANG")
        config = COMPILER.parent / "generated" / "config.hpp"
        if not clang or not config.is_file():
            self.skipTest("compiler build has no CRUX_CLANG / generated/config.hpp")
        ir = self.generated_ir(self.BOOL_C_CRUX)[0]
        # Rewrites key on function names only; linkage / attribute / parameter-name spelling
        # may change. The ABI shape itself is asserted with a message naming what is expected.
        for name in ("take", "give", "run"):
            ir, made = re.subn(r"^define internal ([^@\n]*@crux_fn_main\$" + name + r"\()",
                               r"define \1", ir, flags=re.M)
            self.assertEqual(made, 1, f"expected one `define internal ... @crux_fn_main${name}(`"
                             f" in the generated IR:\n{ir}")
        probe = re.compile(r"^define internal ([^@\n]*)@crux_fn_main\$c_probe\(([^)\n]*)\)"
                           r"[^\n]*\{\n.*?\n\}\n", re.M | re.S)
        found = probe.findall(ir)
        self.assertEqual(len(found), 1, f"expected one `define internal ... @crux_fn_main$c_probe"
                         f"(...)` body in the generated IR:\n{ir}")
        result, params = found[0]
        types = re.sub(r"\s+%[-\w.$]+", "", params).strip()
        self.assertRegex(result, r"\bzeroext\b.*\bi1\b|\bi1\b.*\bzeroext\b",
                         f"c_probe result: expected `zeroext i1`, saw `{result.strip()}`")
        self.assertRegex(types, r"^(?=.*\bi8\b)(?=.*\bzeroext\b)[^,]*$",
                         f"c_probe parameter: expected one `i8 zeroext`, saw `{params}`")
        ir = probe.sub(lambda m: f"declare {result}@crux_fn_main$c_probe({types})\n", ir)
        mains = re.findall(r"^define ([^@\n]*)@main\(\)", ir, flags=re.M)
        self.assertEqual(len(mains), 1, f"expected one `define ... @main()` in the IR:\n{ir}")
        ir = re.sub(r"^define ([^@\n]*)@main\(\)", r"define \1@crux_shim_main()", ir, flags=re.M)
        text = config.read_text()
        linker = re.search(r'#define CRUX_LINKER_PATH R"\((.*)\)"', text).group(1)
        captured = re.findall(r'R"crux\((.*?)\)crux"',
                              re.search(r"#define CRUX_LINK_ARGUMENTS (.*)", text).group(1))
        placeholder_in = re.search(r'#define CRUX_LINK_INPUT_PLACEHOLDER "(.*)"', text).group(1)
        placeholder_out = re.search(r'#define CRUX_LINK_OUTPUT_PLACEHOLDER "(.*)"', text).group(1)
        folder = RUN / "bool_c"
        folder.mkdir(exist_ok=True)
        (folder / "crux.ll").write_text(ir)
        (folder / "harness.c").write_text(self.BOOL_C_HARNESS)
        windows = os.name == "nt"
        for level in ("-O0", "-O2"):
            with self.subTest(level=level):
                objects = [str(folder / f"{stem}{level}.o") for stem in ("crux", "harness")]
                program = folder / (f"program{level}" + (".exe" if windows else ""))
                for source, obj in zip(("crux.ll", "harness.c"), objects):
                    built = subprocess.run([clang, level, "-Wno-override-module", "-c",
                                            str(folder / source), "-o", obj],
                                           capture_output=True, text=True, timeout=120)
                    self.assertEqual(built.returncode, 0, built.stderr)
                line = [linker]
                for argument in captured:
                    if argument == placeholder_in:
                        line += objects
                    elif placeholder_out and argument.endswith(placeholder_out):
                        line.append(argument[:-len(placeholder_out)] + str(program))
                    else:
                        line.append(argument)
                linked = subprocess.run(line, capture_output=True, text=True, timeout=120)
                self.assertEqual(linked.returncode, 0, linked.stdout + linked.stderr)
                ran = subprocess.run([str(program)], capture_output=True, text=True, timeout=60)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                out = ran.stdout.splitlines()
                self.assertEqual(out[:3], ["c-crux take 1 0", "c-crux give 1 0",
                                           "crux-c run 0 seen 0x1 0x0"], ran.stdout)
                if windows:
                    self.assertEqual(out[3:], ["dirty c-crux take 0 1", "dirty crux-c run 0"],
                                     ran.stdout)

    # A scratch copy (a discarded or viewed rvalue, a deferred call's result) is dead once its
    # statement ends or its scalar is read, so frames grow with the values live at once, not with
    # call sites: 14 sites of a ~600 KB value once took 14 slots and overflowed the stack.
    def test_aggregate_scratch_reuse(self):
        zeros = lambda count: "[" + ", ".join(["0"] * count) + "]"
        sites = range(14)
        text = "\n".join([
            "module main;",
            "struct Big { tag: u64; d0: u64[65535]; d1: u64[9465]; }",
            "noinline fn make(t: u64): Big { return Big { tag: t, d0: " + zeros(65535) +
            ", d1: " + zeros(9465) + " }; }",
            "noinline fn viewed(): u64 { return " +
            " + ".join(f"make({i}).tag" for i in sites) + "; }",
            "noinline fn discarded(): u64 { " + "make(1); " * len(sites) + "return 7; }",
            "noinline fn deferred(x: i32): i32 { defer make(1); " +
            " ".join(f"if (x == {i}) {{ return {i}; }}" for i in sites) + " return 14; }",
            # Match scrutinees and arm / `if let` bindings live only within their statement.
            "enum Holder { empty, full { v: Big }, }",
            "noinline fn boxed(t: u64): Holder { return Holder.full { v: make(t) }; }",
            "noinline fn maybe(t: u64): Big? { return make(t); }",
            "noinline fn matched(): u64 { var s: u64 = 0; " +
            "s += match boxed(1) { .empty => 0, .full { v } => v.tag, }; " * len(sites) +
            "return s; }",
            "noinline fn bound(): u64 { var s: u64 = 0; " +
            "if let v = maybe(1) { s += v.tag; } " * len(sites) + "return s; }",
            # Checker temporaries (rvalue receivers, array bases) die with their statement too;
            # an owner dereference's temporary holds only the pointer.
            "fn Big.tag_of(self: &Big): u64 { return self.tag; }",
            "noinline fn received(): u64 { var s: u64 = 0; " + "s += make(1).tag_of(); " * len(sites) +
            "return s; }",
            "noinline fn table(t: u64): u64[37500][2] { var a: u64[37500][2] = [" + zeros(37500) +
            ", " + zeros(37500) + "]; a[1][3] = t; return a; }",
            "noinline fn indexed(): u64 { var s: u64 = 0; " + "s += table(1)[1][3]; " * len(sites) +
            "return s; }",
            "noinline fn owned(t: u64): own Big { return new Big { tag: t, d0: " + zeros(65535) +
            ", d1: " + zeros(9465) + " }; }",
            "noinline fn dereferenced(): u64 { var s: u64 = 0; " +
            "s += (*owned(1)).tag; " * len(sites) + "return s; }",
            # Owned temporaries are dropped or consumed within their statement; a defer's owned
            # result keeps one slot that every exit reuses.
            "struct Item { value: u64; }",
            "struct Res { tag: u64; item: own Item; d: u64[37499][2]; }",
            "noinline fn res(t: u64): Res { return Res { tag: t, item: new Item { value: t }, d: [" +
            zeros(37499) + ", " + zeros(37499) + "] }; }",
            "noinline fn held(): u64 { var s: u64 = 0; " + "s += res(1).tag; " * len(sites) +
            "return s; }",
            "noinline fn dropped(x: i32): i32 { defer res(1); " +
            " ".join(f"if (x == {i}) {{ return {i}; }}" for i in sites) + " return 14; }",
            "fn main(): i32 { return ((viewed() % 100) + discarded() + matched() + bound() + "
            "received() + indexed() + dereferenced() + held()) as i32 + deferred(20) + "
            "dropped(20); }",
            ""])
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, 91 + 7 + 14 * 8, mode=mode)
        functions = ("viewed", "discarded", "deferred", "matched", "bound", "received", "indexed",
                     "held", "dropped")
        for ir in self.generated_ir(text):
            for function in functions:
                with self.subTest(function=function):
                    body = function_body(ir, f"crux_fn_main${function}")
                    slots = re.findall(r"(%[\w.$]+) = alloca %crux_user_main\.Big\b", body)
                    expected = 0 if function in ("indexed", "held", "dropped") else 1
                    self.assertEqual(len(slots), expected, slots)
                    # At most one slot per large type: no site takes a slot of its own.
                    large = [t for t in re.findall(r"= alloca (.+)$", body, re.M)
                             if any(name in t for name in ("Big", "Holder", "Res", "37500"))]
                    self.assertEqual(len(large), len(set(large)), large)
            body = function_body(ir, "crux_fn_main$dereferenced")
            self.assertNotRegex(body, r"alloca %crux_user_main\.Big\b")
            self.assertRegex(ir, r"%defer0\.result = alloca %crux_user_main\.Big\b")

    # Statement slots are reused only once their statement ends: two references into two receiver
    # temporaries stay distinct within one call (freeing them at scalar end would alias them), and
    # owned scrutinees, bindings and temporaries keep their values and drops across continue,
    # break, return, try and defer edges.
    def test_statement_slot_lifetimes(self):
        zeros = "[" + ", ".join(["0"] * 64) + "]"
        references = """module main;
struct P { a: u64; d: u64[64]; }
noinline fn mk(t: u64): P { var p = P { a: t, d: ZEROS }; p.d[63] = t * 10; return p; }
fn P.first(self: &P): &u64 from self { return &self.d[63]; }
noinline fn pick(x: &u64, y: &u64): u64 { return *x * 100 + *y; }
fn main(): i32 {
    let s = *mk(3).first() + *mk(4).first();
    let t = pick(mk(1).first(), mk(2).first());
    return ((s + t) % 251) as i32;
}
""".replace("ZEROS", zeros)
        pad = "[" + ", ".join(["t"] * 40) + "]"
        flow = """struct Item { value: u64; }
struct Pay { tag: u64; item: own Item; pad: u64[40]; }
enum Holder { empty, full { v: Pay }, pair { a: Pay, b: Pay }, }
noinline fn pay(t: u64): Pay { return Pay { tag: t, item: new Item { value: t * 3 }, pad: PAD }; }
noinline fn boxed(t: u64): Holder {
    if (t % 3 == 0) { return Holder.empty; }
    if (t % 3 == 1) { return Holder.full { v: pay(t) }; }
    return Holder.pair { a: pay(t), b: pay(t + 100) };
}
noinline fn maybe(t: u64): Pay? { if (t % 2 == 0) { return null; } return pay(t); }
noinline fn fallible(t: u64): Result<Pay, u64> { if (t == 7) { return err(t); } return ok(pay(t)); }
fn Pay.sum(self: &Pay): u64 { return self.tag + self.item.value + self.pad[39]; }
noinline fn walk(limit: u64): Result<u64, u64> {
    var s: u64 = 0;
    defer pay(99);
    for (var i: u64 = 0; i < limit; i += 1) {
        s += match boxed(i) { .empty => 1, .full { v } => v.sum(), _ => 5, };
        match boxed(i + 1) {
            .empty => { continue; }
            .full { v } => { if (v.tag > 20) { break; } s += v.item.value; }
            .pair { a, b } => { if (a.tag == 11) { return ok(s + b.tag); } s += a.sum(); }
        }
        if let p = maybe(i) { s += p.sum(); if (p.tag == 9) { continue; } }
        let q = try fallible(i);
        s += q.tag + pay(i).sum() + match boxed(i) { .pair { a, b } => a.tag + b.tag, _ => 0, };
    }
    return ok(s);
}
fn main(): i32 {
    var total: u64 = 0;
    for (var n: u64 = 0; n < 14; n += 1) {
        let r = walk(n);
        match r { ok(v) => { total += v; } err(e) => { total += e * 1000; } }
    }
    return (total % 200) as i32;
}
""".replace("PAD", pad)
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(references, 86, mode=mode)
                # Every allocation is freed exactly once on every path.
                self.resources(flow, 68, mode=mode)

    # An all-zero literal is a memset, not a global as large as the value: float +0.0 is all-zero
    # bits too, but -0.0 is not and must keep its sign.
    def test_float_zero_literals(self):
        text = """module main;
noinline fn zeros(): f64[4] { return [0.0, 0.0, 0.0, 0.0]; }
noinline fn grid(): f32[3][2] { return [[0.0, 0.0, 0.0], [0.0, 0.0, 0.0]]; }
noinline fn signed(): f64[2] { return [0.0, -0.0]; }
fn main(): i32 {
    let a = zeros();
    let g = grid();
    let s = signed();
    if (a[3] != 0.0 || g[1][2] != 0.0) { return 1; }
    if (1.0 / s[0] < 0.0) { return 2; }
    if (1.0 / s[1] > 0.0) { return 3; }
    return 42;
}
"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(text, 42, mode=mode)
        for ir in self.generated_ir(text):
            for function in ("zeros", "grid"):
                with self.subTest(function=function):
                    body = function_body(ir, f"crux_fn_main${function}")
                    self.assertIn("@llvm.memset.p0.i64", body)
            self.assertNotRegex(ir, r"constant \[4 x double\]")
            self.assertNotRegex(ir, r"constant \[2 x \[3 x float\]\]")

    def assert_call_boundaries(self, ir):
        # A memory value is loaded or stored whole only to cross a call or return: loaded right
        # before it is passed or returned, stored from a parameter or a call result. Arrays never
        # cross by value.
        aggregate = tuple(prefix.lstrip() for prefix in self.MEMORY_TYPES)
        for function in ir.split("\ndefine ")[1:]:
            signature, _, body = function.partition("\n")
            for crossing in [signature] + [line for line in body.splitlines() if " call " in line]:
                self.assertNotRegex(re.sub(r"sret\([^)]*\)", "", crossing),
                                    r"\[\d+ x [^%()@]*\] [%@]", "arrays must cross calls by reference")
            lines = [line.strip() for line in body.splitlines()]
            calls = {line.split(" = ")[0] for line in lines if " = call " in line}
            for line in lines:
                loaded = re.match(r"(%[\w.$]+) = load (.+?), ptr ", line)
                if loaded and loaded.group(2).startswith(aggregate):
                    self.assertFalse(loaded.group(2).startswith("["), line)
                    use = re.compile(re.escape(loaded.group(1)) + r"(?![\w.$])")
                    for other in lines:
                        if other != line and use.search(other):
                            self.assertRegex(other, r"^(ret |call |%[\w.$]+ = call )", other)
                stored = re.match(r"store (.+) (%[\w.$]+), ptr ", line)
                if stored and stored.group(1).startswith(aggregate):
                    self.assertFalse(stored.group(1).startswith("["), line)
                    value = stored.group(2)
                    self.assertTrue(value.startswith("%arg") or value in calls, line)

    def test_storage_checks_scale_with_nested_structs(self):
        # Value-size checks once re-walked every nested struct per mention (2^16 leaves here,
        # 38 s in Debug); per-type memoization keeps this linear.
        structs = " ".join(f"struct S{i} {{ a: S{i + 1}; b: S{i + 1}; }}" for i in range(16))
        locals_ = " ".join(f"let o{i}: (&S0)? = null;" for i in range(200))
        source = self.fixture("module main; " + structs + " struct S16 { x: u8; } "
                              "fn f(x: &S0) {} fn main(): i32 { " + locals_ + " return 7; }")
        result = self.invoke("check", source, "--format", "json")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertLess(self.last_cpu, 5.0 * CPU_FACTOR)

    def test_alias_and_constant_lookups_scale(self):
        # Alias, `Enum.variant` and array-length constant lookups once scanned the whole module
        # per use (30k items, Debug: aliases 28 s vs 1 s, constants 11.8 s vs 2.7 s without); name
        # indexes keep them near linear. Each shape is timed against the same program without
        # the indexed lookups.
        n = 30000

        def timed(declarations):
            source = self.fixture("module main; " + declarations + "fn main() {}")
            result = self.invoke("check", source, "--format", "json")
            self.assertEqual(result.returncode, 0, result.stdout[:2000])
            return self.last_cpu

        constants = "".join(f"const C{i}: usize = 2; " for i in range(n))

        def params(length):
            return "".join("fn g%d(%s) {} " % (j, ", ".join(f"a{i}: u8[{length(j * 100 + i)}]"
                                                            for i in range(100)))
                           for j in range(n // 100))

        calls = "fn k(e: E) {} fn h() { " + "k(E.a); " * n + "} "
        shapes = {
            # Same declarations; a builtin target skips the named-type lookup.
            "aliases": ("struct S { x: u8; } " + "".join(f"type A{i} = S; " for i in range(n)),
                        "struct S { x: u8; } " + "".join(f"type A{i} = u8; " for i in range(n))),
            "constants": (constants + params(lambda i: f"C{i}"), constants + params(lambda i: "2")),
            "enum uses": ("enum E { a, b } " + "".join(f"type A{i} = u8; " for i in range(n))
                          + calls, "enum E { a, b } " + calls),
        }
        for name, (indexed, baseline) in shapes.items():
            with self.subTest(shape=name):
                self.assertLess(timed(indexed), 1.5 * timed(baseline) + 1.5)

    def test_index_cannot_invalidate_its_base(self):
        # The base address is computed before the index; an index that frees or replaces the
        # owner of the base must be rejected (was a use-after-free).
        prefix = """module main;
struct Buffer { data: u8[4]; used: usize; }
struct Holder { inner: own Buffer; }
fn swap(h: &mut Holder): usize { h.inner = new Buffer { data: [0, 0, 0, 0], used: 0 }; return 0; }
fn main(): i32 { var h = Holder { inner: new Buffer { data: [1, 2, 3, 4], used: 0 } }; """
        for body in ("h.inner.data[swap(&mut h)] = 9; return h.inner.data[0] as i32; }",
                     "let x = h.inner.data[swap(&mut h)]; return x as i32; }",
                     "let r = &h.inner.data[swap(&mut h)]; let x = *r; return x as i32; }"):
            with self.subTest(body=body):
                self.reject(prefix + body, "E0202")
        self.native("""module main;
fn main(): i32 { var a: u8[3] = [1, 2, 0]; a[a[2]] = 7; let s: Slice<u8> = &a; return s[s[2]] as i32; }
""", 7)

    def test_constant_array_lengths(self):
        # Lengths fold constant expressions over const items, including ones declared later
        # in the module and imported ones; struct S precedes N on purpose.
        program = """module main;
struct S { a: u8[N * 2]; b: u32[(N + 2) / 3 - 1]; }
const N: usize = 4;
const W: u8 = 3;
fn sum(xs: &u8[N * 2]): u32 { var t: u32 = 0; for (var i: usize = 0; i < xs.len(); i += 1) { t += xs[i]; } return t; }
fn main(): i32 {
    var s = S { a: [1, 2, 3, 4, 5, 6, 7, 8], b: [9] };
    if (s.a.len() != 8 || s.b.len() != 1) { return 1; }
    let t: i64[W] = [1, 2, 3];
    if (t.len() != 3) { return 2; }
    let n = 5;
    let c = 7 as u8;
    if (sum(&s.a) != 36 || n != 5 || c != 7) { return 3; }
    return 42;
}
"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 42, mode=mode)
        self.import_program({
            'main.cx': '''module app;
                import sizes;
                import sizes::Count;
                struct Pair { a: u8[Count]; b: u8[sizes::Count + 1]; }
                fn main(): i32 {
                    let p = Pair { a: [1, 2], b: [3, 4, 5] };
                    let q: u16[sizes::Count * Count] = [1, 2, 3, 4];
                    return ((p.a.len() + p.b.len() + q.len()) as i32) * 4 + 6;
                }''',
            'sizes.cx': 'module sizes; pub const Count: u64 = 2;'})
        cases = [
            ("const N: usize = 4; fn f(a: u8[N - 5]) {}", "E0501"),
            ("const N: usize = 4; fn f(a: u8[N / 0]) {}", "E0501"),
            ("const M: i32 = -1; fn f(a: u8[M]) {}", "E0501"),
            ("fn f(a: u8[-1]) {}", "E0501"),
            ("fn f(a: u8[18446744073709551616]) {}", "E0501"),
            ("fn f(a: u8[4294967296 * 4294967296]) {}", "E0501"),
            ("fn f(a: u8[18446744073709551615 + 1]) {}", "E0501"),
            ("fn g(): usize { return 4; } fn f(a: u8[g()]) {}", "E0901"),
            ("const N: usize = 4; fn f(a: u8[N << 1]) {}", "E0102"),
            ("const N: usize = 4; fn f(a: u8[N % 3]) {}", "E0102"),
            ("const N: usize = 4; fn f(a: u8[N as usize]) {}", "E0102"),
            ("const F: f64 = 4.0; fn f(a: u8[F]) {}", "E0102"),
            ("const B: bool = true; fn f(a: u8[B]) {}", "E0102"),
            ("fn f() { let N: usize = 4; let a: u8[N] = [1, 2, 3, 4]; }", "E0102"),
            ("const N: usize = 4; fn f(N: usize) { let a: u8[N] = [1, 2, 3, 4]; }", "E0102"),
            ("fn f(a: u8[0x8000_0001]) {}", "E0002"),
            ("const N: usize = 0x4000_0000; fn f(a: u8[N * 2 + 1]) {}", "E0002"),
            # Lengths are bounded by their i64 representation, not 2^31: only storage limits
            # sized elements, so zero-size elements take any representable length.
            ("struct Z {} fn f(a: Z[0x1_0000_0000]) {}", None),
            ("struct Z {} fn f(a: Z[0x7FFF_FFFF_FFFF_FFFF]) {}", None),
            ("struct Z {} fn f(a: Z[0x8000_0000_0000_0000]) {}", "E0002"),
            ("fn f(a: u8[Q]) {}", "E0100"),
            ("const N: usize = 4; const M: usize = N; fn f(a: u8[M + 1]) { let b: u8[5] = a; }", None),
            ("fn f(a: u8[4_]) {}", "E0003"),
            ("const N: usize = missing(); fn f(a: u8[N]) {}", "E0100"),
            ("fn g(): usize { return 4; } const N: usize = g(); fn f(a: u8[N]) {}", "E0901"),
            # Composite constants: the hoisted pass runs before fields resolve, so these must
            # stay E0901 rather than misleading type errors.
            ("struct P { x: i32; a: u8[2]; } const Q: P = P { x: 1, a: [1, 2] };", "E0901"),
            ("struct B { v: i32; } struct P { x: i32; b: own B; } "
             "const Q: i32 = P { x: 1, b: new B { v: 1 } }.x;", "E0901"),
            ("enum E { a { x: u8[2] }, b } const Q: E = E.a { x: [1, 2] };", "E0901"),
            ("struct P { x: Late; } type Late = i32; const Q: P = P { x: 1 };", "E0901"),
            ("const Q: u8 = [1, 2][0];", "E0901"),
        ]
        for declarations, code in cases:
            with self.subTest(declarations=declarations):
                if code is None:
                    source = self.fixture("module main; " + declarations + " fn main() {}")
                    data = self.envelope(self.invoke("check", source, "--format", "json"))
                    self.assertEqual(data["status"], "success", data)
                else:
                    self.reject("module main; " + declarations + " fn main() {}", code,
                                "unsupported" if code == "E0901" else "error")
        self.module_fixture({'main.cx': 'module app; import hidden; fn f(a: u8[hidden::H]) {} fn main() {}',
                             'hidden.cx': 'module hidden; const H: usize = 2;'})
        data = self.envelope(self.invoke("check", RUN / f"case_{self.count}" / "main.cx",
                                         "--format", "json"))
        self.assertIn("E0111", [d["code"] for d in data["diagnostics"]], data)

    def test_array_repeat_literal(self):
        # `check` accepts these (test_array_repeat_lowering runs repeats natively).
        accepted = [
            "fn main() { let a: u8[4] = [7; 4]; }",
            "const N: usize = 3; fn main() { let a: u8[4][N] = [[0; 4]; N]; }",
            "fn main() { let a: u8[4]? = [7; 4]; }",
            "fn main() { let a: u8[0] = [7; 0]; }",
            "const N: u32 = 2; fn main() { let a: i64[N * 2] = [-1; N + N]; }",
            "fn f(a: u8[3]) {} fn main() { f([1; 3]); }",
        ]
        for body in accepted:
            with self.subTest(body=body):
                source = self.fixture("module main; " + body)
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        cases = [
            ("fn main() { let a: u8[4] = [7; 5]; }", "E0102"),
            ("fn main() { let a = [7; 4]; }", "E0102"),
            ("fn main() { let a: Slice<u8> = [7; 4]; }", "E0102"),
            ("fn main() { let n: usize = 4; let a: u8[4] = [7; n]; }", "E0102"),
            ("fn main() { let a: u8[4] = [7; 18446744073709551616]; }", "E0501"),
            ("const N: usize = 0xFFFF_FFFF_FFFF_FFFF; fn main() { let a: u8[4] = [7; N + 1]; }",
             "E0501"),
            ("fn main() { let a: u8[4] = [300; 4]; }", "E0501"),
            ("fn g(): usize { return 4; } fn main() { let a: u8[4] = [7; g()]; }", "E0901"),
            # The element is evaluated once, even for a zero count.
            ("fn main() { var a: u8[2] = [1, 2]; let r = &mut a; "
             "let b: u8[2][2] = [a; 2]; r[0] = 1; }", "E0202"),
            ("fn main() { var a: u8[2] = [1, 2]; let r = &mut a; "
             "let b: u8[2][0] = [a; 0]; r[0] = 1; }", "E0202"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module main; " + body, code,
                            "unsupported" if code == "E0901" else "error")

    ARRAY_REPEATS = """module main;
struct P { x: i32; y: u8; }
fn next(c: &mut i32): i32 { *c = *c + 1; return *c; }
fn total(a: u8[3][2]): i32 { return a[0][0] as i32 + a[1][2] as i32; }
fn main(): i32 {
    var c: i32 = 0;
    let a: i32[4] = [next(&mut c); 4];
    if (c != 1 || a[0] != 1 || a[3] != 1) { return 1; }
    let z: i32[0] = [next(&mut c); 0];
    if (c != 2) { return 2; }
    let p: P[5] = [P { x: next(&mut c), y: 4 }; 5];
    if (c != 3 || p[0].x != 3 || p[4].x != 3 || p[2].y != 4) { return 3; }
    let none: P[0] = [P { x: next(&mut c), y: 1 }; 0];
    if (c != 4) { return 4; }
    let nested: u8[3][2] = [[9; 3]; 2];
    if (nested[0][0] != 9 || nested[1][2] != 9 || total([[5; 3]; 2]) != 10) { return 5; }
    let rows: u8[2][3] = [[1, 2]; 3];
    if (rows[0][0] != 1 || rows[2][1] != 2) { return 6; }
    let one: u8[1] = [5; 1];
    let zero: u8[4][4] = [[0; 4]; 4];
    let negative: f64[2] = [-0.0; 2];
    // -0.0 is not all-zero bits: the repeat must keep the sign (1 / -0 = -inf).
    if (one[0] != 5 || zero[3][3] != 0 || negative[1] != 0.0 || 1.0 / negative[1] >= 0.0) {
        return 7;
    }
    var counts: i32[3][2] = [[next(&mut c); 3]; 2];
    counts[0][1] = 0;
    if (c != 5 || counts[0][1] != 0 || counts[1][1] != 5) { return 8; }
    return 42;
}
"""

    def test_array_repeat_lowering(self):
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.ARRAY_REPEATS, 42, mode=mode)
        # The IR does not grow with the count: one counted loop copies the first element.
        big = """module main;
fn main(): i32 {
    var big: u8[1048576] = [7; 1048576];
    big[3] = 1;
    return (big[0] + big[1048575] + big[3]) as i32;
}
"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode, size="1 MiB"):
                started = time.monotonic()
                self.native(big, 15, mode=mode)
                self.assertLess(time.monotonic() - started, 5.0)
        for ir in self.generated_ir(big):
            self.assertLess(len(ir), 64 << 10, "a repeat literal must not spell out its elements")
        for ir in self.generated_ir("module main; fn main(): i32 { "
                                    "let a: u8[1024][1024] = [[0; 1024]; 1024]; "
                                    "return a[1023][1023] as i32; }"):
            self.assertIn("llvm.memset", ir)
            self.assertNotIn("counter", ir)

    def test_array_and_slice_rejections(self):
        cases = [
            ("let a: u8[2] = [1, 2, 3];", "E0102"),
            ("let a = [1, 2];", "E0102"),
            ("let a: u8[2] = [1, 2]; let x = a[2];", "E0501"),
            ("let a: u8[2] = [1, 2]; let i: i32 = 0; let x = a[i];", "E0102"),
            ("let a: u8[2] = [1, 2]; a[0] = 3;", "E0104"),
            ("let a: u8[1] = [300];", "E0501"),
            ("var a: u8[2] = [1, 2]; let s: Slice<u8> = &a; a[0] = 3; let y = s[0];", "E0202"),
            ("var a: u8[1] = [1]; g(&mut a);", "E0102"),
            ("let a: u8[2] = [1, 2]; let r = &a[0]; a[1] = 3; let y = *r;", "E0104"),
            ("var a: u8[2] = [1, 2]; let r = &a[0]; a[1] = 3; let y = *r;", "E0202"),
            ("var a: u8[2] = [1, 2]; a[bump(&mut a)] = 3;", "E0202"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module main; fn g(s: Slice<u8>) {} "
                            "fn bump(a: &mut u8[2]): usize { a[0] = 9; return 0; } "
                            "fn main() { " + body + " }", code)
        modules = [
            ("fn f(a: &u8[2]) { a[0] = 1; }", "E0104"),
            ("fn f(a: Slice<u8>) { a[0] = 1; }", "E0104"),
            ("fn f(): Slice<u8> { let a: u8[1] = [1]; return &a; }", "E0204"),
            ("fn f(s: Slice<u8>) { let x = *s; }", "E0102"),
            ("fn f(a: u8[]) {}", "E0102"),
            ("fn f(a: u8[N]) {}", "E0100"),
            ("fn f(a: (own i32)[2]) {}", "E0901"),
            ("struct Slice { x: i32; }", "E0101"),
            ("struct B { xs: A[2]; } struct A { o: own i32; }", "E0901"),
            ("struct A { o: own i32; } fn f(xs: A[2]) {}", "E0901"),
            ("fn f(a: u8[1048577]) {}", "E0002"),
            ("struct H { a: u8[1048000]; b: u8[1000]; }", "E0002"),
            ("fn f() { let a: u32[262144]? = null; }", "E0002"),
            ("fn f() { let o: (u8[1048576])? = null; }", "E0002"),
            ("fn f() { let o: (Result<u8[524288], u8[524289]>)? = null; }",
             "E0002"),
            ("fn f(): Result<u8[1048576], i32> { return err(1); }", "E0002"),
            ("fn f(a: u64[18446744073709551615][2]) {}", "E0002"),
            ("const _4: usize = 8; fn f() { let a: u8[_4] = [1, 2, 3, 4]; }", "E0102"),
            ("struct SliceMut { x: i32; }", "E0101"),
            ("fn f(a: SliceMut<u8>) { let s: Slice<u8> = a; s[0] = 1; }", "E0104"),
            ("fn f(): &u8 { let a: u8[1] = [1]; return &a[0]; }", "E0204"),
            ("fn f(xs: E[2]) {} enum E { a { o: own i32 }, b }", "E0901"),
            ("fn f(a: u8" + "[1]" * 100000 + ") {}", "E0002"),
        ]
        for declarations, code in modules:
            with self.subTest(declarations=declarations):
                self.reject("module main; " + declarations + " fn main() {}", code,
                            "unsupported" if code == "E0901" else "error")
        # Array nesting follows the stack-derived type depth (the old fixed cap was 256).
        self.accept("module main; fn f(a: u8" + "[1]" * 1000 + ") {} fn main() {}")

    def test_mutable_slices(self):
        program = """module main;
fn fill(m: SliceMut<u8>, v: u8) { var i: usize = 0; while (i < m.len()) { m[i] = v; i = i + 1; } }
fn sum(s: Slice<u8>): i32 {
    var t: i32 = 0; var i: usize = 0;
    while (i < s.len()) { t = t + (s[i] as i32); i = i + 1; }
    return t;
}
fn first(m: SliceMut<u8>): SliceMut<u8> from m { return move m; }
fn main(): i32 {
    var a: u8[4] = [1, 2, 3, 4];
    let m: SliceMut<u8> = &mut a;
    fill(m, 5);
    m[3] = 7;
    let total = sum(m);
    let r = first(m);
    r[0] = 10;
    return total + (a[0] as i32) + (a[3] as i32);
}"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 39, mode=mode)
        helpers = ("fn fill(m: SliceMut<u8>) { m[0] = 1; } "
                   "fn read(s: Slice<u8>): u8 { return s[0]; } "
                   "fn bump(a: &mut u8[4]): usize { a[0] = 9; return 0; } "
                   "fn reset(m: SliceMut<u8>): usize { m[0] = 9; return 0; } "
                   "fn pair(x: SliceMut<u8>, y: SliceMut<u8>) {} "
                   "fn mixed(x: SliceMut<u8>, y: Slice<u8>) {} "
                   "fn first(m: SliceMut<u8>): SliceMut<u8> from m { return move m; } "
                   "fn shared(m: SliceMut<u8>): Slice<u8> from m { return m; } ")
        start = "var a: u8[4] = [1, 2, 3, 4]; var b: u8[4] = [5, 6, 7, 8]; "
        view = start + "let m: SliceMut<u8> = &mut a; "
        accepted = [
            view + "fill(m); m[1] = 2; fill(m);",
            view + "let s: Slice<u8> = m; let x = read(s); m[0] = 1;",
            view + "let x = read(m); m[0] = x;",
            view + "let n: usize = m.len(); m[0] = 1; let x = a[0];",
            view + "let r: SliceMut<u8> = &mut *m; r[0] = 1; m[1] = 2;",
            view + "let r = &mut m[0]; *r = 1; m[1] = 2;",
            view + "let i: usize = 0; m[i] = m[3];",
            start + "let m = first(&mut a); m[0] = 9; let x = a[0];",
            start + "let s = shared(&mut a); let x = s[0]; a[0] = 2;",
            start + "{ let m: SliceMut<u8> = &mut a; defer fill(m); } a[1] = 2;",
            start + "var i: usize = 0; while (i < 2) { let m: SliceMut<u8> = &mut a; m[0] = 1; "
                    "i = i + 1; } a[0] = 2;",
            start + "var m: SliceMut<u8> = &mut a; let s: Slice<u8> = m; m = &mut b; "
                    "let x = s[0];",
            start + "let s: Slice<u8> = &b; let m: SliceMut<u8> = &mut a; mixed(m, s);",
        ]
        for body in accepted:
            with self.subTest(body=body):
                source = self.fixture("module main; " + helpers + "fn main() { " + body + " }")
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        cases = [
            # Alias via parent: the parent array is frozen while the view lives.
            (view + "let x = a[0]; m[0] = 1;", "E0202"),
            (view + "a[0] = 1; m[0] = 2;", "E0202"),
            (view + "let n: SliceMut<u8> = &mut a; m[0] = 1; n[0] = 2;", "E0202"),
            # Shared reborrow: writes through the mutable view wait for the shared one.
            (view + "let s: Slice<u8> = m; m[0] = 1; let x = read(s);", "E0202"),
            (view + "let s: Slice<u8> = m; s[0] = 1;", "E0104"),
            (start + "let s = shared(&mut a); a[0] = 2; let x = s[0];", "E0202"),
            (start + "var m: SliceMut<u8> = &mut a; let s: Slice<u8> = m; m = &mut b; a[0] = 1; "
                     "let x = s[0];", "E0202"),
            # Subview (reborrow) while the parent view is used.
            (view + "let r: SliceMut<u8> = &mut *m; m[1] = 2; r[0] = 1;", "E0202"),
            (view + "let r = &mut m[0]; m[1] = 2; *r = 1;", "E0202"),
            (start + "let m: SliceMut<u8> = first(&mut a); let x = a[0]; m[0] = 9;", "E0202"),
            # Index arguments that mutate the base.
            (view + "m[bump(&mut a)] = 1;", "E0202"),
            (view + "m[reset(m)] = 1;", "E0202"),
            # Call arguments aliasing one view.
            (view + "pair(m, m);", "E0202"),
            (view + "mixed(m, m);", "E0202"),
            # Defer and loop escapes.
            (view + "defer fill(m); a[1] = 2;", "E0202"),
            (view + "var i: usize = 0; while (i < 2) { m[i] = 1; a[0] = 2; i = i + 1; }", "E0202"),
            # Moves.
            (view + "let n: SliceMut<u8> = m;", "E0205"),
            (view + "let n: SliceMut<u8> = move m; m[0] = 1;", "E0201"),
            # Creation rules.
            ("let a: u8[4] = [1, 2, 3, 4]; let m: SliceMut<u8> = &mut a;", "E0104"),
            (start + "let m: SliceMut<u8> = &a;", "E0102"),
            ("var a: u16[4] = [1, 2, 3, 4]; let m: SliceMut<u8> = &mut a;", "E0102"),
            (start + "let s: Slice<u8> = &a; let m: SliceMut<u8> = s;", "E0102"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module main; " + helpers + "fn main() { " + body + " }", code)
        modules = [
            ("fn f(): SliceMut<u8> { var a: u8[1] = [1]; return &mut a; }", "E0204"),
            ("fn f(): SliceMut<u8> { var a: u8[1] = [1]; let m: SliceMut<u8> = &mut a; "
             "return move m; }", "E0204"),
            ("struct H { m: SliceMut<u8>; }", "E0204"),
        ]
        for declarations, code in modules:
            with self.subTest(declarations=declarations):
                self.reject("module main; " + declarations + " fn main() {}", code)

    def test_array_slice_method(self):
        # Every accepted form also builds and runs (test_subslice_lowering checks values).
        helpers = ("fn head(s: Slice<u8>): Slice<u8> from s { return s.slice(0, 1); } "
                   "fn front(m: SliceMut<u8>): SliceMut<u8> from m { return (move m).slice(0, 1); } "
                   "fn tail(m: SliceMut<u8>): Slice<u8> from m { return m.slice(1, m.len()); } "
                   "fn bump(a: &mut u8[4]): usize { a[0] = 1; return 2; } "
                   "fn reset(m: SliceMut<u8>): usize { m[0] = 1; return 2; } "
                   "fn make(): u8[4] { return [1, 2, 3, 4]; } ")
        fixed = "let a: u8[4] = [1, 2, 3, 4]; "
        start = "var a: u8[4] = [1, 2, 3, 4]; "
        view = start + "let m: SliceMut<u8> = &mut a; "
        accepted = [
            fixed + "let s = a.slice(1, 3); let x = s[0];",
            fixed + "let x = a.slice(1, 3)[0]; let n = a.slice(1, 3).len();",
            fixed + "var s: Slice<u8> = &a; while (s.len() > 0) { s = s.slice(1, s.len()); }",
            fixed + "let h = head(&a); let x = h[0];",
            start + "let h = front(&mut a); h[0] = 9; let x = a[0];",
            start + "let m: SliceMut<u8> = a.slice(1, 3); m[0] = 7; let x = a[1];",
            start + "var i: usize = 0; while (i < 2) { let s: SliceMut<u8> = a.slice(i, 4); "
                    "s[0] = 1; i = i + 1; } a[0] = 1;",
            view + "let t = m.slice(1, m.len()); t[0] = 1; m[0] = 2;",
            view + "let s: Slice<u8> = m.slice(0, 2); let x = s[0]; m[0] = 1;",
            view + "let t: SliceMut<u8> = m.slice(0, 2); let u: SliceMut<u8> = t.slice(0, 1); "
                   "u[0] = 2; t[0] = 1; m[0] = 3;",
            view + "let n: usize = m.slice(0, 2).len(); m[0] = 1;",
            view + "m.slice(1, 3)[0] = 5; m[0] = 1;",
            # Calls #10: re-slicing a consumed SliceMut in a loop inherits its loan.
            start + "var m: SliceMut<u8> = &mut a; var n: usize = 4; "
                    "while (n > 1) { m = (move m).slice(1, n); n = n - 1; m[0] = 1; }",
        ]
        for body in accepted:
            with self.subTest(body=body):
                self.native("module main; " + helpers + "fn main() { " + body + " }", 0)
        cases = [
            # Statically bad ranges on fixed arrays.
            (fixed + "let s = a.slice(0, 5);", "E0501"),
            (fixed + "let s = a.slice(5, 4);", "E0501"),
            (fixed + "let s = a.slice(3, 2);", "E0501"),
            # Alias via parent.
            (start + "let s = a.slice(0, 2); a[0] = 1; let x = s[0];", "E0202"),
            (start + "let s: Slice<u8> = &a; let t = s.slice(0, 2); a[0] = 1; let x = t[0];",
             "E0202"),
            (start + "let s = a.slice(0, 2); var i: usize = 0; "
                     "while (i < 2) { a[i] = 1; let x = s[0]; i = i + 1; }", "E0202"),
            (start + "let s: Slice<u8> = a.slice(1, 3); let m: SliceMut<u8> = a.slice(0, 1); "
                     "let x = s[0];", "E0202"),
            # Whole-array paths: two live mutable subslices conflict.
            (start + "let x: SliceMut<u8> = a.slice(0, 2); let y: SliceMut<u8> = a.slice(2, 4); "
                     "x[0] = 1; y[0] = 1;", "E0202"),
            # Subslice of a mutable view freezes the parent view.
            (view + "let t = m.slice(0, 2); m[0] = 1; t[0] = 2;", "E0202"),
            (view + "let s: Slice<u8> = m.slice(0, 2); m[0] = 1; let x = s[0];", "E0202"),
            (view + "let t: SliceMut<u8> = m.slice(0, 2); let u: SliceMut<u8> = t.slice(0, 1); "
                    "t[0] = 1; u[0] = 2;", "E0202"),
            (view + "let t = (move m).slice(0, 2); let x = a[0]; t[0] = 1;", "E0202"),
            (view + "let t: SliceMut<u8> = (move m).slice(0, 2); m[0] = 1;", "E0201"),
            # Bounds that mutate the base while it is held.
            (start + "let s = a.slice(0, bump(&mut a));", "E0202"),
            (start + "let v: Slice<u8> = &a; let s = v.slice(0, bump(&mut a));", "E0202"),
            (view + "let s = m.slice(0, reset(m));", "E0202"),
            # Conservative (design doc Risks): a SliceMut subview inside its own index or bound
            # reborrows `m` mutably while the outer shared reservation is held.
            (view + "let x = m[m.slice(0, 1).len()];", "E0202"),
            (view + "let t = m.slice(0, m.slice(0, 1).len());", "E0202"),
            # Escapes.
            ("let s = make().slice(0, 1); let x = s[0];", "E0204"),
            # Loop re-slice of a non-consumed view needs a move.
            (start + "var m: SliceMut<u8> = &mut a; var n: usize = 4; "
                     "while (n > 1) { m = m.slice(1, n); n = n - 1; }", "E0902"),
            # Creation and typing.
            (fixed + "let m: SliceMut<u8> = a.slice(0, 2);", "E0102"),
            (start + "let s: Slice<u8> = &a; let m: SliceMut<u8> = s.slice(0, 2);", "E0102"),
            (fixed + "let s = a.slice(0, 2); s[0] = 1;", "E0104"),
            (fixed + "a.slice(1, 3)[0] = 5;", "E0104"),
            (fixed + "let s = a.slice(0);", "E0102"),
            (fixed + "let i: i32 = 0; let s = a.slice(i, 2);", "E0102"),
        ]
        for body, code in cases:
            with self.subTest(body=body):
                self.reject("module main; " + helpers + "fn main() { " + body + " }", code,
                            "unsupported" if code == "E0902" else "error")
        modules = [
            ("fn f(): Slice<u8> { let a: u8[4] = [1, 2, 3, 4]; return a.slice(0, 2); }", "E0204"),
            ("fn f(s: Slice<u8>, t: Slice<u8>): Slice<u8> from s { return t.slice(0, 1); }",
             "E0204"),
            ("fn f(s: Slice<u8>, t: Slice<u8>): Slice<u8> from s { return s.slice(0, 1); } "
             "fn g() { var a: u8[2] = [1, 2]; let b: u8[2] = [1, 2]; let r = f(&a, &b); "
             "a[0] = 2; let x = r[0]; }", "E0202"),
        ]
        for declarations, code in modules:
            with self.subTest(declarations=declarations):
                self.reject("module main; " + declarations + " fn main() {}", code)

    SUBSLICES = """module main;
fn copy(dst: SliceMut<u8>, src: Slice<u8>) {
    var i: usize = 0;
    while (i < dst.len()) { dst[i] = src[i]; i = i + 1; }
}
fn sum(s: Slice<u8>): i32 {
    var t: i32 = 0; var i: usize = 0;
    while (i < s.len()) { t = t + (s[i] as i32); i = i + 1; }
    return t;
}
fn set(m: SliceMut<u8>, v: u8) { m[0] = v; }
fn tail(m: SliceMut<u8>): SliceMut<u8> from m { let n = m.len(); return (move m).slice(1, n); }
fn main(): i32 {
    var a: u8[6] = [1, 2, 3, 4, 5, 6];
    let b: u8[6] = [10, 20, 30, 40, 50, 60];
    copy(a.slice(1, 3), b.slice(4, 6));
    if (a[0] != 1 || a[1] != 50 || a[2] != 60 || a[3] != 4) { return 1; }
    let s = b.slice(1, 5);
    let t = s.slice(1, 3);
    if (t.len() != 2 || t[0] != 30 || t[1] != 40) { return 2; }
    let n: usize = 3;
    if (b.slice(n, n).len() != 0 || s.slice(4, 4).len() != 0 || b.slice(6, 6).len() != 0) {
        return 3;
    }
    let m: SliceMut<u8> = &mut a;
    let u: SliceMut<u8> = m.slice(2, 6);
    set(u.slice(1, 2), 99);
    if (sum(m.slice(3, 4)) != 99) { return 4; }
    let r = tail(m);
    r[0] = 7;
    if (a[1] != 7 || a[3] != 99) { return 5; }
    if (a.slice(0, 6)[5] != 6 || sum(b.slice(0, 6)) != 210) { return 6; }
    var c: u8[3] = [0, 0, 0];
    copy(&mut c, b.slice(0, 3));
    if (sum(&c) != 60 || c[2] != 30) { return 7; }
    return 42;
}
"""

    def test_subslice_lowering(self):
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(self.SUBSLICES, 42, mode=mode)
        # Bounds: start > end, end > len and a start that would wrap when subtracted.
        helpers = ("fn view(s: Slice<u8>, start: usize, end: usize): usize "
                   "{ return s.slice(start, end).len(); } ")
        bad = [
            "let a: u8[4] = [1, 2, 3, 4]; var i: usize = 3; let n = a.slice(i, 2).len();",
            "let a: u8[4] = [1, 2, 3, 4]; var e: usize = 5; let n = a.slice(0, e).len();",
            "let a: u8[4] = [1, 2, 3, 4]; let n = view(&a, 2, 1);",
            "let a: u8[4] = [1, 2, 3, 4]; let n = view(&a, 0, 5);",
            "let a: u8[4] = [1, 2, 3, 4]; let n = view(&a, 18446744073709551615, 2);",
            "let a: u8[4] = [1, 2, 3, 4]; let n = view(&a, 18446744073709551615, "
            "18446744073709551615);",
            "let a: u8[4] = [1, 2, 3, 4]; let s = a.slice(1, 3); let n = view(s, 0, 3);",
        ]
        for body in bad:
            for mode in ("debug", "release"):
                with self.subTest(body=body, mode=mode):
                    self.native("module main; " + helpers + "fn main() { " + body + " }",
                                panic="P0006", mode=mode)

    def test_slice_bound_reservations_nest(self):
        # A subview's bound reservations must release only their own stack entries: an outer
        # argument or index holding the same loan stays held (was a crash, E9000).
        helpers = ("fn two(x: Slice<u8>, y: Slice<u8>): bool { return x.len() < y.len(); } "
                   "fn three(x: Slice<u8>, y: Slice<u8>, a: &mut u8[4]): bool { return true; } "
                   "fn bump(a: &mut u8[4]): usize { a[0] = 1; return 0; } ")
        accepted = [
            "fn f(s: Slice<u8>): bool { return two(s.slice(0, 1), s.slice(1, s.len())); }",
            "fn f(s: Slice<u8>): bool { return two(s, s.slice(0, 1)); }",
            "fn f(s: Slice<u8>): u8 { return s[s.slice(0, 1).len()]; }",
        ]
        for declarations in accepted:
            with self.subTest(declarations=declarations):
                source = self.fixture("module main; " + helpers + declarations + " fn main() {}")
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        # A divergent bound (`try` on err) under a receiver leaves no reference set: the rest
        # of the expression is unreachable, not a provenance failure (was E0902).
        divergent = "enum E { bad, } fn f(s: Slice<u8>): usize fails E { var n: usize = 0; "
        count = "let r: Result<usize, E> = err(.bad); "
        view = "let r: Result<Slice<u8>, E> = err(.bad); "
        for expression in (count + "n = s.slice(0, try r).len();",
                           count + "n = s.slice(0, try r)[0] as usize;",
                           count + "n = s.slice(try r, 1).len();",
                           view + "n = (try r).len();",
                           view + "n = (try r).slice(0, 1).len();"):
            with self.subTest(expression=expression):
                source = self.fixture("module main; " + divergent + expression +
                                      " return ok(n); } fn main() {}")
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        start = "var a: u8[4] = [1, 2, 3, 4]; let s: Slice<u8> = &a; "
        rejected = [
            start + "let r = three(s, s.slice(0, 1), &mut a);",
            start + "let t = s.slice(s.slice(0, 1).len(), bump(&mut a));",
            start + "let x = s[s.slice(0, 1).len() + bump(&mut a)];",
        ]
        for body in rejected:
            with self.subTest(body=body):
                self.reject("module main; " + helpers + "fn main() { " + body + " }", "E0202")

    def test_type_aliases(self):
        program = """module main;
type Byte = u8;
type Size = usize;
const N: Size = 4;
type Bytes = Byte[N];
type View = Slice<Byte>;
type Edit = SliceMut<u8>;
struct P { x: i32; }
type Q = P;
enum C { red, blue }
type K = C;
type Late = Early;
type Early = i32;
fn sum(v: View): i32 {
    var t: i32 = 0; var i: Size = 0;
    while (i < v.len()) { t = t + (v[i] as i32); i = i + 1; }
    return t;
}
fn bump(e: Edit) { e[0] = e[0] + 1; }
fn pick(k: K): Late { return match k { .red => 1, .blue => 2, }; }
fn main(): i32 {
    var b: Bytes = [1, 2, 3, 4];
    bump(&mut b);
    let q: Q = Q { x: 20 };
    let p: P = q;
    let k: K = K.blue;
    return sum(&b) + p.x + pick(k) + (N as i32) + (b.len() as i32);
}"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 41, mode=mode)
        accepted = [
            "type R = Result<i32, u8>; fn f(): R { return ok(1); }",
            "type B = u8[2]; fn f(): u8[2] { let b: B = [1, 2]; return b; }",
            "type A = i32; type B = A; fn f(x: B): A { return x; }",
            "type Late = u8[M]; const M: usize = 2; fn f(x: Late): u8[2] { return x; }",
            '@target::os("windows") type W = u8; @target::os("linux") type W = u16; '
            '@target::os("macos") type W = u32; fn f(): W { return 1; }',
            "pub type X = Hidden; struct Hidden { x: i32; }",
        ]
        for declarations in accepted:
            with self.subTest(declarations=declarations):
                source = self.fixture("module main; " + declarations + " fn main() {}")
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        cases = [
            ("type A = B; type B = A;", "E0102"),
            ("type A = A[2];", "E0102"),
            ("type A = own A;", "E0102"),
            ("type A = A?;", "E0102"),
            ("struct P { x: i32; } type P = i32;", "E0101"),
            ("type P = i32; fn P() {}", "E0101"),
            ("type P = i32; const P: i32 = 1;", "E0101"),
            ("type A = i32; type A = u8;", "E0101"),
            ("type Slice = i32;", "E0101"),
            ("type u8 = i32;", "E0101"),
            ("type A = i32; fn A.m() {}", "E0111"),
            ("struct P { x: i32; } type Q = P; fn Q.m() {}", "E0111"),
            ("struct P { x: i32; } type Q = P; drop fn Q(self: &mut P) {}", "E0111"),
            ("type A = Nope;", "E0100"),
            ("type A = u8[M];", "E0100"),
            ("type B = u8[4]; fn f(x: B): u8[3] { return x; }", "E0102"),
        ]
        for declarations, code in cases:
            with self.subTest(declarations=declarations):
                self.reject("module main; " + declarations + " fn main() {}", code)
        # Both spellings appear in mismatch diagnostics.
        data = self.reject("module main; type Bytes = u8[4]; fn f(x: Bytes): u8[3] { return x; } "
                           "fn main() {}", "E0102")
        self.assertIn("expected u8[3], found Bytes (= u8[4])", data["diagnostics"][0]["message"])
        # Review finding: composites are interned, and an alias spelling of a part must not leak
        # from the first use that built `A?` into a later `B?` of the same underlying type.
        data = self.reject("module main; type A = u8[2]; type B = u8[2]; fn f(x: A?) {} "
                           "fn g(y: B?) { if let v = y { let z: i32 = v; } } fn main() {}", "E0102")
        self.assertIn("found B (= u8[2])", data["diagnostics"][0]["message"])
        # Modules: pub aliases import like other items; private ones do not.
        files = {
            "main.cx": "module app; import data; import data::Word; "
                          "fn main(): i32 { let w: Word = 40; let v: data::Pair = data::Pair { a: 2 }; "
                          "return (w as i32) + v.a; }",
            "data.cx": "module data; pub type Word = u16; struct Hidden { a: i32; } "
                          "pub struct Inner { pub a: i32; } pub type Pair = Inner; type Secret = i32;",
        }
        self.import_program(files, 42)
        private = [
            "module app; import data::Secret; fn main() {}",
            "module app; import data; fn main() { let s: data::Secret = 1; }",
        ]
        for text in private:
            with self.subTest(text=text):
                files["main.cx"] = text
                source = self.module_fixture(files)
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertIn("E0111", [d["code"] for d in data["diagnostics"]], data)
        # Public interface: a pub alias records its canonical target.
        source = self.module_fixture({
            "main.cx": "module app; import data; fn main(): i32 { let w: data::Word = 42; "
                          "return w as i32; }",
            "data.cx": "module data; pub type Word = u16;",
        })
        executable = source.parent / ("alias.exe" if os.name == "nt" else "alias")

        def build():
            result = self.invoke("build", source, "-o", executable, "--format", "json")
            self.assertEqual(result.returncode, 0, self.envelope(result))
            self.assertEqual(subprocess.run([str(executable)]).returncode, 42)
            for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json"):
                metadata = json.loads(path.read_text())
                if metadata["output"] == str(executable):
                    return next(m["public_interface_fingerprint"] for m in metadata["modules"]
                                if m["name"] == "data")
            self.fail("missing alias interface")
        original = build()
        dependency = source.parent / "data.cx"
        dependency.write_text("module data; pub type Word = u32;")
        self.assertNotEqual(build(), original)
        # Bounds: untrusted source cannot expand aliases without limit. Alias uses are interned
        # (O(1) each), so chain length and depth follow the stack-derived guards (old fixed caps:
        # chain 64, type depth 512) and on the smallest (8 MiB) frontend stack the same source
        # gets E0002 instead of overflowing it.
        small = {"CRUX_INTERNAL_STACK_SIZE": str(8 << 20)}
        deep = "[1]" * 200
        legit = {
            "chain": "type A0 = u8; " + "".join(f"type A{i} = A{i - 1}; " for i in range(1, 1001))
                     + "fn f(x: A1000) {} ",
            "reverse chain": "".join(f"type A{i} = A{i - 1}; " for i in range(1000, 0, -1))
                             + "type A0 = u8; fn f(x: A1000) {} ",
            "depth": f"type A0 = u8{deep}; type A1 = A0{deep}; type A2 = A1{deep}; ",
            "use depth": f"type A0 = u8{deep}; type A1 = A0{deep}; fn f(x: A1{deep}) {{}} ",
        }
        for name, declarations in legit.items():
            with self.subTest(legit=name):
                self.accept("module main; " + declarations + "fn main() {}")
                self.reject("module main; " + declarations + "fn main() {}", "E0002", env=small)
        bounds = {
            # Distinct names of exponential length: the type-name budget.
            "doubling": "type R0 = Result<u8, u8>; "
                        + "".join(f"type R{i} = Result<R{i - 1}, R{i - 1}>; " for i in range(1, 40)),
            "lazy depth": "".join(f"type A{i} = A{i - 1}{deep}; " for i in range(60, 0, -1))
                          + "type A0 = u8; ",
            # 8000 uses of 4095 result positions each: the result-position budget.
            "expansion": "type R0 = Result<u8, u8>; "
                         + "".join(f"type R{i} = Result<R{i - 1}, R{i - 1}>; " for i in range(1, 12))
                         + "".join(f"fn g{i}(a: R11, b: R11, c: R11, d: R11) {{}} "
                                   for i in range(2000)),
            # Review finding: result positions reached through struct fields double per level
            # too (65536 per use of L16) and were never charged (80 uses ran for ~32 s Debug).
            "struct layers": "struct L0 { v: Result<u8, u8>; } "
                             + "".join(f"struct L{i} {{ a: L{i - 1}; b: L{i - 1}; }} " for i in range(1, 17))
                             + "".join(f"fn g{i}(x: L16) {{ discard x; }} " for i in range(80)),
        }
        # Verifier finding: values whose type is never spelled were never charged, yet borrow
        # tracking walks all their positions (600 inferred `let`s of L16 ran ~37 s Debug).
        layers = ("struct L0 { v: Result<u8, u8>; } "
                  + "".join(f"struct L{i} {{ a: L{i - 1}; b: L{i - 1}; }} " for i in range(1, 17)))
        bounds.update({
            "inferred lets": layers + "fn g(x: L16) { let a0 = x; "
                             + "".join(f"let a{i} = a{i - 1}; " for i in range(1, 80))
                             + "discard a79; } ",
            "call temporaries": layers + "fn mk(): L16 { return mk(); } fn g() { "
                                + "discard mk(); " * 80 + "} ",
            "match bindings": layers + "enum E { v { p: L16 }, w, } fn mk(): E { return mk(); } "
                              + "fn g() { " + "match mk() { .v{p} => { discard p; }, .w => {}, } " * 80
                              + "} ",
            "if-let bindings": layers + "fn mk(): L16? { return mk(); } fn g() { "
                               + "if let p = mk() { discard p; } " * 80 + "} ",
        })
        for name, declarations in bounds.items():
            with self.subTest(bound=name):
                self.reject("module main; " + declarations + "fn main() {}", "E0002")
                self.assertLess(self.last_cpu, 5 * CPU_FACTOR)  # CPU seconds; Debug: each <= 0.3
        # An absurd alias chain is refused at the depth guard in time linear in its length:
        # 4x the aliases may cost at most 8x (quadratic would be 16x).
        def absurd_chain(length):
            self.reject("module main; type A0 = u8; "
                        + "".join(f"type A{i} = A{i - 1}; " for i in range(1, length + 1))
                        + f"fn f(x: A{length}) {{}} fn main() {{}}", "E0002")
            return self.last_cpu
        short, long = absurd_chain(25000), absurd_chain(100000)
        self.assertLess(long, 8 * short + 0.5 * CPU_FACTOR, (short, long))
        # Review finding: each use of a deep alias re-walked its type tree per level (layout,
        # array element traits), so 100 uses of a 4000-deep alias took 33 s. Facts are memoized
        # per distinct type: depth D with U uses costs about depth D alone plus U uses alone
        # (D + U), not D x U (Debug CPU: 2.1 s vs 0.7 + 0.3 s; D x U would be ~1000 s).
        def alias_uses(depth, uses):
            self.accept("module main; type A0 = u8; "
                        + "".join(f"type A{i} = A{i - 1}[1]; " for i in range(1, depth + 1))
                        + "".join(f"fn g{j}(x: A{depth}) {{}} " for j in range(uses))
                        + "fn main() {}")
            return self.last_cpu
        # Host load only ever inflates CPU seconds (SMT / cache contention), and unevenly: one 1.6 s
        # run can take 3x while its 0.3 s partners do not (Linux Debug under a loaded host: 5.3 vs
        # 0.54 s, quiet ~1.6 vs 0.33 s). Best of 3 interleaved rounds per figure estimates the
        # intrinsic cost; the bounds below are unchanged and a real D x U regression inflates
        # every round.
        rounds = [(alias_uses(4000, 3000), alias_uses(4000, 1) + alias_uses(1, 3000)) for _ in range(3)]
        both, apart = min(r[0] for r in rounds), min(r[1] for r in rounds)
        self.assertLess(both, 3 * apart + CPU_FACTOR, (both, apart))
        self.assertLess(both, 5 * CPU_FACTOR)
        # Alias targets are not charged (only final uses expand): 1600 aliases of 2047-position
        # results pass in a small program.
        self.accept("module main; type R0 = Result<u8, u8>; "
                    + "".join(f"type R{i} = Result<R{i - 1}, R{i - 1}>; " for i in range(1, 11))
                    + "".join(f"type U{i} = Result<R10, R10>; " for i in range(1600))
                    + "fn main() {}")
        # The result-position budget scales with program source (one per source byte, at least
        # 4 Mi): 1100 uses of 4095 positions (~4.5 Mi) are refused in a small program and
        # accepted once 5 MiB of padding raises the budget past them.
        scaled = ("type R0 = Result<u8, u8>; "
                  + "".join(f"type R{i} = Result<R{i - 1}, R{i - 1}>; " for i in range(1, 12))
                  + "".join(f"struct S{i} {{ a: R11; }} " for i in range(1100)))
        self.reject("module main; " + scaled + "fn main() {}", "E0002")
        self.accept("module main; " + scaled + "fn main() {}\n//" + "x" * (5 << 20) + "\n")

    def test_divergent_while_true(self):
        program = """module main;
fn find(limit: i32): i32 {
    var i: i32 = 0;
    while (true) {
        i = i + 1;
        if (i * i > limit) { return i; }
    }
}
fn nested(): i32 {
    var n: i32 = 0;
    while ((true)) {
        while (true) { n = n + 1; if (n > 2) { break; } }
        return n;
    }
}
fn checked(x: i32): Result<i32, u8> {
    while (true) {
        if (x > 0) { return ok(x); }
        return err(1);
    }
}
fn spin(): i32 { while (true) { } }
fn after(): i32 { while (true) { return 0; } let dead: i32 = 1; }
fn main(): i32 {
    if (after() != 0) { return spin(); }
    let r = checked(30);
    let value = match r { ok(v) => v, err(e) => 0, };
    return find(50) + nested() + value;
}"""
        for mode in ("debug", "release"):
            with self.subTest(mode=mode):
                self.native(program, 41, mode=mode)
        accepted = [
            "fn f(): i32 { while (true) { } }",
            "fn f(): i32 { while (true) { continue; } }",
            "fn f(): i32 { while (true) { return 1; } let x: i32 = 2; }",
            "fn f(): i32 { if (true) { while (true) {} } else { return 1; } }",
            "fn f(): i32 { while (true) { while (true) { break; } } }",
        ]
        for declarations in accepted:
            with self.subTest(declarations=declarations):
                source = self.fixture("module main; " + declarations + " fn main() {}")
                data = self.envelope(self.invoke("check", source, "--format", "json"))
                self.assertEqual(data["status"], "success", data)
        rejected = [
            "fn f(): i32 { while (true) { break; } }",
            "fn f(): i32 { while (true) { if (true) { break; } } }",
            "fn f(): i32 { while (1 == 1) { return 1; } }",
            "fn f(): i32 { for (;;) { return 1; } }",
            "fn f(): i32 { while (false) { return 1; } }",
            "fn f(): i32 { while (true) { while (true) { return 1; } break; } }",
        ]
        for declarations in rejected:
            with self.subTest(declarations=declarations):
                self.reject("module main; " + declarations + " fn main() {}", "E0108")

def run_parallel(jobs):
    """Run the suite in worker processes, each with a private RUN directory and cache root.

    Tests keep per-process state (fixture counter, cache globs under WORK), so workers are
    separate interpreters running explicit test names; chunks are scheduled dynamically.
    """
    import concurrent.futures
    import re
    import threading
    names = [f"CompilerTests.{name}" for name in unittest.TestLoader().getTestCaseNames(CompilerTests)]
    # Single tests vary from milliseconds to tens of seconds; small chunks keep workers balanced.
    chunk = max(1, int(os.environ.get("CRUX_TEST_CHUNK", "1")))
    chunks = [names[i:i + chunk] for i in range(0, len(names), chunk)]
    stop = threading.Event()
    lock = threading.Lock()
    totals = {"ran": 0, "skipped": 0, "failed": 0}
    started = time.monotonic()
    def work(batch):
        if stop.is_set():
            return
        env = dict(os.environ, CRUX_TEST_JOBS="1")
        result = subprocess.run([sys.executable, str(Path(__file__).resolve()), str(COMPILER), str(REPORT_WORK), *batch],
                                capture_output=True, text=True, encoding="utf-8", errors="replace", env=env)
        ran = re.search(r"^Ran (\d+) tests?", result.stderr, re.M)
        skipped = re.search(r"skipped=(\d+)", result.stderr)
        with lock:
            totals["ran"] += int(ran.group(1)) if ran else 0
            totals["skipped"] += int(skipped.group(1)) if skipped else 0
            if result.returncode != 0 or not ran:
                # Crashed or failing workers (including interpreter crashes) fail the suite.
                totals["failed"] += 1
                stop.set()
                sys.stderr.write(f"--- worker failed (exit {result.returncode}): {' '.join(batch)}\n")
                sys.stderr.write(result.stdout + result.stderr)
            else:
                for line in result.stderr.splitlines():
                    if line.endswith(" ... ok") or " ... skipped" in line:
                        sys.stderr.write(line + "\n")
            sys.stderr.flush()
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for future in [pool.submit(work, batch) for batch in chunks]:
            future.result()
    elapsed = time.monotonic() - started
    sys.stderr.write("-" * 70 + f"\nRan {totals['ran']} tests in {elapsed:.3f}s with {jobs} workers\n\n")
    if totals["failed"] or totals["ran"] != len(names):
        sys.stderr.write(f"FAILED (workers failed={totals['failed']}, expected {len(names)} tests)\n")
        return 1
    sys.stderr.write(f"OK (skipped={totals['skipped']})\n" if totals["skipped"] else "OK\n")
    return 0


if __name__ == "__main__":
    # Explicit test names or unittest options run serially in-process (unittest-compatible).
    # CRUX_TEST_JOBS=1 forces the serial runner; the default uses up to 8 workers, capped so
    # per-test subprocess timeouts keep their margin under load.
    jobs = int(os.environ.get("CRUX_TEST_JOBS") or min(8, os.cpu_count() or 1))
    if jobs > 1 and len(sys.argv) == 1:
        try:
            RUN.rmdir()
        except OSError:
            pass
        sys.exit(run_parallel(jobs))
    unittest.main(verbosity=2, failfast=True)
