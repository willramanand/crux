"""ctest vendor-zlib-ng (docs/architecture/vendored-c.md step 1).

Usage: python -I tests/vendor/test_vendor_c.py <work_dir>

Legs: cold cache fetch (network) + build; warm cache build with the network unreachable (bogus
--url, --offline); a tampered tarball (download or cache) refused on sha256; hostile archives
(`..`, absolute, symlink, outside archive_root) refused before anything is written; a C smoke links
the archive and round-trips deflate / inflate.
"""
import io
import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
SCRIPT = REPO / "scripts" / "vendor_c.py"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

failures = []


def vendor(*args):
    run = subprocess.run([sys.executable, "-I", str(SCRIPT), *map(str, args)], capture_output=True, text=True)
    return run.returncode, run.stdout + run.stderr


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)


def hostile(path, kind):
    with tarfile.open(path, "w:gz") as archive:
        def add(name, data=b"x", **attrs):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            for key, value in attrs.items():
                setattr(info, key, value)
            archive.addfile(info, io.BytesIO(data) if info.isfile() else None)
        add("root/ok.c")
        if kind == "dotdot":
            add("root/../../evil.txt")
        elif kind == "absolute":
            add("/tmp/evil.txt")
        elif kind == "drive":
            add("C:/evil.txt")
        elif kind == "symlink":
            add("root/link", b"", type=tarfile.SYMTYPE, linkname="../../evil.txt", size=0)
        elif kind == "hardlink":
            add("root/hard", b"", type=tarfile.LNKTYPE, linkname="root/ok.c", size=0)
        elif kind == "outside":
            add("other/evil.txt")


def main():
    work = Path(sys.argv[1]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    manifest = vendor_c.read_manifest(vendor_c.lib_dir("zlib-ng"))

    # Cold: empty cache -> fetch (only network step) -> build.
    cold = work / "cache-cold"
    code, out = vendor("fetch", "zlib-ng", "--cache", cold)
    expect("cold fetch", code == 0 and "fetched" in out, out)
    code, out = vendor("build", "zlib-ng", "--cache", cold, "--out", work / "out-cold")
    archive = work / "out-cold" / f"zlib-ng-{manifest['version']}.a"
    expect("cold build", code == 0 and archive.is_file(), out)
    code, out = vendor("--check", "zlib-ng", "--cache", cold)
    expect("--check", code == 0, out)

    # Warm: same cache, network unreachable -> cached, builds identically.
    code, out = vendor("fetch", "zlib-ng", "--cache", cold, "--offline", "--url", "https://invalid.invalid/x.tar.gz")
    expect("warm fetch offline", code == 0 and "cached" in out, out)
    code, out = vendor("build", "zlib-ng", "--cache", cold, "--out", work / "out-warm")
    warm = work / "out-warm" / archive.name
    expect("warm build", code == 0 and warm.is_file(), out)
    expect("warm archive byte-identical", warm.is_file() and warm.read_bytes() == archive.read_bytes())

    # Offline miss: refused, never downloads.
    code, out = vendor("fetch", "zlib-ng", "--cache", work / "cache-empty", "--offline")
    expect("offline miss refused", code == 1 and "--offline" in out, out)
    code, out = vendor("build", "zlib-ng", "--cache", work / "cache-empty", "--out", work / "out-miss")
    expect("build never fetches", code == 1 and "build never downloads" in out, out)

    # sha256 mismatch: tampered download refused before it reaches the cache; poisoned cache refused.
    good = vendor_c.cached_tarball(cold, manifest)
    tampered = work / "tampered.tar.gz"
    tampered.write_bytes(good.read_bytes() + b"\0")
    bad_cache = work / "cache-bad"
    code, out = vendor("fetch", "zlib-ng", "--cache", bad_cache, "--url", tampered.as_uri())
    expect("tampered download refused", code == 1 and "sha256 mismatch" in out
           and not vendor_c.cached_tarball(bad_cache, manifest).exists()
           and not any((bad_cache / "sha256").glob("*")), out)
    poisoned = vendor_c.cached_tarball(work / "cache-poison", manifest)
    poisoned.parent.mkdir(parents=True)
    shutil.copyfile(tampered, poisoned)
    code, out = vendor("build", "zlib-ng", "--cache", work / "cache-poison", "--out", work / "out-poison")
    expect("poisoned cache refused", code == 1 and "sha256 mismatch" in out
           and not (work / "out-poison" / "src").exists(), out)
    big = work / "big.tar.gz"
    big.write_bytes(b"\0" * (int(manifest["max_bytes"]) + 1))
    code, out = vendor("fetch", "zlib-ng", "--cache", work / "cache-big", "--url", big.as_uri())
    expect("oversize download refused", code == 1 and "max_bytes" in out, out)

    # Hostile archives: refused, nothing escapes.
    for kind in ("dotdot", "absolute", "drive", "symlink", "hardlink", "outside"):
        path = work / f"hostile-{kind}.tar.gz"
        hostile(path, kind)
        dest = work / "hostile" / kind / "src"
        try:
            vendor_c.safe_extract(path, dest, "root")
            refused = False
        except vendor_c.Refused:
            refused = True
        escaped = list((work / "hostile").rglob("evil.txt")) + list(work.glob("evil.txt"))
        expect(f"hostile archive {kind} refused", refused and not escaped and not (dest / "ok.c").exists())

    # Smoke: link the archive, deflate / inflate round trip.
    if archive.is_file():
        env = vendor_c.msvc_environment()
        clang = vendor_c.find_tool(None, ["clang"])
        exe = work / ("smoke.exe" if os.name == "nt" else "smoke")
        build = subprocess.run([clang, "-O1", "-I", str(work / "out-cold" / "include"), str(HERE / "zlib_ng_smoke.c"),
                                str(archive), "-o", str(exe)], capture_output=True, text=True, env=env)
        expect("smoke links", build.returncode == 0, build.stdout + build.stderr)
        if build.returncode == 0:
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            expect("smoke round trip", run.returncode == 0 and "round trip ok" in run.stdout,
                   f"rc {run.returncode}: {run.stdout}{run.stderr}")
        expect("notice installed", (work / "out-cold" / "zlib-ng.notice").is_file())

    if failures:
        print(f"test_vendor_c: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_c: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
