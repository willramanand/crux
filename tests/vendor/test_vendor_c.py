"""ctest vendor-zlib-ng (docs/architecture/vendored-c.md step 1).

Usage: python -I tests/vendor/test_vendor_c.py <work_dir>

Legs: cold cache fetch (network) + build; warm cache build with the network unreachable (bogus
--url, --offline); a tampered tarball (download or cache) refused on sha256; hostile archives
(`..`, absolute, links, devices, backslash / NUL / Windows-unholdable names, name clashes, member +
unpacked caps lowered in-process, outside archive_root) refused before anything is written; zconf-ng.h
unistd line per target; --check-symbols passes the archive and refuses planted unprefixed / C++ /
non-allow-listed objects; a C smoke links the renamed archive and round-trips deflate / inflate.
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
        elif kind == "backslash":
            add("root\\..\\..\\evil.txt")
        elif kind == "nul-name":
            add("root/evil.txt", pax_headers={"path": "root/evil.txt\0.c"})
        elif kind == "device":
            add("root/evil.txt", b"", type=tarfile.CHRTYPE, size=0)
        elif kind == "members":  # vs a lowered MAX_MEMBERS (3)
            for index in range(4):
                add(f"root/m{index}.c")
            add("root/evil.txt")
        elif kind == "unpacked":  # vs a lowered MAX_UNPACKED (4 bytes)
            add("root/evil.txt", b"12345")
        elif kind == "reserved":
            add("root/evil.txt")
            add("root/Con.h")
        elif kind == "reserved-dir":
            add("root/evil.txt")
            add("root/com1", b"", type=tarfile.DIRTYPE, size=0)
        elif kind == "stream":
            add("root/evil.txt")
            add("root/ok.c:evil")
        elif kind == "dot":
            add("root/evil.txt")
            add("root/evil.")
        elif kind == "space":
            add("root/evil.txt")
            add("root/evil ")
        elif kind == "file-dir":
            add("root/evil.txt")
            add("root/sub")
            add("root/sub/x.c")
        elif kind == "case":
            add("root/evil.txt")
            add("root/OK.C")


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
    # Each leg names the refusal it must hit, so another check cannot mask a missing one.
    hostile_kinds = {"dotdot": "escapes", "absolute": "absolute", "drive": "absolute", "symlink": "not a regular",
                     "hardlink": "not a regular", "outside": "outside root/", "backslash": "non-portable",
                     "nul-name": "non-portable", "device": "not a regular", "members": "more than 3 members",
                     "unpacked": "more than 4 bytes", "reserved": "Windows cannot hold",
                     "reserved-dir": "Windows cannot hold", "stream": "Windows cannot hold",
                     "dot": "Windows cannot hold", "space": "Windows cannot hold", "file-dir": "under a file",
                     "case": "clashes"}
    caps = vendor_c.MAX_MEMBERS, vendor_c.MAX_UNPACKED
    for kind, reason in hostile_kinds.items():
        path = work / f"hostile-{kind}.tar.gz"
        hostile(path, kind)
        dest = work / "hostile" / kind / "src"
        vendor_c.MAX_MEMBERS, vendor_c.MAX_UNPACKED = (3, caps[1]) if kind == "members" else \
            (caps[0], 4) if kind == "unpacked" else caps
        try:
            vendor_c.safe_extract(path, dest, "root")
            message = "not refused"
        except vendor_c.Refused as error:
            message = str(error)
        except Exception as error:  # a traceback is a failure, never a refusal
            message = f"{type(error).__name__}: {error}"
        finally:
            vendor_c.MAX_MEMBERS, vendor_c.MAX_UNPACKED = caps
        escaped = list((work / "hostile").rglob("evil*")) + list(work.glob("evil*"))
        expect(f"hostile archive {kind} refused", reason in message and not escaped
               and not (dest / "ok.c").exists(), message)

    # Generated zconf-ng.h = upstream CMake's shape per target (CMakeLists.txt:1270-1274).
    src = work / "out-cold" / "src"
    if src.is_dir():
        recipe = vendor_c.read_recipe(vendor_c.lib_dir("zlib-ng"))
        for windows, line in ((False, "#if 1    /* was set to #if 1 by configure/cmake/etc */"),
                              (True, "#if 0    /* was set to #if 0 by configure/cmake/etc */")):
            vendor_c.generate(recipe, src, windows)
            text = (src / "zconf-ng.h").read_text(encoding="utf-8").splitlines()
            expect(f"zconf-ng.h unistd line ({'windows' if windows else 'unix'})",
                   line in text and not any(l.startswith("#ifdef HAVE_UNISTD_H") for l in text))

    # Symbol check: the built archive passes; a planted unprefixed C object / C++ object fails.
    prefix = vendor_c.symbol_prefix(manifest)
    code, out = vendor("--check-symbols", archive)
    expect("--check-symbols zlib-ng", code == 0 and "symbols ok" in out, out)
    header = (work / "out-cold" / "include" / "crux_zlib_ng_prefix.h")
    expect("prefix header installed", header.is_file()
           and f"#define zng_deflate {prefix}zng_deflate" in header.read_text(encoding="utf-8"))
    clang = vendor_c.find_tool(None, ["clang"])
    ar = vendor_c.find_tool(None, ["llvm-ar"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True).stdout.strip()
    planted = {"unprefixed": ("c", f"int {prefix}ok(void) {{ return 1; }}\nint planted_global(void) {{ return 2; }}\n",
                              "unprefixed defined global planted_global"),
               "cxx": ("c++", f"extern \"C\" int {prefix}ok(void) {{ return 1; }}\nint planted_cxx(int x) {{ return x; }}\n",
                       "C++ symbol"),
               "undefined": ("c", f"int evil_import(void);\nint {prefix}ok(void) {{ return evil_import(); }}\n",
                             "outside the allow-list evil_import")}
    for kind, (language, source, reason) in planted.items():
        unit = work / f"planted-{kind}.{'cpp' if language == 'c++' else 'c'}"
        unit.write_text(source, encoding="utf-8")
        obj, lib = work / f"planted-{kind}.o", work / f"planted-{kind}.a"
        cc = subprocess.run([clang, f"--target={target}", "-x", language, "-c", str(unit), "-o", str(obj)],
                            capture_output=True, text=True)
        subprocess.run([ar, "rcsD", str(lib), str(obj)], capture_output=True)
        code, out = vendor("--check-symbols", lib, "--prefix", prefix)
        expect(f"planted {kind} object refused", cc.returncode == 0 and code == 1 and reason in out,
               cc.stderr + out)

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

        # Public prefix header = API names only: a caller's own `deflate_fast` / `insert_string` /
        # `static_ltree` keep their names and link beside the archive's internals.
        text = header.read_text(encoding="utf-8") if header.is_file() else ""
        expect("public prefix header has no internals", "zng_deflate" in text
               and not any(f"#define {n} " in text for n in ("deflate_fast", "insert_string", "static_ltree")),
               text[:400])
        own = work / ("own_names.exe" if os.name == "nt" else "own_names")
        build = subprocess.run([clang, "-O1", "-I", str(work / "out-cold" / "include"), str(HERE / "zlib_ng_own_names.c"),
                                str(archive), "-o", str(own)], capture_output=True, text=True, env=env)
        expect("caller own internal names link", build.returncode == 0, build.stdout + build.stderr)
        if build.returncode == 0:
            run = subprocess.run([str(own)], capture_output=True, text=True, timeout=60)
            expect("caller keeps its own symbols", run.returncode == 0 and "own names 41 6 7" in run.stdout,
                   f"rc {run.returncode}: {run.stdout}{run.stderr}")
        if os.name != "nt":
            expect("archive is ELF", archive.read_bytes().find(b"\x7fELF") > 0)

    # A refused symbol check leaves no archive at the final path (built in a temp, renamed after).
    refused_out = work / "out-refused"
    final = refused_out / archive.name
    refused_out.mkdir()
    final.write_bytes(b"stale")
    stale_header = refused_out / "include" / "crux_zlib_ng_prefix.h"
    stale_header.parent.mkdir()
    stale_header.write_text("/* stale */\n", encoding="utf-8")
    real_check = vendor_c.check_symbols
    vendor_c.check_symbols = lambda *a, **k: ["planted problem"]
    try:
        vendor_c.build("zlib-ng", refused_out, cold)
        message = "not refused"
    except vendor_c.Refused as error:
        message = str(error)
    finally:
        vendor_c.check_symbols = real_check
    expect("refused build leaves no archive", "planted problem" in message and not final.exists()
           and not list(refused_out.glob("*.tmp")), message)
    expect("refused build leaves no stale headers", not stale_header.exists()
           and not (refused_out / "include.tmp").exists())

    # $CRUX_CLANG as a bare name is found on PATH, not resolved against the current directory.
    saved = os.environ.get("CRUX_CLANG")
    on_path = shutil.which("clang")
    if on_path:
        os.environ["CRUX_CLANG"] = "clang"
        try:
            expect("bare CRUX_CLANG found on PATH", vendor_c.clang_dir() == Path(on_path).resolve().parent,
                   str(vendor_c.clang_dir()))
        finally:
            if saved is None:
                del os.environ["CRUX_CLANG"]
            else:
                os.environ["CRUX_CLANG"] = saved

    # Without $CRUX_CLANG, an LLVM tool that is on PATH only as a versioned name (llvm-ar-23)
    # is found in the real directory of the clang on PATH (a link into /usr/lib/llvm-23/bin).
    if os.name != "nt":
        fake = work / "fake-llvm"
        llvm_bin, path_bin = fake / "llvm-23" / "bin", fake / "path-bin"
        llvm_bin.mkdir(parents=True)
        path_bin.mkdir()
        for name in ("clang", "llvm-ar"):
            (llvm_bin / name).write_text("#!/bin/sh\n")
            (llvm_bin / name).chmod(0o755)
        (path_bin / "clang").symlink_to(llvm_bin / "clang")
        (path_bin / "llvm-ar-23").symlink_to(llvm_bin / "llvm-ar")
        saved_env = {key: os.environ.get(key) for key in ("PATH", "CRUX_CLANG", "CRUX_LLVM_AR")}
        os.environ.pop("CRUX_CLANG", None)
        os.environ.pop("CRUX_LLVM_AR", None)
        os.environ["PATH"] = str(path_bin)
        try:
            try:
                found = vendor_c.find_tool(None, ["llvm-ar"])
            except vendor_c.Refused as error:
                found = str(error)
            expect("llvm-ar next to the clang on PATH", found == str(llvm_bin.resolve() / "llvm-ar"), found)
        finally:
            for key, value in saved_env.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value

    if failures:
        print(f"test_vendor_c: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_c: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
