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
import re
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
FS_FILE_BYTES = 1000  # f.txt in FS_PROGRAM (its u8[1000] arrays)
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
        data[i] = b'a' + (i % 26) as u8;
    }
    var out = io::stdout();
    match io::write_all(&mut out, &data) {
        ok() => {},
        err(e) => {
            return 1;
        },
    }
    // R6a.4e: the println handler's flush loops over the same short writes.
    let n: i32 = -12345;
    match io::println($"{n} printed tail") {
        ok() => {},
        err(e) => {
            return 4;
        },
    }
    // R6a.4e slice 2: a BufWriter flush (explicit, then on drop) loops the same way.
    var buffered = io::BufWriter.new(io::stdout());
    match io::write_str(&mut buffered, "buffered ") {
        ok() => {},
        err(e) => {
            return 5;
        },
    }
    match buffered.flush() {
        ok() => {},
        err(e) => {
            return 6;
        },
    }
    match buffered.write_str("dropped tail\\n") {
        ok() => {},
        err(e) => {
            return 7;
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


# R6a.4b: std::fs over the same shim. Reads are capped at 7 bytes (read_file must loop to end of
# file, never return a short read); write_atomic whose writes start failing "disk full" mid-file
# must fail storage_full, keep the old file and remove its temporary file (the harness lists the
# directory afterwards).
FS_PROGRAM = """module app;
import std::io;
import std::fs;
import std::collection::ArrayList;
import std::collection;
import std::memory::AllocRef;
import std::path::PathView;

extern C fn fault_install();
extern C fn fault_install_reads();
extern C fn fault_fail_writes_after(n: c_int);
extern C fn fault_fail_reads_after(n: c_int);
extern C fn fault_read_calls(): c_int;
extern C fn fault_failed(): c_int;

fn same(list: &ArrayList<u8>, want: Slice<u8>): bool {
    let got = list.as_slice();
    if (got.len() != want.len()) {
        return false;
    }
    for (var i: usize = 0; i < got.len(); i += 1) {
        if (got[i] != want[i]) {
            return false;
        }
    }
    return true;
}

fn run(): i32 fails io::Error {
    unsafe {
        fault_install();
        fault_install_reads();
    }
    let path = PathView.new("f.txt");
    var first: u8[1000] = [0; 1000];
    var second: u8[1000] = [0; 1000];
    for (var i: usize = 0; i < 1000; i += 1) {
        first[i] = (i % 251) as u8;
        second[i] = b'a' + (i % 26) as u8;
    }
    try fs::write_file(path, &first);
    let back = try fs::read_file(path, AllocRef.heap());
    if (!same(&back, &first)) {
        return ok(1);
    }
    var reads: c_int = 0;
    unsafe {
        reads = fault_read_calls();
    }
    // 1000 bytes in 7-byte reads = 143 calls + the end-of-file read.
    if (reads < 144) {
        return ok(2);
    }
    unsafe {
        fault_fail_writes_after(3);
    }
    match fs::write_atomic(path, &second) {
        ok() => {
            return ok(3);
        },
        err(e) => {
            match (e.kind) {
                .storage_full => {},
                _ => {
                    return ok(4);
                },
            }
        },
    }
    var failed: c_int = 0;
    unsafe {
        failed = fault_failed();
        fault_fail_writes_after(-1);
    }
    if (failed == 0) {
        return ok(5);
    }
    let kept = try fs::read_file(path, AllocRef.heap());
    if (!same(&kept, &first)) {
        return ok(6);
    }
    try fs::write_atomic(path, &second);
    let now = try fs::read_file(path, AllocRef.heap());
    if (!same(&now, &second)) {
        return ok(7);
    }
    // V-012: write_atomic_durable failing mid-write cleans up temp file and preserves target.
    unsafe {
        fault_fail_writes_after(3);
    }
    match fs::write_atomic_durable(path, &first) {
        ok() => {
            return ok(13);
        },
        err(e) => {
            match (e.kind) {
                .storage_full => {},
                _ => {
                    return ok(14);
                },
            }
        },
    }
    unsafe {
        fault_fail_writes_after(-1);
    }
    let kept_durable = try fs::read_file(path, AllocRef.heap());
    if (!same(&kept_durable, &second)) {
        return ok(15);
    }
    try fs::write_atomic_durable(path, &first);
    let now_durable = try fs::read_file(path, AllocRef.heap());
    if (!same(&now_durable, &first)) {
        return ok(16);
    }
    try fs::write_atomic(path, &second);
    let restored = try fs::read_file(path, AllocRef.heap());
    if (!same(&restored, &second)) {
        return ok(17);
    }
    // R6a.4d: a read failing mid-file (device error) fails read_file with device_error.
    unsafe {
        fault_fail_reads_after(3);
    }
    match fs::read_file(path, AllocRef.heap()) {
        ok(data) => {
            return ok(8);
        },
        err(e) => {
            match (e.kind) {
                .device_error => {},
                _ => {
                    return ok(9);
                },
            }
        },
    }
    unsafe {
        fault_fail_reads_after(-1);
    }
    // The harness checks the readable text of both errors (rule 9f).
    match fs::read_file("missing", AllocRef.heap()) {
        ok(data) => {
            return ok(10);
        },
        err(e) => {
            match (e.kind) {
                .not_found => {},
                _ => {
                    return ok(10);
                },
            }
            try io::println($"{e}");
        },
    }
    let shown = io::Error { kind: io::ErrorKind.device_error, code: 0 };
    try io::println($"{shown}");
    // R6a.4d: a plain write_file running out of space fails storage_full (no atomicity promised:
    // the file holds a prefix, removed here so the harness sees only f.txt).
    let other = PathView.new("g.txt");
    unsafe {
        fault_fail_writes_after(2);
    }
    match fs::write_file(other, &first) {
        ok() => {
            return ok(11);
        },
        err(e) => {
            match (e.kind) {
                .storage_full => {},
                _ => {
                    return ok(12);
                },
            }
        },
    }
    unsafe {
        fault_fail_writes_after(-1);
    }
    try fs::remove_file(other);
    return ok(0);
}

fn main(): i32 {
    match run() {
        ok(code) => {
            return code;
        },
        err(e) => {
            return 100;
        },
    }
}
"""


# R6a.4d: the global stdout buffer (R6a.4f) over failing writes. `mid`: prints past the 8 KiB
# buffer while every write fails -> the print that fills it fails storage_full (exit 0 = right
# kind). `exit`: a println held in the buffer, then writes fail -> the exit flush drops the
# failure (nobody to report to): exit 0, nothing written.
STDOUT_PROGRAM = """module app;
import std::io;
import std::env;

extern C fn fault_install();
extern C fn fault_fail_writes_after(n: c_int);

fn main(): i32 {
    let args = env::args();
    unsafe {
        fault_install();
    }
    if (args.len() > 1 && args[1].as_bytes()[0] == b'e') {
        match io::println("held") {
            ok() => {},
            err(e) => {
                return 1;
            },
        }
        unsafe {
            fault_fail_writes_after(0);
        }
        return 0;
    }
    unsafe {
        fault_fail_writes_after(0);
    }
    for (var i: usize = 0; i < 100; i += 1) {
        match io::print("0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789") {
            ok() => {},
            err(e) => {
                match (e.kind) {
                    .storage_full => {
                        return 0;
                    },
                    _ => {
                        return 3;
                    },
                }
            },
        }
    }
    return 2;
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
    # The fs program's fault_fail_reads_after(3) row needs f.txt (FS_FILE_BYTES) to take more than
    # 3 FAULT_CHUNK reads, else read_file succeeds and the row tests nothing.
    shim_text = (HERE / "fault_shim.c").read_text(encoding="utf-8")
    chunk = int(re.search(r"#define FAULT_CHUNK (\d+)u", shim_text).group(1))
    if not expect("fs file needs more than 3 shim reads",
                  FS_FILE_BYTES > 3 * chunk and f"u8[{FS_FILE_BYTES}]" in FS_PROGRAM,
                  f"file {FS_FILE_BYTES} bytes, chunk {chunk}"):
        return 1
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
    want = bytes(ord("a") + i % 26 for i in range(SIZE)) + b"-12345 printed tail\nbuffered dropped tail\n"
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
    fs_dir = work / "fs"
    fs_dir.mkdir()
    (fs_dir / "main.cx").write_text(FS_PROGRAM, encoding="utf-8")
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = fs_dir / f"fs-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(fs_dir / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-fs-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=fs_dir, env=env)
        if not expect(f"{level} fs builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        files = fs_dir / f"files-{level}"
        files.mkdir()
        ran = subprocess.run([str(exe)], capture_output=True, timeout=60, cwd=files)
        expect(f"{level} read_file loops over short reads; failed write_atomic keeps the old file",
               ran.returncode == 0, f"exit {ran.returncode} stderr {ran.stderr!r}")
        left = sorted(p.name for p in files.iterdir())
        expect(f"{level} write_atomic leaves no temporary file", left == ["f.txt"], repr(left))
        expect(f"{level} not_found and device_error read as text",
               ran.stdout == b"not found\ninput/output error\n", repr(ran.stdout))
    # R6a.4d: the global stdout buffer over failing writes (mid-buffer, at exit).
    out_dir = work / "stdout"
    out_dir.mkdir()
    (out_dir / "main.cx").write_text(STDOUT_PROGRAM, encoding="utf-8")
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = out_dir / f"out-{level}{EXE}"
        built = subprocess.run([str(cruxc), "build", str(out_dir / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-out-{level}")] + flags,
                               capture_output=True, text=True, timeout=300, cwd=out_dir, env=env)
        if not expect(f"{level} stdout builds", built.returncode == 0, built.stdout + built.stderr):
            continue
        ran = subprocess.run([str(exe), "mid"], capture_output=True, timeout=60)
        expect(f"{level} print filling a failing stdout fails storage_full",
               ran.returncode == 0 and ran.stdout == b"", f"exit {ran.returncode} {ran.stdout[:40]!r}")
        ran = subprocess.run([str(exe), "exit"], capture_output=True, timeout=60)
        expect(f"{level} failing exit flush is dropped quietly",
               (ran.returncode, ran.stdout, ran.stderr) == (0, b"", b""), repr(ran))
    # R6a.4d: the fs fault program under ASan (no leak / bad access on the error paths), where
    # this build carries the ASan runtime (E0816 otherwise).
    exe = fs_dir / f"fs-asan{EXE}"
    built = subprocess.run([str(cruxc), "build", str(fs_dir / "main.cx"), "-o", str(exe),
                            "--sanitize=address", "--cache-root", str(work / "cache-fs-asan")],
                           capture_output=True, text=True, timeout=300, cwd=fs_dir, env=env)
    if "E0816" in built.stdout + built.stderr:
        print("skip: no ASan runtime in this build")
    elif expect("ASan fs builds", built.returncode == 0, built.stdout + built.stderr):
        files = fs_dir / "files-asan"
        files.mkdir()
        ran = subprocess.run([str(exe)], capture_output=True, timeout=120, cwd=files)
        expect("ASan fs fault paths run clean", ran.returncode == 0 and b"ERROR: AddressSanitizer"
               not in ran.stderr, f"exit {ran.returncode} stderr {ran.stderr[-1500:]!r}")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all fault-shim checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
