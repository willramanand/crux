"""Reproducible fixed-input native kernels; correctness and retained work gate timing."""
import argparse
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import random
import re
import shutil
import statistics
import subprocess
import threading
import time

ROOT = Path(__file__).resolve().parents[1]


def execute(command, cwd, env, timeout=120):
    run = subprocess.run(list(map(str, command)), cwd=cwd, env=env, capture_output=True,
                         text=True, encoding="utf-8", errors="replace", timeout=timeout)
    if run.returncode:
        raise RuntimeError(f"{command}: exit {run.returncode}\n{run.stdout}\n{run.stderr}")
    return run.stdout


def cache_values(build):
    return {line.split(":", 1)[0]: line.split("=", 1)[1]
            for line in (build / "CMakeCache.txt").read_text().splitlines()
            if line and not line.startswith(("#", "//")) and ":" in line and "=" in line}


def mix(value):
    value ^= (value << 13) & 0xffffffff
    value ^= value >> 17
    return value ^ ((value << 5) & 0xffffffff)


def apply(columns, value):
    result = 0
    for bit in range(32):
        if value & (1 << bit):
            result ^= columns[bit]
    return result


def hash_reference(count):
    # Independent GF(2) jump-ahead oracle, checked against direct iteration first.
    columns = [mix(1 << bit) for bit in range(32)]
    value = 0x12345678
    for n in range(33):
        slow = 0x12345678
        for _ in range(n):
            slow = mix(slow)
        fast, power, remaining = value, columns, n
        while remaining:
            if remaining & 1:
                fast = apply(power, fast)
            power = [apply(power, item) for item in power]
            remaining >>= 1
        assert slow == fast
    while count:
        if count & 1:
            value = apply(columns, value)
        columns = [apply(columns, item) for item in columns]
        count >>= 1
    return value


def particle_reference(count):
    x, y, vx, vy = .25, -.5, .125, -.0625
    for _ in range(count):
        vx = (vx + .00001) * .999999
        vy = (vy - .00002) * .999998
        x = x + vx
        y = y + vy
    return x + y + vx + vy


def sources(kind, count):
    expected = hash_reference(count) if kind == "hash" else particle_reference(count)
    crn = "module runtime_bench;\n"
    c = "#include <stdint.h>\n#include <stdlib.h>\n"
    c += "static uint32_t advance(uint32_t i){\n#ifdef CHECKED\nuint32_t next;if(__builtin_add_overflow(i,1u,&next))abort();return next;\n#else\nreturn i+1u;\n#endif\n}\n"
    rust = "fn advance(i:u32)->u32 { if cfg!(checked) { i.checked_add(1).unwrap() } else { i.wrapping_add(1) } }\n"
    if kind == "hash":
        crn += "noinline fn kernel(n:u32):u32{var x:u32=0x12345678;for(var i:u32=0;i<n;i+=1){x^=x<<13;x^=x>>17;x^=x<<5;}return x;}\n"
        c += "__attribute__((noinline)) static uint32_t kernel(uint32_t n){uint32_t x=0x12345678;for(uint32_t i=0;i<n;i=advance(i)){x^=x<<13;x^=x>>17;x^=x<<5;}return x;}\n"
        rust += "#[inline(never)] fn kernel(n:u32)->u32 { let mut x:u32=0x12345678;let mut i=0;while i<n{x^=x<<13;x^=x>>17;x^=x<<5;i=advance(i);}x}\n"
        literal = str(expected)
    else:
        crn += "struct Particle{x:f64;y:f64;vx:f64;vy:f64;}\nnoinline fn kernel(n:u32):f64{var p:Particle={x:0.25,y:-0.5,vx:0.125,vy:-0.0625};for(var i:u32=0;i<n;i+=1){p.vx=(p.vx+0.00001)*0.999999;p.vy=(p.vy-0.00002)*0.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;}return p.x+p.y+p.vx+p.vy;}\n"
        c += "struct Particle{double x,y,vx,vy;};\n__attribute__((noinline)) static double kernel(uint32_t n){struct Particle p={.25,-.5,.125,-.0625};for(uint32_t i=0;i<n;i=advance(i)){p.vx=(p.vx+.00001)*.999999;p.vy=(p.vy-.00002)*.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;}return p.x+p.y+p.vx+p.vy;}\n"
        rust += "#[repr(C)] struct Particle{x:f64,y:f64,vx:f64,vy:f64}\n#[inline(never)] fn kernel(n:u32)->f64{let mut p=Particle{x:0.25,y:-0.5,vx:0.125,vy:-0.0625};let mut i=0;while i<n{p.vx=(p.vx+0.00001)*0.999999;p.vy=(p.vy-0.00002)*0.999998;p.x=p.x+p.vx;p.y=p.y+p.vy;i=advance(i);}p.x+p.y+p.vx+p.vy}\n"
        literal = repr(expected)
    crn += f"fn main():i32{{if(kernel({count})=={literal}){{return 0;}}return 1;}}\n"
    c += f"int main(void){{return kernel({count}u)=={literal} ? 0 : 1;}}\n"
    rust += f"fn main(){{std::process::exit(if kernel({count})=={literal} {{0}} else {{1}});}}\n"
    return {"coval": crn, "c": c, "cpp": c, "rust": rust}, expected


