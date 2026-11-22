"""H1.5 slice 5d: fuzzer passes + D83 shim (docs/architecture/debug-sanitizers.md Notes
`### H1.5 slices`).

  test_fuzzer.py CRUXC WORK

For each fuzzer set this compiler builds (`cruxc capabilities` `sanitizers`; Windows: only
`address,fuzzer`, D516):
  - D83: `--fuzz-target=parse` defines `LLVMFuzzerTestOneInput` in the entry CGU object (no Crux
    `main` entry; libFuzzer brings `main`); the program runs libFuzzer for `-runs=N` and exits 0.
  - D81: the CGU objects carry SanitizerCoverage (`__sancov_` counters / PC table sections).
  - The shim passes libFuzzer's bytes as the Slice<u8>: replaying the planted input `FUZ` hits
    the P0001 overflow the target hides behind it (finding: non-zero exit, P0001 named).
  - D516: the target is part of the set's key: rebuild = hit, another target = miss.
  - D517: a two-module program (two CGU objects) built with `address` and each fuzzer set links and
    runs (the `.init_array` slots keep the sanitizer ctors' comdat).
  - Errors: no --fuzz-target / --fuzz-target without a fuzzer set / unknown or wrongly typed
    target = E0005; Windows plain `fuzzer` = E0816.
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

WINDOWS = os.name == "nt"
RUNS = 2000
SOURCE = """module demo::fuzz;

fn parse(data: Slice<u8>) {
    if (data.len() > 2) {
        if (data[0] == 70) {
            if (data[1] == 85) {
                if (data[2] == 90) {
                    var n: u8 = 255;
                    n += data[0];
                }
            }
        }
    }
}

fn other(data: Slice<u8>) {
    discard data.len();
}

fn wrong(data: Slice<u8>): i32 {
    return 0;
}

fn generic<T>(data: Slice<u8>) {
    discard data.len();
}

fn main(): i32 {
    return 0;
}
"""


MULTI_MAIN = """module multi;

import helper;

fn parse(data: Slice<u8>) {
    discard data.len();
    discard helper::value();
}

fn main(): i32 {
    return helper::value() - 7;
}
"""
MULTI_HELPER = """module helper;

