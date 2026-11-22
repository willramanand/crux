"""ctest vendor-repro (vendored-c.md step 7, D-C41): two cold builds -> byte-identical outputs.

Usage: python -I tests/vendor/test_vendor_repro.py <cruxc> <work_dir> <cache_dir> [lib ...]

Leg 1, vendored archives: each lib (default zlib-ng; deps first, as sibling dirs) built twice from
the pinned tarball into fresh out dirs under two different parents (`<work>/a`, `<work>/b`); every
output file outside src/ + obj/ (archives, installed headers, notice) must hash the same. ctest
vendor-repro-net passes `aws-lc nghttp2 c-ares curl` (aws-lc = the NASM `--reproducible` asm path)
and runs leg 1 only. Leg 2 (zlib-ng default only), final binaries: each build is staged into its own vendor
root, then cruxc links a program whose imported module binds zlib-ng (test-only
CRUX_INTERNAL_VENDOR_LINKS / CRUX_INTERNAL_VENDOR_ROOT, as ctest vendor-cruxc-link) with a fresh
cache root per build, release + O0 + `--debug=full`; the exes and their THIRD_PARTY_NOTICES must be
byte-identical. Both trees use the same relative layout, so only the absolute parent differs (the
case a reproducible build must absorb). Windows `--debug=full`: the PDB records absolute paths and
/Brepro hashes it into the exe, so that leg compares a cold rebuild at the same paths (D-C41).
Network only when the cache lacks the tarball (first fetch).
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
SCRIPT = REPO / "scripts" / "vendor_c.py"
EXE = ".exe" if os.name == "nt" else ""
LEGS = (("release", ["--release"]), ("o0", []), ("debug", ["--debug=full"]))

failures = []


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


def vendor(*args):
    run = subprocess.run([sys.executable, "-I", str(SCRIPT), *map(str, args)], capture_output=True, text=True)
    return run.returncode, run.stdout + run.stderr


def digests(root, skip=("src", "obj")):
    """{relative posix path: sha256} of every file under root, top-level `skip` dirs left out."""
    out = {}
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root)
        if path.is_file() and rel.parts[0] not in skip:
            out[rel.as_posix()] = hashlib.sha256(path.read_bytes()).hexdigest()
    return out


def cruxc_build(cruxc, tree, label, flags):
    exe = tree / "out" / (label + EXE)
    env = dict(os.environ)
    env["CRUX_INTERNAL_VENDOR_ROOT"] = str(tree / "vendor")
    env["CRUX_INTERNAL_VENDOR_LINKS"] = "probe=zlib-ng"
    run = subprocess.run([str(cruxc), "build", str(tree / "src" / "uses.cx"), "-o", str(exe), "--cache-root",
                          str(tree / f"cache-{label}"), *flags],
                         capture_output=True, text=True, timeout=600, cwd=tree, env=env)
    return run, exe


def main():
    cruxc, work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    libs = sys.argv[4:] or ["zlib-ng"]
    shutil.rmtree(work, ignore_errors=True)
    trees = [work / "a", work / "b" / "nested"]  # different absolute parents, same layout below
    for lib in libs:
        code, out = vendor("fetch", lib, "--cache", cache)
        if not expect(f"fetch {lib}", code == 0, out):
            return 1
        for tree in trees:
            code, out = vendor("build", lib, "--out", tree / "build" / lib, "--cache", cache)
            if not expect(f"cold build {lib} {tree.relative_to(work).as_posix()}", code == 0, out):
                return 1
        first, second = (digests(tree / "build" / lib) for tree in trees)
        expect(f"{lib} archive + headers + notice present", any(k.endswith(".a") for k in first) and "include" in
               {k.split("/")[0] for k in first}, str(sorted(first)))
        diff = sorted(k for k in first.keys() | second.keys() if first.get(k) != second.get(k))
        expect(f"{lib} vendored outputs byte-identical ({len(first)} files)", not diff,
               "differ: " + ", ".join(diff[:20]))
    if libs != ["zlib-ng"]:
        return report()

    for tree in trees:
        code, out = vendor("stage", "zlib-ng", "--built", tree / "build" / "zlib-ng", "--into", tree / "vendor")
        if not expect(f"stage {tree.relative_to(work).as_posix()}", code == 0, out):
            return 1
        (tree / "src").mkdir(parents=True)
        (tree / "out").mkdir()
        (tree / "src" / "probe.cx").write_text("module probe; pub fn answer(): i32 { return 42; }\n",
                                               encoding="utf-8")
        (tree / "src" / "uses.cx").write_text(
            "module app; import probe; fn main(): i32 { return probe::answer(); }\n", encoding="utf-8")
    for label, flags in LEGS:
        built = []
        for tree in trees:
            run, exe = cruxc_build(cruxc, tree, label, flags)
            if not expect(f"cruxc {label} {tree.relative_to(work).as_posix()}", run.returncode == 0 and exe.is_file(),
                          (run.stdout + run.stderr)[-3000:]):
                return 1
            built.append(exe)
        first_bytes = built[0].read_bytes()
        if label == "debug" and os.name == "nt":
            # D-C41: the PDB records absolute object / staged paths and /Brepro hashes the PDB into
            # the exe's GUID, so only a cold rebuild at the same paths is byte-identical (D507).
            pdb = built[0].with_suffix(".pdb")
            first_pdb = pdb.read_bytes() if pdb.is_file() else None
            expect(f"{label} pdb written", first_pdb is not None, str(pdb))
            shutil.rmtree(trees[0] / f"cache-{label}")
            for stale in built[0].parent.glob(f"{label}.*"):
                stale.unlink()
            run, exe = cruxc_build(cruxc, trees[0], label, flags)
            # Old exe / PDB deleted above: a failed rebuild must report its stderr, not a FileNotFoundError.
            if not expect(f"{label} cold rebuild at the same path", run.returncode == 0 and exe.is_file(),
                          (run.stdout + run.stderr)[-3000:]):
                return report()
            expect(f"{label} exe byte-identical (same path)", exe.read_bytes() == first_bytes, str(exe))
            expect(f"{label} pdb byte-identical (same path)", pdb.is_file() and pdb.read_bytes() == first_pdb, str(pdb))
        else:
            expect(f"{label} exe byte-identical", first_bytes == built[1].read_bytes(), f"{built[0]} vs {built[1]}")
        notices = [Path(f"{exe}.THIRD_PARTY_NOTICES.txt") for exe in built]
        expect(f"{label} notices present + identical", all(n.is_file() for n in notices)
               and notices[0].read_bytes() == notices[1].read_bytes(), str(notices))
    return report()


def report():
    if failures:
        print(f"test_vendor_repro: {len(failures)} failed")
        return 1
    print("test_vendor_repro: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