def retained_kernel(objdump, obj, folder, env):
    assembly = execute([objdump, "-d", "--demangle", "--no-show-raw-insn", obj], folder, env)
    (folder / "assembly.txt").write_text(assembly, encoding="utf-8")
    blocks = re.split(r"(?m)^\s*[0-9a-f]+ <", assembly)
    kernels = [block for block in blocks if "kernel" in block.splitlines()[0]]
    if not kernels:
        raise RuntimeError(f"no inspectable kernel symbol: {obj}")
    backedges = []
    for block in kernels:
        for match in re.finditer(r"(?m)^\s*([0-9a-f]+):\s+j\w+\s+(?:0x)?([0-9a-f]+)\b", block):
            if int(match[2], 16) < int(match[1], 16):
                backedges.append(match[0].strip())
    if not backedges:
        raise RuntimeError(f"kernel contains no retained native loop: {obj}")
    sections=execute([objdump,"-h",obj],folder,env)
    text_bytes=sum(int(size,16) for name,size in re.findall(r"(?m)^\s*\d+\s+(\S+)\s+([0-9a-f]+)",sections) if name.startswith(".text"))
    return {"kernel_backedges": backedges, "kernel_assembly": kernels, "object_text_bytes":text_bytes,
            "assembly_sha256": hashlib.sha256(assembly.encode()).hexdigest()}


def memory_bytes(process):
    if os.name != "nt":
        try:
            status = Path(f"/proc/{process.pid}/status").read_text()
            return int(re.search(r"VmHWM:\s+(\d+)", status)[1]) * 1024
        except (OSError, TypeError):
            return 0
    class Counters(ctypes.Structure):
        _fields_ = [("cb", ctypes.c_ulong), ("faults", ctypes.c_ulong)] + [
            (name, ctypes.c_size_t) for name in ("peak", "working", "quota_peak_paged", "quota_paged",
                "quota_peak_nonpaged", "quota_nonpaged", "pagefile", "peak_pagefile")]
    counters = Counters()
    counters.cb = ctypes.sizeof(counters)
    function = ctypes.windll.psapi.GetProcessMemoryInfo
    function.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
    return counters.peak if function(int(process._handle), ctypes.byref(counters), counters.cb) else 0


