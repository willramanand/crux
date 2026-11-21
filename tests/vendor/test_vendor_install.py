"""ctest vendor-install (vendored-c.md step 6 slice 1, D-C32): the toolchain install tree carries
staged vendored libraries as lib/crux/vendor/<lib>/{archives, ARCHIVES, DEPS, NOTICE.txt}.

Usage: python -I tests/vendor/test_vendor_install.py <cmake> <build_dir> <stage_dir> <work_dir> <cache>

Builds zlib-ng (cache fetch; offline once warm), stages it into the build's CRUX_VENDOR_STAGE, runs
`cmake --install <build_dir> --prefix <work_dir>/inst` and checks the layout next to bin/cruxc.
"""
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

failures = []


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


def main():
    cmake, build, stage, work, cache = sys.argv[1:6]
    work = Path(work).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    vendor_c.fetch("zlib-ng", cache, None, False)
    built = work / "built" / "zlib-ng"
    vendor_c.build("zlib-ng", built, cache)
    dest = vendor_c.stage("zlib-ng", built, stage)
    expect("staged", (dest / "ARCHIVES").is_file())
    prefix = work / "inst"
    run = subprocess.run([cmake, "--install", build, "--prefix", str(prefix)], capture_output=True, text=True)
    if not expect("cmake --install", run.returncode == 0, (run.stdout + run.stderr)[-3000:]):
        return 1
    bins = list((prefix / "bin").glob("cruxc*"))
    expect("bin/cruxc installed", bool(bins))
    lib = prefix / "lib" / "crux" / "vendor" / "zlib-ng"
    manifest = vendor_c.read_manifest(vendor_c.lib_dir("zlib-ng"))
    archive = f"zlib-ng-{manifest['version']}.a"
    expect("archive installed", (lib / archive).is_file())
    expect("ARCHIVES lists it", (lib / "ARCHIVES").read_text(encoding="utf-8") == f"{archive}\n")
    expect("DEPS empty", (lib / "DEPS").read_text(encoding="utf-8") == "")
    notice = (lib / "NOTICE.txt").read_text(encoding="utf-8") if (lib / "NOTICE.txt").is_file() else ""
    expect("NOTICE carries name + license", notice.startswith(f"zlib-ng {manifest['version']} (Zlib)")
           and "zlib" in notice.lower())
    expect("archive bytes = built", (lib / archive).read_bytes() == (built / archive).read_bytes())
    if failures:
        print(f"test_vendor_install: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_install: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
