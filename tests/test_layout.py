"""Pins src/target.cpp to clang and IrTypes' layout to LLVM's, for every target.

Usage: test_layout.py LAYOUT_PROBE CLANG WORK_DIR

1. Each target's datalayout equals the one clang emits for its triple.
2. Under each datalayout, LLVM's alloc size and ABI alignment of every type in the probe's
   corpus equal IrTypes::alloc_size / alignment (lowering bakes them into literal memcpy
   lengths, fast-builds step 6 (e)).

A missing clang is a failure, not a skip: CRUX_CLANG is required at configure time.
"""
import pathlib
import re
import subprocess
import sys


def main():
    probe, clang, work = sys.argv[1], pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
    if not clang.is_file():
        print(f"FAIL: clang not found at {clang}")
        return 1
    work.mkdir(parents=True, exist_ok=True)
    output = subprocess.run([probe], capture_output=True, text=True, check=True).stdout
    targets = re.findall(r"^target (\S+) (\S*)$", output, re.M)
    expect = {int(n): (int(size), int(align), text)
              for n, size, align, text in re.findall(r"^; expect (\d+) (\d+) (\d+) (.*)$",
                                                      output, re.M)}
    body = "\n".join(line for line in output.splitlines() if not line.startswith("target "))
    failures = []
    if len(targets) != 6 or not expect:
        failures.append(f"probe printed {len(targets)} targets, {len(expect)} types")
    empty = work / "empty.c"
    empty.write_text("")
    for triple, layout in targets:
        emitted = subprocess.run([str(clang), "-target", triple, "-S", "-emit-llvm", "-o", "-",
                                  str(empty)], capture_output=True, text=True)
        found = re.search(r'^target datalayout = "([^"]*)"', emitted.stdout, re.M)
        if emitted.returncode != 0 or not found:
            failures.append(f"{triple}: clang emitted no datalayout: {emitted.stderr.strip()}")
            continue
        if found.group(1) != layout:
            # First, so the size failures it causes do not hide it.
            failures.insert(0, f"{triple}: target.cpp {layout!r} != clang {found.group(1)!r}")
        module = work / (triple + ".ll")
        module.write_text(f'target datalayout = "{layout}"\ntarget triple = "{triple}"\n'
                          + body + "\n")
        folded = subprocess.run([str(clang), "-target", triple, "-x", "ir", "-O1", "-S",
                                 "-emit-llvm", "-o", "-", str(module)],
                                capture_output=True, text=True)
        if folded.returncode != 0:
            failures.append(f"{triple}: clang -O1 failed: {folded.stderr.strip()[:400]}")
            continue
        values = {(kind, int(n)): int(v) for kind, n, v in re.findall(
            r"define [^@]*@(size|align)(\d+)\(\)[^{]*\{\s*ret i64 (\d+)", folded.stdout)}
        for n, (size, align, text) in expect.items():
            llvm = (values.get(("size", n)), values.get(("align", n)))
            if llvm != (size, align):
                failures.append(f"{triple}: {text}: IrTypes size/align {size}/{align}, "
                                f"LLVM {llvm[0]}/{llvm[1]}")
    for failure in failures[:40]:
        print("FAIL:", failure)
    if failures:
        print(f"{len(failures)} failures")
        return 1
    print(f"layout: {len(targets)} targets, {len(expect)} types match clang")
    return 0


if __name__ == "__main__":
    sys.exit(main())
