"""Compile-time scaling of aggregate values: shape x value size x optimization level.

Each shape is one small program whose cost is dominated by moving a `Big` struct (u64 fields) of the
requested size. Every build uses a fresh cache root, runs inside a Windows job object (whole process
tree killed on timeout, optional memory cap) and records the exit kind, compiler stage timings, IR
size, the program's result and the largest native stack frame.
"""
import argparse
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
# Shapes that move one large value (tests build each up to the 1 MiB value limit).
SHAPES = ("binding", "assign", "param", "return", "optional", "enum_match", "result_try",
          "zero_literal", "const_literal")
# Shapes that scale code size instead; opt-in through --shapes.
CODE_SHAPES = ("lowering_mix",)
FAILED = ("timeout", "crash", "memory_limit", "compiler_crash")


ELEMENTS = {"u64": 8, "u8": 1}


def data_length(size_bytes, element):
    # Big = tag + data, kept 16 bytes under the label so the optional/enum wrappers (+8 tag) and
    # Result<Big, Err> (+8 tag, +8 error) still fit the 1 MiB storage limit at the largest size.
    return max(1, (size_bytes - 24) // ELEMENTS[element])


LITERAL_LIMIT = 65536  # parser: elements per array literal


def mix_program(size_bytes):
    """`lowering_mix`: size_bytes // 64 small functions, each mixing struct params and returns, `??`,
    an enum match, `try` and checked arithmetic, so the llvm_ir stage (not one large value)
    dominates. Returns (source, expected exit code, struct size in bytes)."""
    count = max(2, size_bytes // 64)
    out = ["module main;", "struct P { a: u64; b: u64; }", "enum Box { empty, full { v: P }, }",
           "enum Err { bad, }",
           "noinline fn pick(f: bool): P? { if (f) { return P { a: 1, b: 2 }; } return null; }",
           "noinline fn wrap(q: P): Box { if (q.a > 0) { return Box.full { v: q }; } return Box.empty; }",
           "fn step0(p: P, n: u64): P fails Err { return ok(P { a: p.a, b: p.b + n }); }"]
    for i in range(1, count):
        out.append(f"fn step{i}(p: P, n: u64): P fails Err {{ let q = pick(n > 0) ?? P {{ a: 0, b: 0 }}; "
                   "let s: u64 = match wrap(q) { .empty => 0, .full { v } => v.a + v.b * 3, }; "
                   f"let r = try step{i - 1}(P {{ a: p.a + q.a, b: p.b ^ s }}, (n * 7 + s) % 1000); "
                   "return ok(P { a: r.a % 1000, b: r.b }); }")
    out.append(f"fn main(): i32 {{ return match step{count - 1}(P {{ a: 1, b: 1 }}, 5) {{ "
               "ok(x) => ((x.a + x.b) % 200) as i32, err(_) => 255, }; }")

    # Expected result: arguments thread down to step0; each level only reduces `a` on the way back.
    a, b, n = 1, 1, 5
    for _ in range(count - 1):
        qa, qb = (1, 2) if n > 0 else (0, 0)
        s = qa + qb * 3 if qa > 0 else 0
        a, b, n = a + qa, b ^ s, (n * 7 + s) % 1000
    a, b = a % 1000, b + n
    return "\n".join(out) + "\n", (a + b) % 200, 16


def program(shape, size_bytes, element="u64"):
    """Returns (source, expected exit code, Big size in bytes)."""
    if shape == "lowering_mix":
        return mix_program(size_bytes)
    n = data_length(size_bytes, element)
    # Fields data, data1, ... each within the array literal limit (one field below 512 KiB).
    chunks = [min(LITERAL_LIMIT - 1, n - start) for start in range(0, n, LITERAL_LIMIT - 1)]
    names = ["data"] + [f"data{i}" for i in range(1, len(chunks))]
    fields = " ".join(f"{name}: {element}[{count}];" for name, count in zip(names, chunks))
    last = f"{names[-1]}[{chunks[-1] - 1}]"

    def literal(values):
        parts, start = [], 0
        for name, count in zip(names, chunks):
            parts.append(f"{name}: [" + ", ".join(map(str, values[start:start + count])) + "]")
            start += count
        return ", ".join(parts)

    out = ["module main;", f"struct Big {{ tag: u64; {fields} }}",
           f"noinline fn make(t: u64): Big {{ return Big {{ tag: t, {literal([0] * n)} }}; }}"]
    if shape == "zero_literal":
        out.append(f"fn main(): i32 {{ let v = make(7); return (v.tag + (v.{last} as u64)) as i32; }}")
        expected = 7
    elif shape == "const_literal":
        values = [(i % 7) + 1 for i in range(n)]
        out.append(f"noinline fn filled(t: u64): Big {{ return Big {{ tag: t, {literal(values)} }}; }}")
        out.append(f"fn main(): i32 {{ let v = filled(7); return (v.tag + (v.{last} as u64)) as i32; }}")
        expected = 7 + values[-1]
    elif shape == "binding":
        out.append("fn main(): i32 { let a = make(3); let b = a; let c = b; let d = c; let e = d; "
                   f"return (e.tag + (e.{last} as u64)) as i32; }}")
        expected = 3
    elif shape == "assign":
        out.append("fn main(): i32 { let a = make(3); var b = make(4); b = a; var c = make(5); c = b; "
                   "return c.tag as i32; }")
        expected = 3
    elif shape == "param":
        out.append("noinline fn take(v: Big): u64 { return v.tag + (v.data[0] as u64); }")
        out.append("fn main(): i32 { let a = make(3); "
                   "return (take(a) + take(a) + take(a) + take(a)) as i32; }")
        expected = 12
    elif shape == "return":
        out.append("noinline fn r1(t: u64): Big { return make(t); }")
        out.append("noinline fn r2(t: u64): Big { return r1(t + 1); }")
        out.append("noinline fn r3(t: u64): Big { return r2(t + 1); }")
        out.append("fn main(): i32 { let v = r3(1); return v.tag as i32; }")
        expected = 3
    elif shape == "optional":
        out.append("noinline fn find(f: bool): Big? { if (f) { return make(3); } return null; }")
        out.append("fn main(): i32 { let a = find(true) ?? make(9); var s: u64 = a.tag; "
                   "if let b = find(true) { s += b.tag; } return s as i32; }")
        expected = 6
    elif shape == "enum_match":
        out.append("enum Box { empty, full { v: Big }, }")
        out.append("noinline fn boxed(f: bool): Box { if (f) { return Box.full { v: make(3) }; } "
                   "return Box.empty; }")
        out.append("fn main(): i32 { let s: u64 = match boxed(true) { .empty => 0, .full { v } => v.tag, }; "
                   "return s as i32; }")
        expected = 3
    elif shape == "result_try":
        out.append("enum Err { bad, }")
        out.append("noinline fn fallible(f: bool): Big fails Err { if (f) { return ok(make(3)); } "
                   "return err(.bad); }")
        out.append("noinline fn chain(): u64 fails Err { let v = try fallible(true); return ok(v.tag); }")
        out.append("fn main(): i32 { return match chain() { ok(x) => x as i32, err(_) => 100, }; }")
        expected = 3
    else:
        raise ValueError(shape)
    return "\n".join(out) + "\n", expected, 8 + ELEMENTS[element] * n


class Job:
    """Windows job object: kills the whole tree (cruxc + clang + lld) and tracks peak memory."""

    class Basic(ctypes.Structure):
        _fields_ = [("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
                    ("LimitFlags", ctypes.c_uint32), ("MinimumWorkingSetSize", ctypes.c_size_t),
                    ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", ctypes.c_uint32),
                    ("Affinity", ctypes.c_size_t), ("PriorityClass", ctypes.c_uint32),
                    ("SchedulingClass", ctypes.c_uint32)]

    class Io(ctypes.Structure):
        _fields_ = [(name, ctypes.c_uint64) for name in
                    ("ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
                     "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class Extended(ctypes.Structure):
        pass

    Extended._fields_ = [("BasicLimitInformation", Basic), ("IoInfo", Io),
                         ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
                         ("PeakProcessMemoryUsed", ctypes.c_size_t),
                         ("PeakJobMemoryUsed", ctypes.c_size_t)]

    def __init__(self, memory_limit):
        kernel = ctypes.windll.kernel32
        kernel.CreateJobObjectW.restype = ctypes.c_void_p
        kernel.SetInformationJobObject.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32]
        kernel.QueryInformationJobObject.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p,
                                                     ctypes.c_uint32, ctypes.c_void_p]
        kernel.AssignProcessToJobObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        kernel.TerminateJobObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        self.kernel, self.handle = kernel, kernel.CreateJobObjectW(None, None)
        if not self.handle:
            raise OSError("CreateJobObject failed")
        info = Job.Extended()
        info.BasicLimitInformation.LimitFlags = 0x2000  # KILL_ON_JOB_CLOSE
        if memory_limit:
            info.BasicLimitInformation.LimitFlags |= 0x200  # JOB_MEMORY
            info.JobMemoryLimit = memory_limit
        if not kernel.SetInformationJobObject(self.handle, 9, ctypes.byref(info), ctypes.sizeof(info)):
            raise OSError("SetInformationJobObject failed")

    def assign(self, process):
        if not self.kernel.AssignProcessToJobObject(self.handle, ctypes.c_void_p(int(process._handle))):
            raise OSError("AssignProcessToJobObject failed")

    def peak(self):
        info = Job.Extended()
        self.kernel.QueryInformationJobObject(self.handle, 9, ctypes.byref(info), ctypes.sizeof(info), None)
        return info.PeakJobMemoryUsed

    def kill(self):
        self.kernel.TerminateJobObject(self.handle, 1)

    def close(self):
        self.kernel.CloseHandle(self.handle)


def bounded_run(command, cwd, env, timeout, memory_limit):
    """Runs command; returns (returncode or None on timeout, stdout, stderr, seconds, peak bytes)."""
    start = time.perf_counter()
    if os.name != "nt":
        try:
            run = subprocess.run(list(map(str, command)), cwd=cwd, env=env, capture_output=True, text=True,
                                 encoding="utf-8", errors="replace", timeout=timeout, start_new_session=True)
            return run.returncode, run.stdout, run.stderr, time.perf_counter() - start, None
        except subprocess.TimeoutExpired as expired:
            return None, expired.stdout or "", expired.stderr or "", time.perf_counter() - start, None
    job = Job(memory_limit)
    try:
        # Suspended until assigned so no child escapes the job.
        process = subprocess.Popen(list(map(str, command)), cwd=cwd, env=env, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
                                   creationflags=0x4)
        job.assign(process)
        ctypes.windll.ntdll.NtResumeProcess(ctypes.c_void_p(int(process._handle)))
        try:
            out, err = process.communicate(timeout=timeout)
            code = process.returncode
        except subprocess.TimeoutExpired:
            job.kill()
            out, err = process.communicate()
            code = None
        return code, out, err, time.perf_counter() - start, job.peak()
    finally:
        job.close()


def cache_values(build):
    path = build / "CMakeCache.txt"
    return {line.split(":", 1)[0]: line.split("=", 1)[1]
            for line in path.read_text().splitlines()
            if line and not line.startswith(("#", "//")) and ":" in line and "=" in line} if path.is_file() else {}


def frames(clang, ir, level, triple, folder, env, timeout):
    """Largest stack frame per function from clang's assembly of the cached module."""
    assembly = folder / "module.s"
    if os.name == "nt":
        code, _, err, _, _ = bounded_run([clang, "-Wno-override-module", "-target", triple, level, "-S", ir,
                                          "-o", assembly], folder, env, timeout, None)
        if code != 0:
            return {"error": (err or "")[-500:]}
        # .seh_stackalloc only exists where LLVM emits unwind info: a function -O2 infers
        # nounwind has none, so its prologue (`subq $N, %rsp`, or `movl $N, %eax` + __chkstk
        # for a frame past a page) is read as well.
        sizes, current, probe = {}, None, None
        for line in assembly.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            label = re.match(r'^"?([A-Za-z_$][\w$.@]*)"?:', line)
            if label and not line.startswith(".L"):
                current, probe = label.group(1), None
                continue
            if line.startswith(".seh_proc"):
                current, probe = line.split()[1], None
                continue
            if not current:
                continue
            size = None
            if line.startswith(".seh_stackalloc"):
                size = int(line.split()[1])
            elif match := re.match(r"^mov[lq]\s+\$(\d+), %[er]ax", line):
                probe = int(match.group(1))
            elif re.match(r"^callq\s+__chkstk\b", line) and probe is not None:
                size = probe
            elif match := re.match(r"^subq\s+\$(\d+), %rsp", line):
                size = int(match.group(1))
            if size is not None:
                sizes[current] = max(sizes.get(current, 0), size)
        assembly.unlink()
    else:
        obj = folder / "frames.o"
        code, _, err, _, _ = bounded_run([clang, "-Wno-override-module", "-target", triple, level, "-c", ir,
                                          "-fstack-size-section", "-o", obj], folder, env, timeout, None)
        if code != 0:
            return {"error": (err or "")[-500:]}
        reader = Path(clang).with_name("llvm-readobj-23")
        if not reader.is_file():
            reader = Path(clang).with_name("llvm-readobj")
        text = subprocess.run([str(reader), "--stack-sizes", str(obj)], capture_output=True, text=True).stdout
        sizes = {}
        for function, size in re.findall(r"Functions: \[([^\]]+)\]\s+Size: (0x[0-9a-fA-F]+|\d+)", text):
            sizes[function] = int(size, 0)
        obj.unlink()
    if not sizes:
        return {"max_bytes": 0, "function": None, "per_function": {}}
    function = max(sizes, key=sizes.get)
    return {"max_bytes": sizes[function], "function": function, "per_function": sizes}


def classify(code, out, err, peak, memory_limit):
    if code is None:
        return "timeout", None
    diagnostics = []
    try:
        diagnostics = json.loads(out).get("diagnostics", [])
    except (json.JSONDecodeError, AttributeError):
        pass
    first = diagnostics[0] if diagnostics else None
    detail = {"code": first.get("code"), "message": first.get("message")} if first else None
    if code == 0:
        return "ok", detail
    if memory_limit and peak and peak >= memory_limit * 0.95:
        return "memory_limit", detail
    if first and first.get("code") == "E9001":
        return "crash", detail
    if first and first.get("code"):
        return first["code"], detail
    return "compiler_crash", detail


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--output", type=Path, help="results JSON (default WORK/results.json)")
    parser.add_argument("--label", default="", help="free-form tag recorded in the results, e.g. 'patched'")
    parser.add_argument("--shapes", default=",".join(SHAPES))
    parser.add_argument("--sizes-kib", default="1,4,16,64,256,1024")
    parser.add_argument("--element", choices=tuple(ELEMENTS), default="u64",
                        help="array element of Big.data (u8 reproduces the R1 by-value probe)")
    parser.add_argument("--levels", default="O0,O2")
    parser.add_argument("--samples", type=int, default=3)
    parser.add_argument("--large-samples", type=int, default=1, help="samples for sizes above --large-from-kib")
    parser.add_argument("--large-from-kib", type=int, default=16)
    parser.add_argument("--timeout", type=float, default=300.0, help="seconds per build")
    parser.add_argument("--memory-limit-mib", type=int, default=16384, help="job memory cap (Windows), 0 = none")
    parser.add_argument("--no-skip", action="store_true",
                        help="keep building larger sizes after a timeout/crash for that shape and level")
    parser.add_argument("--no-frames", action="store_true")
    args = parser.parse_args()
    shapes = [s for s in args.shapes.split(",") if s]
    if any(s not in SHAPES + CODE_SHAPES for s in shapes):
        parser.error(f"shapes must be among {','.join(SHAPES + CODE_SHAPES)}")
    sizes = [int(s) for s in args.sizes_kib.split(",") if s]
    levels = [s for s in args.levels.split(",") if s]
    if any(level not in ("O0", "O2") for level in levels) or not sizes or min(sizes) < 1:
        parser.error("levels are O0/O2; sizes are positive KiB")
    if not 1 <= args.samples <= 31 or not 1 <= args.large_samples <= 31:
        parser.error("samples must be 1..31")
    if os.name == "nt":
        # No Windows Error Reporting dialogs for crashing children (inherited error mode).
        ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002 | 0x8000)
    compiler, work = args.compiler.resolve(), args.work.resolve()
    output = (args.output or work / "results.json").resolve()
    work.mkdir(parents=True, exist_ok=True)
    cache = cache_values(compiler.parent)
    env = dict(os.environ)
    if "CLYNX_STD_CACHE" not in env and "CRUX_STD_CACHE" not in env:
        env["CLYNX_STD_CACHE"] = "off"
    if "CLYNX_DAEMON" not in env and "CRUX_DAEMON" not in env:
        env["CLYNX_DAEMON"] = "off"
    for variable in ("INCLUDE", "LIB"):
        if cache.get("CRUX_HOST_" + variable):
            env[variable] = cache["CRUX_HOST_" + variable]
    clang = cache.get("CRUX_CLANG") or shutil.which("clang")
    memory_limit = args.memory_limit_mib * 1024 * 1024
    capabilities = subprocess.run([str(compiler), "capabilities", "--format", "json"], capture_output=True,
                                  text=True, env=env).stdout
    result = {"schema_version": "0.1", "label": args.label, "invocation": sys.argv,
              "started_utc": datetime.now(timezone.utc).isoformat(), "compiler": str(compiler),
              "compiler_version": json.loads(capabilities).get("compiler_version") if capabilities else None,
              "compiler_sha256": hashlib.sha256(compiler.read_bytes()).hexdigest(),
              "harness_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              "clang": clang, "host": platform.platform(), "logical_cpus": os.cpu_count(),
              "method": "serial builds, fresh cache root per sample, process-tree wall time; stage times from "
                        "--timings; frames from clang -S (.seh_stackalloc) or -fstack-size-section",
              "value": f"struct Big {{ tag: u64; data: {args.element}[(size - 24) / {ELEMENTS[args.element]}]; }} "
                       f"(data split into fields of <= {LITERAL_LIMIT - 1} elements)",
              "settings": {"samples": args.samples, "large_samples": args.large_samples,
                           "large_from_kib": args.large_from_kib, "timeout_s": args.timeout,
                           "memory_limit_mib": args.memory_limit_mib, "skip_after_failure": not args.no_skip},
              "runs": []}
    if os.name == "nt":
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as cpu:
            result["cpu_model"] = winreg.QueryValueEx(cpu, "ProcessorNameString")[0].strip()

    def save():
        result["updated_utc"] = datetime.now(timezone.utc).isoformat()
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8")

    for shape in shapes:
        for level in levels:
            failed_at = None
            for kib in sorted(sizes):
                text, expected, value_bytes = program(shape, kib * 1024, args.element)
                folder = work / shape / f"{kib}k"
                folder.mkdir(parents=True, exist_ok=True)
                source = folder / "main.cx"
                source.write_text(text, encoding="utf-8")
                entry = {"shape": shape, "size_kib": kib, "value_bytes": value_bytes, "level": level,
                         "source_bytes": len(text.encode()), "expected_exit": expected, "samples": []}
                result["runs"].append(entry)
                if failed_at is not None:
                    entry["skipped"] = f"{failed_at} at a smaller size"
                    print(f"{shape:13} {kib:5}KiB {level}: skipped ({entry['skipped']})", flush=True)
                    save()
                    continue
                count = args.large_samples if kib >= args.large_from_kib else args.samples
                for index in range(count):
                    sample_dir = folder / f"{level}-s{index}"
                    shutil.rmtree(sample_dir, ignore_errors=True)
                    sample_dir.mkdir(parents=True)
                    binary = sample_dir / ("program.exe" if os.name == "nt" else "program")
                    timings = sample_dir / "timings.json"
                    command = [compiler, "build", source, "-o", binary, "--format", "json", "--timings", timings,
                               "--cache-root", sample_dir / "cache", *(["--release"] if level == "O2" else [])]
                    code, out, err, seconds, peak = bounded_run(command, sample_dir, env, args.timeout,
                                                                memory_limit)
                    kind, detail = classify(code, out, err, peak, memory_limit)
                    sample = {"exit_kind": kind, "wall_s": round(seconds, 4), "peak_job_memory_bytes": peak}
                    if detail:
                        sample["diagnostic"] = detail
                    if kind == "ok":
                        stage = json.loads(timings.read_text())
                        if stage.get("cache_hit"):
                            raise RuntimeError(f"unexpected cache hit: {sample_dir}")
                        sample["milliseconds"] = stage["milliseconds"]
                        # ir/<cgu>.ll exist only under --emit-llvm (P1b D21): timed builds skip them.
                        irs = list(sample_dir.glob("cache/cache/*/ir/*.ll"))
                        if irs:
                            sample["ir_bytes"] = sum(ir.stat().st_size for ir in irs)
                        run = subprocess.run([str(binary)], capture_output=True, timeout=60)
                        sample["run_exit"] = run.returncode
                        sample["run_correct"] = run.returncode == expected
                        if index == 0 and not args.no_frames:
                            triple = json.loads(next(sample_dir.glob("cache/cache/*/metadata.json"))
                                                .read_text())["target"]
                            # An untimed --emit-llvm rebuild supplies the module the frame probe reads.
                            ir_cache = sample_dir / "ir-cache"
                            rebuild = subprocess.run([str(compiler), "build", str(source), "-o", str(binary),
                                                      "--format", "json", "--cache-root", str(ir_cache),
                                                      "--emit-llvm", *(["--release"] if level == "O2" else [])],
                                                     cwd=sample_dir, env=env, capture_output=True, text=True,
                                                     timeout=args.timeout)
                            if rebuild.returncode != 0:
                                raise RuntimeError(f"--emit-llvm rebuild failed (rc {rebuild.returncode}): "
                                                   f"{(rebuild.stdout or '')[-800:]}{(rebuild.stderr or '')[-800:]}")
                            # One source file -> one CGU (P1c D33): ir/0.ll is the whole module.
                            irs = list(ir_cache.glob("cache/*/ir/*.ll"))
                            if len(irs) != 1:
                                raise RuntimeError(f"--emit-llvm rebuild wrote {len(irs)} CGU texts under {ir_cache}, expected 1")
                            ir = irs[0]
                            sample["ir_bytes"] = ir.stat().st_size
                            entry["frames"] = frames(clang, ir, "-" + level, triple, sample_dir, env,
                                                     args.timeout)
                        shutil.rmtree(sample_dir / "cache", ignore_errors=True)
                        shutil.rmtree(sample_dir / "ir-cache", ignore_errors=True)
                        binary.unlink(missing_ok=True)
                    else:
                        sample["output_tail"] = ((out or "")[-1500:], (err or "")[-1500:])
                        shutil.rmtree(sample_dir / "cache", ignore_errors=True)
                    entry["samples"].append(sample)
                    print(f"{shape:13} {kib:5}KiB {level} s{index}: {kind:12} {seconds:8.2f}s"
                          + (f" llvm_ir={sample['milliseconds'].get('llvm_ir', 0):.0f}ms"
                             f" obj={sample['milliseconds'].get('object_generation', 0):.0f}ms"
                             f" ir={sample.get('ir_bytes', '-')}B" if kind == "ok" else
                             f" {detail['code'] if detail else ''}"), flush=True)
                    save()
                    if kind != "ok":
                        break
                kinds = [s["exit_kind"] for s in entry["samples"]]
                entry["exit_kind"] = kinds[-1]
                ok = [s for s in entry["samples"] if s["exit_kind"] == "ok"]
                if ok:
                    walls = [s["wall_s"] for s in ok]
                    entry["summary"] = {
                        "median_wall_s": statistics.median(walls), "min_wall_s": min(walls),
                        "max_wall_s": max(walls),
                        "median_llvm_ir_ms": statistics.median(s["milliseconds"].get("llvm_ir", 0) for s in ok),
                        "median_object_ms": statistics.median(
                            s["milliseconds"].get("object_generation", 0) for s in ok),
                        "ir_bytes": ok[0].get("ir_bytes"), "run_correct": all(s["run_correct"] for s in ok)}
                if entry["exit_kind"] in FAILED and not args.no_skip:
                    failed_at = entry["exit_kind"]
                save()
    print(f"results: {output}")


if __name__ == "__main__":
    main()
