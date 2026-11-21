"""H1.5 sanitizer checks (docs/architecture/debug-sanitizers.md step 5, Notes `### H1.5 slices`).

  test_sanitizers.py CRUXC WORK

Slice 5a (Windows, `--sanitize=address`):
  - D84 / D511: CRUX_INTERNAL_RUNTIME_FAULT=heap-overflow makes ASan report heap-buffer-overflow
    naming the Crux allocation site file:line (`--debug=lines`); without it the program runs clean.
  - D510 (security): the ASan DLL is published beside the exe; a fake DLL of that name in a PATH
    directory is never loaded (the exe still runs and still reports through the real runtime).
    A deleted copy makes the next build a miss that restores it.
  - D509: the sanitized build has its own cache slot; rebuilding the same set is a hit; the plain
    build of the same source imports no ASan symbol.
  - D508: thread / fuzzer sets are E0816, an unknown set E0005, `check --sanitize` E0005.
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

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


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, work = sys.argv[1], Path(sys.argv[2])
    if os.name != "nt":
        print("test_sanitizers: slice 5a is Windows only (Linux = slice 5b)")
        return 0
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    source, cache, out = work / "overflow.cx", work / "cache", work / "out"
    source.write_text(SOURCE, encoding="utf-8")
    exe, timing = out / "o.exe", work / "timing.json"
    f = Failures()

    def build(*flags: str) -> bool:
        result = cruxc_run(cruxc, "build", str(source), "-o", str(exe), "--cache-root", str(cache),
                           "--timings", str(timing), "--format", "json", *flags)
        f.check(result.returncode == 0, f"build {flags}: {result.stdout}{result.stderr}")
        return json.loads(timing.read_text())["cache_hit"] if result.returncode == 0 else False

    def run(env_extra: dict | None = None) -> subprocess.CompletedProcess:
        return subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                              env=os.environ | (env_extra or {}))

    asan = ("--sanitize=address", "--debug=lines")
    # D509: plain build first; the sanitized one is a miss in its own slot.
    build("--debug=lines")
    f.check(b"__asan_report" not in exe.read_bytes(), "plain build imports ASan")
    slots_plain = {p.name for p in (cache / "cache").iterdir()}
    f.check(not build(*asan), "sanitized build after a plain one must miss")
    slots = {p.name for p in (cache / "cache").iterdir()}
    f.check(len(slots - slots_plain) == 1, f"sanitized build has its own slot: {slots_plain} -> {slots}")
    f.check(b"__asan_report" in exe.read_bytes(), "sanitized build imports no ASan check")
    f.check((out / DLL).is_file(), "ASan DLL not published beside the executable")
    f.check(build(*asan), "unchanged sanitized rebuild must hit")
    # D84 / D511: clean run, then the planted heap overflow names the Crux line.
    clean = run()
    f.check(clean.returncode == 0, f"sanitized program: exit {clean.returncode}: {clean.stderr[-2000:]}")
    fault = run({"CRUX_INTERNAL_RUNTIME_FAULT": "heap-overflow"})
    f.check(fault.returncode != 0, "heap-overflow fault did not fail the program")
    f.check("AddressSanitizer: heap-buffer-overflow" in fault.stderr, f"no ASan report: {fault.stderr[-2000:]}")
    f.check(f"overflow.cx:{ALLOC_LINE}" in fault.stderr, f"report names no Crux file:line: {fault.stderr[-2000:]}")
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
    # D508: sets that do not build here, and check.
    for flag, code in (("--sanitize=thread", "E0816"), ("--sanitize=fuzzer", "E0816"),
                       ("--sanitize=address,fuzzer", "E0816"), ("--sanitize=memory", "E0005"),
                       ("--sanitize=", "E0005")):
        result = cruxc_run(cruxc, "build", str(source), "-o", str(work / "x.exe"), "--cache-root", str(cache),
                           "--format", "json", flag)
        f.check(result.returncode != 0 and codes(result) == [code], f"{flag}: want {code}: {result.stdout}")
    result = cruxc_run(cruxc, "check", str(source), "--format", "json", "--sanitize=address")
    f.check(result.returncode != 0 and codes(result) == ["E0005"], f"check --sanitize: {result.stdout}")
    if f.count == 0:
        print("sanitize-address: report names Crux line, PATH DLL ignored, slot + hit, errors ok")
    return f.count


if __name__ == "__main__":
    sys.exit(main())