def trial(binary, env):
    if os.name!="nt":
        import resource
        cpu_before=resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter_ns()
    process = subprocess.Popen([str(binary)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    stop, peaks = threading.Event(), []
    def sample():
        while not stop.is_set():
            peaks.append(memory_bytes(process))
            stop.wait(.005)
    thread = threading.Thread(target=sample)
    thread.start()
    try:
        _, error = process.communicate(timeout=30)
        elapsed = (time.perf_counter_ns() - start) / 1e6
        if process.returncode:
            raise RuntimeError(f"{binary}: incorrect result, exit {process.returncode}, {error!r}")
        measured={"wall_ms": elapsed, "sampled_peak_rss_bytes": max(peaks, default=0)}
        if os.name=="nt":
            from ctypes import wintypes
            times=[wintypes.FILETIME() for _ in range(4)]
            get_times=ctypes.windll.kernel32.GetProcessTimes
            get_times.argtypes=[ctypes.c_void_p,*([ctypes.c_void_p]*4)]
            if get_times(int(process._handle),*[ctypes.byref(item) for item in times]):
                values=[(item.dwHighDateTime<<32)|item.dwLowDateTime for item in times]
                measured.update(kernel_cpu_ms=values[2]/10000,user_cpu_ms=values[3]/10000)
            cycles=ctypes.c_ulonglong()
            get_cycles=ctypes.windll.kernel32.QueryProcessCycleTime
            get_cycles.argtypes=[ctypes.c_void_p,ctypes.POINTER(ctypes.c_ulonglong)]
            if get_cycles(int(process._handle),ctypes.byref(cycles)):measured["process_cycles"]=cycles.value
        else:
            cpu_after=resource.getrusage(resource.RUSAGE_CHILDREN)
            measured.update(user_cpu_ms=(cpu_after.ru_utime-cpu_before.ru_utime)*1000,kernel_cpu_ms=(cpu_after.ru_stime-cpu_before.ru_stime)*1000)
        return measured
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()
        stop.set()
        thread.join()


def summarize(trials):
    samples = [trial["wall_ms"] for trial in trials]
    median = statistics.median(samples)
    return {"median_ms": median, "min_ms": min(samples), "max_ms": max(samples),
            "regression_review_threshold_ms": max(samples),
            "p95_nearest_rank_ms": sorted(samples)[math.ceil(len(samples) * .95) - 1],
            "mad_ms": statistics.median(abs(sample - median) for sample in samples),
            "stdev_ms": statistics.stdev(samples) if len(samples) > 1 else None}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--baseline", type=Path, help="review median against a compatible baseline's observed maximum")
    parser.add_argument("--cpu", type=int, default=2, help="pin this benchmark and its child programs to one logical CPU")
    parser.add_argument("--workload", choices=("all","hash","particle"), default="all")
    parser.add_argument("--samples", type=int, default=7)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--hash-iterations", type=int, default=200_000_000)
    parser.add_argument("--particle-iterations", type=int, default=150_000_000)
    args = parser.parse_args()
    if not 3 <= args.samples <= 31 or not 0 <= args.warmup <= 5:
        parser.error("samples must be 3..31; warmup 0..5")
    if not all(1 <= count <= 1_000_000_000 for count in (args.hash_iterations, args.particle_iterations)):
        parser.error("iteration counts must be 1..1000000000")
    compiler, work = args.compiler.resolve(), args.work.resolve()
    if os.name == "nt":
        kernel=ctypes.windll.kernel32
        kernel.GetCurrentProcess.restype=ctypes.c_void_p
        kernel.SetProcessAffinityMask.argtypes=[ctypes.c_void_p,ctypes.c_size_t]
        if args.cpu < 0 or not kernel.SetProcessAffinityMask(kernel.GetCurrentProcess(),1 << args.cpu):
            raise RuntimeError("requested benchmark CPU is unavailable")
    else:
        os.sched_setaffinity(0,{args.cpu})
    work.mkdir(parents=True, exist_ok=True)
    cache = cache_values(compiler.parent)
    env = dict(os.environ)
    for variable in ("INCLUDE", "LIB"):
        if cache.get("COVAL_HOST_" + variable):
            env[variable] = cache["COVAL_HOST_" + variable]
    clang = Path(cache["COVAL_CLANG"])
    cpp = clang.with_name("clang++.exe" if os.name == "nt" else "clang++-23")
    objdump = clang.with_name("llvm-objdump.exe" if os.name == "nt" else "llvm-objdump-23")
    rust = shutil.which("rustc")
    if not rust:
        candidate = Path.home() / ".cargo/bin" / ("rustc.exe" if os.name == "nt" else "rustc")
        rust = str(candidate) if candidate.is_file() else None
    capabilities = json.loads(execute([compiler, "capabilities", "--format", "json"], work, env))
    tools = {"clang": execute([clang, "--version"], work, env),
             "rust": execute([rust, "--version", "--verbose"], work, env) if rust else None}
    selected_lld=cache.get("COVAL_SELECTED_LLD")
    tools["linker"]=execute([selected_lld or clang.with_name("lld-link.exe"),"--version"],work,env) if selected_lld or os.name=="nt" else "system default"
    result = {"schema_version": "0.1", "compiler": capabilities,
              "started_utc": datetime.now(timezone.utc).isoformat(),
              "compiler_sha256": hashlib.sha256(compiler.read_bytes()).hexdigest(),
              "host": platform.platform(), "processor": platform.processor(), "logical_cpus": os.cpu_count(),
              "tools": tools, "cpu_isa": "generic x86-64/SSE2", "optimization": "O2; LTO off; no fast-math/FMA contraction",
              "toolchain_environment": {key:env.get(key) for key in ("INCLUDE","LIB")},
              "method": "fixed inputs, full output oracle, object disassembly must retain kernel backedge; process-inclusive wall time; randomized paired order",
              "memory_method": "5ms sampling of process peak working set (Windows) / VmHWM (Linux); sampled lower bound",
              "explicit_workload_allocations": 0, "allocator": "no explicit heap operations; compiler/CRT startup costs remain",
              "samples": args.samples, "warmup": args.warmup, "schedule_seed": 1729,
              "unavailable": [] if rust else ["Rust compiler"], "workloads": {}}
    result["harness_sha256"]=hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    result["toolchain_environment"]={name:cache.get("COVAL_HOST_"+name,"") for name in ("INCLUDE","LIB")}
    if os.name == "nt":
        import winreg
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as cpu:
            result["cpu_model"] = winreg.QueryValueEx(cpu, "ProcessorNameString")[0].strip()
    else:
        cpuinfo=Path("/proc/cpuinfo").read_text()
        result["cpu_model"]=re.search(r"(?m)^model name\s*:\s*(.+)",cpuinfo)[1]
        result["load_average_start"]=os.getloadavg()
    result["affinity"] = [args.cpu]
    rng = random.Random(1729)
    for kind, count in (("hash", args.hash_iterations), ("particle", args.particle_iterations)):
        if args.workload not in ("all",kind):continue
        print(f"Preparing {kind} ({count} iterations)", flush=True)
        texts, expected = sources(kind, count)
        data = {"iterations": count, "expected": expected, "variants": {}}
        for language in ("coval", "c", "cpp", "rust"):
            if language == "rust" and not rust:
                continue
            modes=[(True,False)] if language=="coval" else [(False,False),(True,False)]
            if language=="rust" and os.name=="nt":modes += [(False,True),(True,True)]
            for checked,static_crt in modes:
                name = language + ("_checked" if checked else "_ordinary") + ("_static_crt" if static_crt else "")
                folder = work / kind / name
                folder.mkdir(parents=True, exist_ok=True)
                source = folder / ("main." + {"coval": "crn", "c": "c", "cpp": "cpp", "rust": "rs"}[language])
                source.write_text(texts[language], encoding="utf-8")
                binary = folder / ("program.exe" if os.name == "nt" else "program")
                obj = folder / "kernel.o"
                commands = []
                if language == "coval":
                    commands.append([compiler, "build", source, "-o", binary, "--release", "--format", "json"])
                elif language in ("c", "cpp"):
                    driver = clang if language == "c" else cpp
                    commands += [[driver, "-O2", "-march=x86-64", "-ffp-contract=off", "-fno-lto", "-ffunction-sections", "-fdata-sections", *(["-DCHECKED"] if checked else []), "-c", source, "-o", obj],
                                 [driver, obj, "-o", binary, *(["-fuse-ld=lld","-Wl,/OPT:REF"] if os.name == "nt" else ["-Wl,--gc-sections",*(["--ld-path="+selected_lld] if selected_lld else [])])]]
                else:
                    commands.append([rust, source, "--crate-name", "runtime_bench", "--edition", "2024", "--emit", f"obj={obj},link={binary}",
                                     "-C", "opt-level=2", "-C", "target-cpu=x86-64", "-C", "codegen-units=1", "-C", "lto=off", "-C", "panic=abort",
                                     "-C", "overflow-checks=" + ("on" if checked else "off"), *(["--cfg", "checked"] if checked else []),
                                     *(["-C", "target-feature=+crt-static"] if static_crt else []),
                                     *(["-C", "linker=" + str(clang.with_name("lld-link.exe"))] if os.name == "nt" else (["-C","linker="+str(clang),"-C","link-arg=--ld-path="+selected_lld] if selected_lld else []))])
                logs = [execute(command, work, env) for command in commands]
                if language == "coval":
                    metadata = next(path for path in (work / ".coval/compiler/cache").glob("*/metadata.json") if json.loads(path.read_text())["output"] == str(binary))
                    shutil.copyfile(metadata.parent / "module.o", obj)
                evidence = retained_kernel(objdump, obj, folder, env)
                execute([binary], work, env)
                data["variants"][name] = {"commands": [list(map(str, command)) for command in commands], "build_stdout": logs,
                    "safety_semantics":"checked arithmetic" if checked else "ordinary optimized baseline on valid inputs",
                    "crt":"static" if os.name=="nt" and (language!="rust" or static_crt) else "platform/compiler default",
                    "binary": str(binary), "binary_bytes": binary.stat().st_size, "object_bytes": obj.stat().st_size,
                    "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(), "source_sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
                    "work_evidence": evidence, "correctness": "passed", "trials": []}
                reader=clang.with_name("llvm-readobj.exe" if os.name=="nt" else "llvm-readobj-23")
                if reader.is_file():
                    libraries=execute([reader,"--coff-imports" if os.name=="nt" else "--needed-libs",binary],folder,env)
                    data["variants"][name]["runtime_libraries"]=re.findall(r"(?mi)^\s*Name: (\S+\.dll)",libraries) if os.name=="nt" else libraries
        names = list(data["variants"])
        for round_index in range(args.warmup + args.samples):
            order = names[:]
            rng.shuffle(order)
            for name in order:
                measured = trial(Path(data["variants"][name]["binary"]), env)
                if round_index >= args.warmup:
                    data["variants"][name]["trials"].append(measured)
        for variant in data["variants"].values():
            variant["summary"] = summarize(variant["trials"])
            variant["summary"]["iterations_per_second"]=count*1000/variant["summary"]["median_ms"]
        coval = data["variants"]["coval_checked"]["summary"]["median_ms"]
        data["coval_over_baseline_median_ratios"] = {name: coval / variant["summary"]["median_ms"] for name, variant in data["variants"].items() if name != "coval_checked"}
        if args.baseline:
            baseline=json.loads(args.baseline.read_text())
            if any(baseline.get(key) != result.get(key) for key in ("cpu_model", "host", "cpu_isa", "affinity", "optimization")) or baseline["workloads"][kind]["iterations"] != count:
                raise RuntimeError("baseline hardware/settings/work count differ")
            data["baseline_review"]={}
            for name,variant in data["variants"].items():
                historical=baseline["workloads"][kind]["variants"].get(name)
                if historical:
                    limit=historical["summary"]["max_ms"]
                    data["baseline_review"][name]={"observed_limit_ms":limit,"status":"needs_repeat" if variant["summary"]["median_ms"]>limit else "within_observed_band"}
        result["workloads"][kind] = data
        result["updated_utc"]=datetime.now(timezone.utc).isoformat()
        (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        print(kind, {name: round(variant["summary"]["median_ms"], 3) for name, variant in data["variants"].items()}, flush=True)


if __name__ == "__main__":
    main()
