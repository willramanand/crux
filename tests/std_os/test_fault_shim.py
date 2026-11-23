"""R6a.2b fault injection for the std OS layer: std::io::write_all over a write that is always short
(and, on Linux, fails EINTR every other call) still delivers every byte, in order, O0 + O2.

Usage: python -I tests/std_os/test_fault_shim.py <cruxc> <work_dir>

tests/std_os/fault_shim.c replaces the backend's write call (Windows WriteFile import slot, Linux
write(2) by static interposition) once the program calls fault_install(); it
reaches the link line through the test-only vendor fixture (CRUX_INTERNAL_VENDOR_LINKS / _ROOT),
as in tests/interop_twins. The program also reads the shim's counters, so a link that silently
used the real call fails.
"""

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
SIZE = 1000
failures = []

PROGRAM = """module app;
import std::io;

extern C fn fault_install();
extern C fn fault_calls(): c_int;
extern C fn fault_eintr(): c_int;

fn main(): i32 {
    unsafe {
        fault_install();
    }
    var data: u8[1000] = [0; 1000];
    for (var i: usize = 0; i < 1000; i += 1) {
        data[i] = 'a' as u8 + (i % 26) as u8;
    }
    var out = io::stdout();
    match io::write_all(&mut out, &data) {
        ok() => {},
        err(e) => {
            return 1;
        },
    }
    var calls: c_int = 0;
    var eintr: c_int = 0;
    unsafe {
        calls = fault_calls();
        eintr = fault_eintr();
    }
    // 1000 bytes in 7-byte writes = 143 calls (+ one EINTR failure each on Linux).
    if (calls - eintr < 143) {
        return 2;
    }
    if (eintr != 0 && eintr != calls / 2) {
        return 3;
    }
    return 0;
}
"""


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print("     " + detail[-2000:].replace("\n", "\n     "))
    return condition


def main():
    if sys.platform not in ("win32", "linux"):
        print("skip: fault shim covers Windows and Linux only")
        return 0
    cruxc, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    (work / "main.cx").write_text(PROGRAM, encoding="utf-8")
    lib = work / "vendor" / "faultshim"
    lib.mkdir(parents=True)
    subprocess.run([clang, "-O2", "-c", str(HERE / "fault_shim.c"), "-o", str(work / "fault_shim.o")],
                   check=True)
    subprocess.run([ar, "rcs", str(lib / "faultshim-1.0.a"), str(work / "fault_shim.o")], check=True)
    (lib / "ARCHIVES").write_text("faultshim-1.0.a\n", encoding="utf-8")
    (lib / "DEPS").write_text("", encoding="utf-8")
    (lib / "NOTICE.txt").write_text("test fault shim\n", encoding="utf-8")
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=faultshim"
    want = bytes(ord("a") + i % 26 for i in range(SIZE))
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"fault-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=work, env=env)
        if not expect(f"{level} builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe)], capture_output=True, timeout=60)
        expect(f"{level} write_all loops over short writes (exit 0, else failing check)",
               ran.returncode == 0, f"exit {ran.returncode} stderr {ran.stderr!r}")
        expect(f"{level} every byte arrives in order", ran.stdout == want,
               f"{len(ran.stdout)} bytes: {ran.stdout[:80]!r}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all fault-shim checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
