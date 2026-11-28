"""ctest vendor-lz4 (docs/architecture/vortex-net-crypto.md NC.1):
fetch/build/stage/symbol-check for lz4, --sanitize refusal on stage, and C smoke + plain-name clash.

Usage: python -I tests/vendor/test_vendor_lz4.py <work_dir> <cache_dir>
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
    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "lz4", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "lz4", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "lz4-1.10.0.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "lz4", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "lz4" / "lz4-1.10.0.a").is_file()

    # --sanitize builds ASan archive and stage must refuse it.
    san_built = work / "built-san"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "lz4", "--out", str(san_built), "--cache", str(cache),
                    "--sanitize"], check=True)
    assert (san_built / ".sanitized").is_file()
    refuse = subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "lz4", "--built", str(san_built),
                             "--into", str(work / "san-stage")], capture_output=True, text=True)
    assert refuse.returncode != 0 and "sanitize" in (refuse.stderr + refuse.stdout).lower(), refuse.stderr

    # C smoke + plain-name clash at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text(
        r"""
        int LZ4_versionNumber(void) { return 4242; }
        """,
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <lz4.h>
        #include <lz4frame.h>
        #include <string.h>
        int LZ4_versionNumber(void);
        int main(void) {
            if (LZ4_versionNumber() != 4242) return 1;
            const char* msg = "hello lz4 vendored clash test hello lz4 vendored clash test";
            char comp[256];
            char out[256];
            size_t cn = LZ4F_compressFrame(comp, sizeof(comp), msg, strlen(msg), 0);
            if (LZ4F_isError(cn)) return 2;
            LZ4F_dctx* d = 0;
            if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION))) return 3;
            size_t dn = sizeof(out), sn = cn;
            size_t dr = LZ4F_decompress(d, out, &dn, comp, &sn, 0);
            LZ4F_freeDecompressionContext(d);
            if (LZ4F_isError(dr) || dn != strlen(msg) || memcmp(out, msg, dn) != 0) return 4;
            return 0;
        }
        """,
        encoding="utf-8",
    )
    # Wait: the user_c file calls unprefixed LZ4_versionNumber() AFTER #include <lz4.h>, which renames
    # LZ4_versionNumber unless called from a separate TU without lz4.h! Verify host_c calls plain name.
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        r"""
        int LZ4_versionNumber(void);
        int host_version(void) { return LZ4_versionNumber(); }
        """,
        encoding="utf-8",
    )
    user_c.write_text(
        r"""
        #include <lz4.h>
        #include <lz4frame.h>
        #include <string.h>
        int host_version(void);
        int main(void) {
            if (host_version() != 4242) return 1;
            if (LZ4_versionNumber() != LZ4_VERSION_NUMBER) return 2;
            const char* msg = "hello lz4 vendored clash test hello lz4 vendored clash test";
            char comp[256];
            char out[256];
            size_t cn = LZ4F_compressFrame(comp, sizeof(comp), msg, strlen(msg), 0);
            if (LZ4F_isError(cn)) return 3;
            LZ4F_dctx* d = 0;
            if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION))) return 4;
            size_t dn = sizeof(out), sn = cn;
            size_t dr = LZ4F_decompress(d, out, &dn, comp, &sn, 0);
            LZ4F_freeDecompressionContext(d);
            if (LZ4F_isError(dr) || dn != strlen(msg) || memcmp(out, msg, dn) != 0) return 5;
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
    print("test_vendor_lz4: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
