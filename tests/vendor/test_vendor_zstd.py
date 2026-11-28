"""ctest vendor-zstd (docs/architecture/vortex-net-crypto.md NC.2):
fetch/build/stage/symbol-check for zstd, --sanitize refusal on stage, and C smoke + plain-name clash.

Usage: python -I tests/vendor/test_vendor_zstd.py <work_dir> <cache_dir>
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
SCRIPT = REPO / "scripts" / "vendor_c.py"
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""


def main():
    work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    env = vendor_c.msvc_environment()

    # Fetch + cold build + --check-symbols + stage.
    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "zstd", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "zstd", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "zstd-1.5.7.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "zstd", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "zstd" / "zstd-1.5.7.a").is_file()

    # --sanitize builds ASan archive and stage must refuse it.
    san_built = work / "built-san"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "zstd", "--out", str(san_built), "--cache", str(cache),
                    "--sanitize"], check=True)
    assert (san_built / ".sanitized").is_file()
    refuse = subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "zstd", "--built", str(san_built),
                             "--into", str(work / "san-stage")], capture_output=True, text=True)
    assert refuse.returncode != 0 and "sanitize" in (refuse.stderr + refuse.stdout).lower(), refuse.stderr

    # C smoke + plain-name clash at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text("unsigned ZSTD_versionNumber(void) { return 4242; }\n", encoding="utf-8")
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        "unsigned ZSTD_versionNumber(void);\n"
        "unsigned host_zstd_ver(void) { return ZSTD_versionNumber(); }\n",
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <zstd.h>
        #include <string.h>
        unsigned host_zstd_ver(void);
        int main(void) {
            if (host_zstd_ver() != 4242) return 1;
            if (ZSTD_versionNumber() != ZSTD_VERSION_NUMBER) return 2;
            const char* msg = "hello zstd vendored clash test hello zstd vendored clash test";
            char comp[256];
            char out[256];
            size_t cn = ZSTD_compress(comp, sizeof(comp), msg, strlen(msg), 3);
            if (ZSTD_isError(cn)) return 3;
            size_t dn = ZSTD_decompress(out, sizeof(out), comp, cn);
            if (ZSTD_isError(dn) || dn != strlen(msg) || memcmp(out, msg, dn) != 0) return 4;
            return 0;
        }
        """,
        encoding="utf-8",
    )
    for opt in ("-O0", "-O2"):
        exe = work / f"smoke{opt}{EXE}"
        subprocess.run(
            [clang, opt, "-I", str(built / "include"), str(host_c), str(host_call_c), str(user_c), str(archive),
             "-o", str(exe)],
            check=True,
            env=env,
        )
        run = subprocess.run([str(exe)])
        assert run.returncode == 0, f"{opt} rc={run.returncode}"

    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_zstd: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
