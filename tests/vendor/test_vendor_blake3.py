"""ctest vendor-blake3 (docs/architecture/vortex-net-crypto.md NC.3):
fetch/build/stage/symbol-check for BLAKE3 1.8.7 with per-file source_flags,
refusal of non-ISA source_flags and unknown recipe keys, C smoke + plain-name clash.

Usage: python -I tests/vendor/test_vendor_blake3.py <work_dir> <cache_dir>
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

    # Negative check 1: non-ISA flag in source_flags must be refused.
    bad_flags = work / "bad_flags" / "blake3"
    shutil.copytree(vendor_c.lib_dir("blake3"), bad_flags)
    recipe_path = bad_flags / "recipe.toml"
    recipe_text = recipe_path.read_text(encoding="utf-8")
    recipe_path.write_text(
        recipe_text.replace('"-msse2"', '"-O3"'),
        encoding="utf-8",
        newline="\n",
    )
    res_flag = subprocess.run(
        [sys.executable, "-I", str(SCRIPT), "--check", str(bad_flags), "--cache", str(cache)],
        capture_output=True,
        text=True,
    )
    assert res_flag.returncode != 0 and "source_flags" in (res_flag.stderr + res_flag.stdout), res_flag.stderr

    # Negative check 2: unknown recipe key must be refused.
    bad_key = work / "bad_key" / "blake3"
    shutil.copytree(vendor_c.lib_dir("blake3"), bad_key)
    (bad_key / "recipe.toml").write_text('unknown_setting = "oops"\n' + recipe_text, encoding="utf-8", newline="\n")
    res_key = subprocess.run(
        [sys.executable, "-I", str(SCRIPT), "--check", str(bad_key), "--cache", str(cache)],
        capture_output=True,
        text=True,
    )
    assert res_key.returncode != 0 and "unknown recipe key" in (res_key.stderr + res_key.stdout), res_key.stderr

    # Fetch + cold build + --check-symbols + stage.
    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "blake3", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "blake3", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "blake3-1.8.7.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "blake3", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "blake3" / "blake3-1.8.7.a").is_file()

    # C smoke + plain-name clash at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text("const char* blake3_version(void) { return \"host-blake3\"; }\n", encoding="utf-8")
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        "const char* blake3_version(void);\nconst char* host_b3_version(void) { return blake3_version(); }\n",
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <blake3.h>
        #include <stdint.h>
        #include <string.h>
        const char* host_b3_version(void);
        int main(void) {
            if (strcmp(host_b3_version(), "host-blake3") != 0) return 1;
            if (strcmp(blake3_version(), "1.8.7") != 0) return 2;
            static const uint8_t want_empty[32] = {
                0xaf,0x13,0x49,0xb9,0xf5,0xf9,0xa1,0xa6,0xa0,0x40,0x4d,0xea,0x36,0xdc,0xc9,0x49,
                0x9b,0xcb,0x25,0xc9,0xad,0xc1,0x12,0xb7,0xcc,0x9a,0x93,0xca,0xe4,0x1f,0x32,0x62
            };
            blake3_hasher h;
            blake3_hasher_init(&h);
            uint8_t out[32];
            blake3_hasher_finalize(&h, out, 32);
            if (memcmp(out, want_empty, 32) != 0) return 3;
            uint8_t key[32];
            for (int i = 0; i < 32; ++i) key[i] = (uint8_t)i;
            blake3_hasher_init_keyed(&h, key);
            blake3_hasher_update(&h, "abc", 3);
            uint8_t kout1[32], kout2[32];
            blake3_hasher_finalize(&h, kout1, 32);
            blake3_hasher_finalize_seek(&h, 0, kout2, 32);
            if (memcmp(kout1, kout2, 32) != 0) return 4;
            return 0;
        }
        """,
        encoding="utf-8",
    )
    for opt in ("-O0", "-O2"):
        exe = work / f"smoke_{opt[1:]}{EXE}"
        cmd = [
            clang, opt, "-I", str(built / "include"),
            str(user_c), str(host_call_c), str(host_c), str(archive), "-o", str(exe),
        ]
        subprocess.run(cmd, check=True, env=env)
        subprocess.run([str(exe)], check=True, env=env)

    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_blake3: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
