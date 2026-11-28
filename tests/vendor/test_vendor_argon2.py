"""ctest vendor-argon2 (docs/architecture/vortex-net-crypto.md NC.4):
fetch/build/stage/symbol-check for phc-winner-argon2 20190702 (SSE2 opt.c baseline + C threads),
C smoke (RFC 9106 sec 5.3 Argon2id vector) + plain-name clash.

Usage: python -I tests/vendor/test_vendor_argon2.py <work_dir> <cache_dir>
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

    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "argon2", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "argon2", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "argon2-2019.07.02.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "argon2", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "argon2" / "argon2-2019.07.02.a").is_file()

    # C smoke + plain-name clash at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text('const char* argon2_type2string(int t, int u) { (void)t; (void)u; return "host-argon2"; }\n',
                      encoding="utf-8")
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        "const char* argon2_type2string(int t, int u);\n"
        "const char* host_a2_name(void) { return argon2_type2string(2, 0); }\n",
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <argon2.h>
        #include <stdint.h>
        #include <string.h>
        const char* host_a2_name(void);
        int main(void) {
            if (strcmp(host_a2_name(), "host-argon2") != 0) return 1;
            if (strcmp(argon2_type2string(Argon2_id, 0), "argon2id") != 0) return 2;
            uint8_t pwd[32], salt[16], secret[8], ad[12], out[32];
            memset(pwd, 1, sizeof(pwd));
            memset(salt, 2, sizeof(salt));
            memset(secret, 3, sizeof(secret));
            memset(ad, 4, sizeof(ad));
            argon2_context ctx = {
                out, 32, pwd, 32, salt, 16, secret, 8, ad, 12,
                3, 32, 4, 4, ARGON2_VERSION_13, NULL, NULL, ARGON2_DEFAULT_FLAGS
            };
            if (argon2_ctx(&ctx, Argon2_id) != ARGON2_OK) return 3;
            /* RFC 9106 sec 5.3 Argon2id exact tag */
            static const uint8_t want[32] = {
                0x0d,0x64,0x0d,0xf5,0x8d,0x78,0x76,0x6c,0x08,0xc0,0x37,0xa3,0x4a,0x8b,0x53,0xc9,
                0xd0,0x1e,0xf0,0x45,0x2d,0x75,0xb6,0x5e,0xb5,0x25,0x20,0xe9,0x6b,0x01,0xe6,0x59
            };
            if (memcmp(out, want, 32) != 0) return 4;
            return 0;
        }
        """,
        encoding="utf-8",
    )
    extra_link = [] if os.name == "nt" else ["-pthread"]
    for opt in ("-O0", "-O2"):
        exe = work / f"smoke_{opt[1:]}{EXE}"
        cmd = [
            clang, opt, "-I", str(built / "include"),
            str(user_c), str(host_call_c), str(host_c), str(archive), *extra_link, "-o", str(exe),
        ]
        subprocess.run(cmd, check=True, env=env)
        subprocess.run([str(exe)], check=True, env=env)

    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_argon2: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
