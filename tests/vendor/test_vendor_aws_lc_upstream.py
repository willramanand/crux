"""ctest vendor-aws-lc-upstream (docs/architecture/vendored-c.md step 4, slice 2): AWS-LC's own suites.

Usage: python -I tests/vendor/test_vendor_aws_lc_upstream.py <work_dir> <cache_dir> [crypto|ssl ...]

Builds the vendored (prefixed) libcrypto + libssl archives, then upstream's `crypto_test` and
`ssl_test` (C++ + the tarball's googletest; test-only, never shipped) against them and runs both.
Source lists come from upstream's own CMakeLists.txt (`${CRYPTO_TEST_EXEC}` / `${SSL_TEST_EXEC}`),
so a pin update needs no edit here. Upstream's Go-generated crypto_test_data.cc is replaced by
aws_lc_test_data.cc (reads the same files from the extracted tree). Tests reach library internals by
their plain names through the build-only BORINGSSL_PREFIX header (`out/native-prefix`).
"""
import concurrent.futures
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

# Scoped out, with the reason (vendored-c.md Notes, step 4 slice 2). gtest negative filter patterns.
SKIP = {
    "crypto": [],
    "ssl": [],
}


def cmake_sources(cmake, marker, stop):
    """Source paths listed after `marker` in an add_executable(...) block, up to `stop`."""
    text = cmake.read_text(encoding="utf-8")
    start = text.index(marker) + len(marker)
    block = text[start:text.index(stop, start)]
    return [line.strip() for line in block.splitlines()
            if line.strip() and not line.strip().startswith("#") and re.search(r"\.(cc|c)$", line.strip())]


def main():
    work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    suites = sys.argv[3:] or ["crypto", "ssl"]
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    clangxx = vendor_c.find_tool(None, ["clang++"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    windows = "windows" in target
    directory = vendor_c.lib_dir("aws-lc")
    manifest = vendor_c.read_manifest(directory)
    recipe = vendor_c.read_recipe(directory)
    prefix = vendor_c.symbol_prefix(manifest)

    vendor_c.fetch("aws-lc", str(cache), None, False)
    out = work / "out"
    crypto_archive = vendor_c.build("aws-lc", out, str(cache))
    ssl_archive = out / f"aws-lc-ssl-{manifest['version']}.a"
    src = out / "src"
    gtest = src / "third_party" / "googletest"
    support = ["crypto/test/gtest_main.cc", "crypto/test/abi_test.cc", "crypto/test/file_test.cc",
               "crypto/test/malloc.cc", "crypto/test/test_util.cc", "crypto/test/wycheproof_util.cc",
               "third_party/googletest/src/gtest-all.cc"]
    lists = {
        "crypto": [f"crypto/{s}" for s in cmake_sources(src / "crypto" / "CMakeLists.txt",
                                                         "${CRYPTO_TEST_EXEC}", "$<TARGET_OBJECTS")],
        "ssl": [os.path.normpath(f"ssl/{s}").replace("\\", "/")
                for s in cmake_sources(src / "ssl" / "CMakeLists.txt", "${SSL_TEST_EXEC}", ")")],
    }
    # Same OPENSSL_NO_ASM choice as the library build (D-C25: asm unless CRUX_VENDOR_ASM=0).
    defines = vendor_c.build_defines(recipe, windows, bool(vendor_c.asm_sources(recipe, src, target, None)))
    defines = [d for d in defines if d != "BORINGSSL_IMPLEMENTATION"]
    defines += [f"BORINGSSL_PREFIX={prefix.rstrip('_')}", "AWS_LC_TEST_ENV",
                f'CRUX_AWS_LC_TEST_DATA_ROOT="{src.as_posix()}"']
    includes = ["-I", str(out / "native-prefix"), "-I", str(src / "include"), "-I", str(src),
                "-I", str(gtest / "include"), "-I", str(gtest),
                *[arg for rel in recipe.get("include_dirs", []) for arg in ("-I", str(src / rel))]]
    objects = work / "obj"
    objects.mkdir()

    def compile_one(path):
        rel = path  # absolute = our own harness file, else relative to the extracted tree
        stem = Path(path).name if Path(path).is_absolute() else rel.replace("/", "__")
        obj = objects / (stem.rsplit(".", 1)[0] + ".o")
        cxx = str(path).endswith(".cc")
        command = [clangxx if cxx else clang, f"--target={target}", "-O1", "-w",
                   *(["-std=c++17"] if cxx else ["-std=c11"]), *includes, *[f"-D{d}" for d in defines],
                   "-c", str(src / rel) if not Path(path).is_absolute() else str(path), "-o", str(obj)]
        if not windows:
            command.insert(1, "-pthread")
        return rel, obj, subprocess.run(command, capture_output=True, text=True, env=env)

    jobs = sorted(set(support + [s for suite in suites for s in lists[suite]]))
    jobs.append(str(HERE / "aws_lc_test_data.cc"))
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        results = {rel: (obj, run) for rel, obj, run in pool.map(compile_one, jobs)}
    failed = [(rel, run) for rel, (_, run) in results.items() if run.returncode != 0]
    for rel, run in failed:
        print(f"FAIL compile {rel}\n{run.stderr[-1500:]}")
    if failed:
        print(f"test_vendor_aws_lc_upstream: {len(failed)} compile failures")
        return 1
    obj_of = {rel: str(obj) for rel, (obj, _) in results.items()}
    system_libs = ["-lws2_32", "-ladvapi32", "-ldbghelp"] if windows else ["-lpthread"]
    status = 0
    for suite in suites:
        exe = work / (f"{suite}_test.exe" if windows else f"{suite}_test")
        members = [obj_of[s] for s in support + lists[suite]]
        if suite == "crypto":
            members.append(obj_of[str(HERE / "aws_lc_test_data.cc")])
        archives = [str(ssl_archive), str(crypto_archive)] if suite == "ssl" else [str(crypto_archive)]
        link = subprocess.run([clangxx, f"--target={target}", *members, *archives, *system_libs, "-o", str(exe)],
                              capture_output=True, text=True, env=env)
        if link.returncode != 0:
            print(f"FAIL link {suite}_test\n{link.stderr[-3000:]}")
            status = 1
            continue
        args = [str(exe)]
        if SKIP[suite]:
            args.append("--gtest_filter=-" + ":".join(SKIP[suite]))
        run = subprocess.run(args, capture_output=True, text=True, timeout=1800, cwd=src)
        (work / f"{suite}_test.log").write_text(run.stdout + run.stderr, encoding="utf-8")
        summary = [line for line in run.stdout.splitlines()
                   if re.match(r"^\[  (PASSED|FAILED|SKIPPED) +\] \d+ tests?[,.]", line) or
                   re.match(r"^\[==========\] .* ran\.", line)]
        print(f"{'ok  ' if run.returncode == 0 else 'FAIL'} {suite}_test rc {run.returncode}: " + " | ".join(summary))
        if run.returncode != 0:
            print("\n".join(line for line in run.stdout.splitlines() if line.startswith("[  FAILED  ]"))[:4000])
            status = 1
    if status == 0:
        shutil.rmtree(work, ignore_errors=True)
        print("test_vendor_aws_lc_upstream: ok")
    return status


if __name__ == "__main__":
    sys.exit(main())
