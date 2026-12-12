"""ctest `doc-examples-std` (docs/architecture/crux-doc.md step 8): std's docs build and its examples run.

`cruxc doc` checks every doc comment of the std tree (missing docs / unknown tags are errors in std, D331)
and writes the JSON; the `@example` blocks of the `std` / `std::*` modules then run through
`test_manual.py --doc-json` with the std tree as module root, so examples can import std.
The std tree = the shipped `stdlib/`; ENTRY = a generated module importing every applicable std module (D554).
Usage: test_doc_examples_std.py CRUXC WORK_DIR
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
import test_manual as manual  # noqa: E402

STD_ROOT = ROOT / "stdlib"


def module_import(module: str) -> str:
    # Let the compiler select the ABI even when cross-compiling. The pure Windows
    # command-line parser and other portable submodules still run on every host.
    gate = {
        "std::sys::posix": '@target::family("posix")\n',
        "std::sys::windows": '@target::os("windows")\n',
    }.get(module, "")
    return f"{gate}import {module} as {module.replace('::', '_')};\n"


def main(argv: list[str]) -> int:
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    cruxc, work = argv[1], Path(argv[2])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    full = work / "doc.json"
    modules = sorted("::".join(p.relative_to(STD_ROOT).with_suffix("").parts)
                     for p in (STD_ROOT / "std").rglob("*.cx"))
    entry = work / "main.cx"
    # Aliased: several std modules share a last segment (`error`, `os`), which would collide.
    entry.write_text("module doc_entry;\n"
                     + "".join(module_import(m) for m in modules)
                     + "fn main() {}\n", encoding="utf-8")
    result = subprocess.run([cruxc, "doc", str(entry), "--format", "json", "--out", str(full),
                             "--std-root", str(STD_ROOT / "std")],
                            capture_output=True, text=True, timeout=120)
    if result.returncode != 0:
        print(f"cruxc doc failed (exit {result.returncode}):\n{result.stderr}")
        return 1
    document = json.loads(full.read_text(encoding="utf-8"))
    std = [m for m in document["modules"] if m["path"] == "std" or m["path"].startswith("std::")]
    # This run compiles and executes examples on the host. Require the complete
    # portable tree and its native ABI, even when a module has no examples.
    foreign_abi = "std::sys::posix" if sys.platform == "win32" else "std::sys::windows"
    expected = set(modules) - {foreign_abi}
    actual = {module["path"] for module in std}
    if actual != expected:
        print(f"std doc modules missing: {sorted(expected - actual)}, unexpected: {sorted(actual - expected)}")
        return 1
    filtered = work / "std.json"
    filtered.write_text(json.dumps({**document, "modules": std}), encoding="utf-8")
    report = manual.run_doc_json(filtered, [cruxc], work / "run", module_root=STD_ROOT)
    for failure in report.failures:
        print(failure)
    print(f"{len(std)} std modules; {report.summary()}")
    if report.passed == 0 and not report.failures:
        print("no std example ran")
        return 1
    return 1 if report.failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
