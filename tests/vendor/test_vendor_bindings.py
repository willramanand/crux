"""ctest vendor-bindings (docs/architecture/vortex-net-crypto.md NC.1):
regenerates every vendored binding leaf from bind.toml and verifies exact match with committed
stdlib/std/sys/vendor/*.cx, plus fails on a hand-tampered copy.

Usage: python -I tests/vendor/test_vendor_bindings.py <crux> <work_dir> <cache_dir>
"""
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
VENDOR_C = REPO / "scripts" / "vendor_c.py"
GEN_BIND = REPO / "scripts" / "gen_vendor_bindings.py"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402


def topo_order(libs):
    seen, ordered = set(), []

    def visit(name):
        if name in seen:
            return
        seen.add(name)
        recipe = vendor_c.read_recipe(vendor_c.lib_dir(name))
        for dep in recipe.get("deps", []):
            visit(dep)
        ordered.append(name)

    for lib in libs:
        visit(lib)
    return ordered


def main():
    crux, work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    built_root = work / "built"
    built_root.mkdir(parents=True)

    bind_libs = sorted(p.parent.name for p in (REPO / "third_party" / "vendor").glob("*/bind.toml"))
    assert bind_libs, "expected at least one third_party/vendor/*/bind.toml"

    for lib in topo_order(bind_libs):
        subprocess.run([sys.executable, "-I", str(VENDOR_C), "fetch", lib, "--cache", str(cache)], check=True)
        subprocess.run(
            [sys.executable, "-I", str(VENDOR_C), "build", lib, "--out", str(built_root / lib), "--cache", str(cache)],
            check=True,
        )

    subprocess.run(
        [sys.executable, "-I", str(GEN_BIND), "--all", "--built-root", str(built_root), "--crux", str(crux), "--check"],
        check=True,
    )

    # Verify drift detection fails non-zero when a generated binding file is hand-edited.
    tampered = work / "tampered_lz4.cx"
    orig = (REPO / "stdlib" / "std" / "sys" / "vendor" / "lz4.cx").read_text(encoding="utf-8")
    tampered.write_text("// hand edit\n" + orig, encoding="utf-8", newline="\n")
    res = subprocess.run(
        [sys.executable, "-I", str(GEN_BIND), "lz4", "--built", str(built_root / "lz4"), "--crux", str(crux),
         "--out", str(tampered), "--check"],
        capture_output=True,
        text=True,
    )
    assert res.returncode == 1, f"expected --check to fail on tampered file, got rc={res.returncode}"

    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_bindings: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