pub fn value(): i32 {
    return 7;
}
"""


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, work = sys.argv[1], Path(sys.argv[2])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    source, cache, timing = work / "fuzz.cx", work / "cache", work / "timing.json"
    source.write_text(SOURCE, encoding="utf-8")
    suffix = ".exe" if WINDOWS else ""
    failures = []

    def check(ok: bool, message: str) -> None:
        if not ok:
            failures.append(message)
            print("FAIL:", message, file=sys.stderr)

    def cruxc_run(*args: str) -> subprocess.CompletedProcess:
        return subprocess.run([cruxc, *args], capture_output=True, text=True, timeout=300)

    def build(*flags: str, output: Path) -> subprocess.CompletedProcess:
        return cruxc_run("build", str(source), "-o", str(output), "--cache-root", str(cache),
                         "--timings", str(timing), "--format", "json", *flags)

    def codes(result: subprocess.CompletedProcess) -> list[str]:
        try:
            return [d["code"] for d in json.loads(result.stdout)["diagnostics"]]
        except (ValueError, KeyError):
            return []

    caps = json.loads(cruxc_run("capabilities", "--format", "json").stdout)
    sets = [s for s in caps["sanitizers"] if "fuzzer" in s]
    check(bool(sets) or not caps["sanitizers"], f"ASan builds but no fuzzer set: {caps['sanitizers']}")
    check(not WINDOWS or "fuzzer" not in sets, "Windows lists plain fuzzer (does not link, D516)")
    for fuzz_set in sets:
        exe = work / f"{fuzz_set.replace(',', '-')}{suffix}"
        flags = (f"--sanitize={fuzz_set}", "--fuzz-target=parse", "--debug=lines")
        store = cache / "objects"  # CGU objects only (the slot also holds panic.o)
        before = set(store.rglob("*.o")) if store.exists() else set()
        result = build(*flags, output=exe)
        check(result.returncode == 0, f"{fuzz_set}: build failed: {result.stdout}{result.stderr}")
        if result.returncode != 0:
            continue
        objects = {p: p.read_bytes() for p in set(store.rglob("*.o")) - before}
        check(any(b"LLVMFuzzerTestOneInput" in b for b in objects.values()),
              f"{fuzz_set}: no CGU object defines the D83 shim")
        check(all(b"sancov" in b for b in objects.values()),
              f"{fuzz_set}: CGU objects without SanitizerCoverage: {sorted(p.name for p in objects)}")
        check(json.loads(timing.read_text())["cache_hit"] is False, f"{fuzz_set}: first build hit")
        check(build(*flags, output=exe).returncode == 0 and json.loads(timing.read_text())["cache_hit"],
              f"{fuzz_set}: unchanged rebuild must hit")
        corpus = work / f"corpus-{fuzz_set.replace(',', '-')}"
        corpus.mkdir()
        ran = subprocess.run([str(exe), f"-runs={RUNS}", "-seed=1", str(corpus)], capture_output=True,
                             text=True, timeout=300, cwd=work)
        check(ran.returncode == 0 and f"Done {RUNS} runs" in ran.stderr,
              f"{fuzz_set}: libFuzzer -runs={RUNS}: exit {ran.returncode}: {ran.stderr[-2000:]}")
        check("inline 8-bit counters" in ran.stderr, f"{fuzz_set}: libFuzzer saw no coverage counters")
        planted = work / "planted"
        planted.write_bytes(b"FUZ")
        found = subprocess.run([str(exe), str(planted)], capture_output=True, text=True, timeout=120,
                               cwd=work)
        check(found.returncode != 0 and "P0001" in found.stderr and "fuzz.cx:9" in found.stderr,
              f"{fuzz_set}: planted input not a P0001 finding: exit {found.returncode}: {found.stderr[-2000:]}")
        clean = work / "clean"
        clean.write_bytes(b"FUX")
        check(subprocess.run([str(exe), str(clean)], capture_output=True, timeout=120, cwd=work).returncode == 0,
              f"{fuzz_set}: a clean input failed")
        other = build(f"--sanitize={fuzz_set}", "--fuzz-target=other", "--debug=lines", output=exe)
        check(other.returncode == 0 and not json.loads(timing.read_text())["cache_hit"],
              f"{fuzz_set}: another target must miss: {other.stdout}")
    # D517: two modules = two CGU objects, each with its own sanitizer module ctor in a same-named
    # comdat; the `.init_array` slots must sit in that comdat or the second object's slot points
    # into a discarded section (Linux link error). Plain `address` and every fuzzer set.
    multi = work / "multi"
    multi.mkdir()
    (multi / "multi.cx").write_text(MULTI_MAIN, encoding="utf-8")
    (multi / "helper.cx").write_text(MULTI_HELPER, encoding="utf-8")
    for multi_set in (["address"] if "address" in caps["sanitizers"] else []) + sets:
        fuzzing = "fuzzer" in multi_set
        exe = work / f"multi-{multi_set.replace(',', '-')}{suffix}"
        flags = [f"--sanitize={multi_set}", "--debug=lines"] + (["--fuzz-target=parse"] if fuzzing else [])
        result = cruxc_run("build", str(multi / "multi.cx"), "-o", str(exe), "--cache-root", str(cache / "multi"),
                           "--format", "json", *flags)
        check(result.returncode == 0, f"two modules, {multi_set}: build failed: {result.stdout}{result.stderr}")
        if result.returncode != 0:
            continue
        ran = subprocess.run([str(exe), "-runs=50", "-seed=1"] if fuzzing else [str(exe)],
                             capture_output=True, text=True, timeout=300, cwd=work)
        check(ran.returncode == 0, f"two modules, {multi_set}: run exit {ran.returncode}: {ran.stderr[-2000:]}")
        check(not fuzzing or "inline 8-bit counters" in ran.stderr,
              f"two modules, {multi_set}: libFuzzer saw no coverage counters")
    probe = sets[0] if sets else "address,fuzzer"
    out = work / f"x{suffix}"
    for flags, code in (((f"--sanitize={probe}",), "E0005"),
                        (("--fuzz-target=parse",), "E0005"),
                        ((f"--sanitize={probe}", "--fuzz-target=missing"), "E0005"),
                        ((f"--sanitize={probe}", "--fuzz-target=wrong"), "E0005"),
                        ((f"--sanitize={probe}", "--fuzz-target=main"), "E0005"),
                        ((f"--sanitize={probe}", "--fuzz-target=generic"), "E0005"),
                        ((f"--sanitize={probe}", "--fuzz-target="), "E0005")):
        if not sets and len(flags) == 2:
            continue  # no fuzzer set here: E0816 comes first
        result = build(*flags, output=out)
        check(result.returncode != 0 and codes(result) == [code], f"{flags}: want {code}: {result.stdout}")
    if WINDOWS:
        result = build("--sanitize=fuzzer", "--fuzz-target=parse", output=out)
        check(codes(result) == ["E0816"], f"Windows plain fuzzer: want E0816: {result.stdout}")
    if not failures:
        print(f"sanitize-fuzzer: {sets}: shim linked, sancov, libFuzzer ran {RUNS}, planted P0001 found, "
              "key per target, errors ok")
    return len(failures)


if __name__ == "__main__":
    sys.exit(main())
