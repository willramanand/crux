"""AWS-LC asm vs no-asm A/B (vendored-c.md step 4 slice 3b, D-C25). Dev tool, not a ctest.

Usage: python -I tests/vendor/aws_lc_bench.py <no_asm_out> <asm_out> <work_dir> [rounds] [scale]

<..._out> = `vendor_c.py build aws-lc --out DIR [--no-asm]` output dirs. Links tests/vendor/aws_lc_bench.c
against each, then runs rounds interleaved A B A B ... (process CPU time per op, so a busy shared host
inflates both sides alike; check host load before and run under scripts/host_lease.py). Prints per
metric the median ns/op of each side, median B/A ratio over the paired rounds, and the A/A noise
(median |A_i / A_(i+1) - 1| over consecutive no-asm rounds). [scale] omitted -> calibrated so the
shortest metric sample is >= 200 ms CPU; any sample < 100 ms CPU is refused (Windows 15.6 ms ticks).
"""
import statistics
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent.parent / "scripts"))
import vendor_c  # noqa: E402


def link(clang, env, out, exe, windows):
    archive = next(Path(out).glob("aws-lc-[0-9]*.a"))
    libs = ["-lws2_32", "-ladvapi32"] if windows else ["-lpthread"]
    run = subprocess.run([clang, "-O2", "-I", str(Path(out) / "include"), str(HERE / "aws_lc_bench.c"),
                          str(archive), *libs, "-o", str(exe)], capture_output=True, text=True, env=env)
    if run.returncode != 0:
        raise vendor_c.Refused(f"bench link failed for {out}:\n{run.stderr[-3000:]}")


def run_once(exe, scale):
    run = subprocess.run([str(exe), str(scale)], capture_output=True, text=True, timeout=600)
    if run.returncode != 0:
        raise vendor_c.Refused(f"{exe} rc {run.returncode}: {run.stderr}")
    sample = {}
    for line in run.stdout.splitlines():
        name, ns, ms = line.split()
        sample[name] = (float(ns), float(ms))
    return sample


# Windows process CPU time ticks at 15.6 ms: a sample under MIN_MS is mostly quantisation noise.
TARGET_MS = 200.0
MIN_MS = 100.0


def calibrate(exe):
    """Smallest scale whose shortest metric sample reaches TARGET_MS (from one scale-1 probe)."""
    shortest = min(ms for _, ms in run_once(exe, 1).values())
    return max(1, int(TARGET_MS / max(shortest, 1.0)) + 1)


def check_samples(samples):
    for side, rows in samples.items():
        for row in rows:
            for name, (_, ms) in row.items():
                if ms < MIN_MS:
                    raise vendor_c.Refused(f"{side} {name}: sample {ms:.1f} ms CPU < {MIN_MS:.0f} ms "
                                           "(timer resolution); raise [scale]")


def main():
    no_asm, asm, work = sys.argv[1], sys.argv[2], Path(sys.argv[3])
    rounds = int(sys.argv[4]) if len(sys.argv) > 4 else 7
    scale = int(sys.argv[5]) if len(sys.argv) > 5 else None
    work.mkdir(parents=True, exist_ok=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    windows = sys.platform == "win32"
    exes = {}
    for side, out in (("noasm", no_asm), ("asm", asm)):
        exes[side] = work / (f"bench-{side}.exe" if windows else f"bench-{side}")
        link(clang, env, out, exes[side], windows)
    samples = {"noasm": [], "asm": []}
    run_once(exes["noasm"], 1)  # warm-up (page cache, CPU clocks)
    if scale is None:
        # The asm side is the faster one: calibrate on it so every sample clears TARGET_MS.
        scale = calibrate(exes["asm"])
    print(f"scale {scale}")
    for _ in range(rounds):
        for side in ("noasm", "asm"):
            samples[side].append(run_once(exes[side], scale))
    check_samples(samples)
    print(f"{'metric':<22} {'no-asm ns':>12} {'asm ns':>12} {'asm/no-asm':>11} {'A/A noise':>10}")
    for name in samples["noasm"][0]:
        a = [s[name][0] for s in samples["noasm"]]
        b = [s[name][0] for s in samples["asm"]]
        ratio = statistics.median(y / x for x, y in zip(a, b))
        noise = statistics.median(abs(a[i] / a[i + 1] - 1) for i in range(len(a) - 1)) if len(a) > 1 else 0
        print(f"{name:<22} {statistics.median(a):>12.1f} {statistics.median(b):>12.1f} {ratio:>11.3f} "
              f"{noise * 100:>9.1f}%")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except vendor_c.Refused as error:
        print(f"aws_lc_bench: error: {error}", file=sys.stderr)
        sys.exit(1)
