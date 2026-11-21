"""ctest vendor-aws-lc (docs/architecture/vendored-c.md step 4, slice 1): AWS-LC libcrypto.

Usage: python -I tests/vendor/test_vendor_aws_lc.py <work_dir> <cache_dir>

Fetch (cache hit after the first run) -> build (native BORINGSSL_PREFIX rename, asm by default D-C25; CRUX_VENDOR_ASM=0 = OPENSSL_NO_ASM)
-> --check-symbols -> installed headers rename the API -> C smoke (SHA-256 known answer, RAND_bytes,
AES-128-GCM round trip) -> clash case: a host OpenSSL-named stub (plain `SHA256`, `OpenSSL_version`)
links beside the prefixed archive, each caller reaching its own copy, at -O0 and -O2.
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

failures = []


def expect(name, condition, detail=""):
    print(("ok   " if condition else "FAIL ") + name)
    if not condition:
        failures.append(name)
        if detail:
            print(detail)
    return condition


# Host side: its own OpenSSL-named functions (plain names), no AWS-LC header in sight.
HOST_STUB = r"""#include <stddef.h>
#include <stdlib.h>
#include <string.h>
/* AWS-LC's weak allocator hook (ELF): renamed with the library, so the vendored copy never calls it;
   vendored_sha256_abc_ok() allocates through OPENSSL_malloc, which would abort here if captured. */
void* OPENSSL_memory_alloc(size_t n) { (void)n; abort(); }
unsigned char* SHA256(const unsigned char* data, size_t len, unsigned char* out) {
    (void)data; (void)len; memset(out, 0x5a, 32); return out; }
const char* OpenSSL_version(int which) { (void)which; return "host-openssl-stub"; }
"""
HOST_MAIN = r"""#include <stdio.h>
#include <string.h>
#include <stddef.h>
unsigned char* SHA256(const unsigned char* data, size_t len, unsigned char* out);
const char* OpenSSL_version(int which);
int vendored_sha256_abc_ok(void);
const char* vendored_version(void);
int main(void) {
    unsigned char out[32];
    SHA256((const unsigned char*)"abc", 3, out);
    int host_ok = out[0] == 0x5a && out[31] == 0x5a && strcmp(OpenSSL_version(0), "host-openssl-stub") == 0;
    printf("host %d vendored %d %s\n", host_ok, vendored_sha256_abc_ok(), vendored_version());
    return host_ok && vendored_sha256_abc_ok() ? 0 : 1;
}
"""
# Vendored side: installed headers, so the same API names resolve to the prefixed archive.
VENDORED_USER = r"""#include <openssl/crypto.h>
#include <openssl/mem.h>
#include <openssl/sha.h>
int vendored_sha256_abc_ok(void) {
    unsigned char d[SHA256_DIGEST_LENGTH];
    /* Heap path: OPENSSL_malloc consults the (renamed) OPENSSL_memory_alloc hook. */
    unsigned char* p = (unsigned char*)OPENSSL_malloc(64);
    if (p == NULL) return 0;
    p[0] = 'a'; p[1] = 'b'; p[2] = 'c';
    SHA256(p, 3, d);
    OPENSSL_free(p);
    return d[0] == 0xba && d[1] == 0x78 && d[31] == 0xad; }
const char* vendored_version(void) { return OpenSSL_version(OPENSSL_VERSION); }
"""


def main():
    work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    windows = "windows" in target
    manifest = vendor_c.read_manifest(vendor_c.lib_dir("aws-lc"))
    prefix = vendor_c.symbol_prefix(manifest)

    vendor_c.fetch("aws-lc", str(cache), None, False)
    out = work / "out"
    archive = vendor_c.build("aws-lc", out, str(cache))
    run = subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)],
                         capture_output=True, text=True)
    expect("--check-symbols aws-lc", run.returncode == 0 and "symbols ok" in run.stdout, run.stdout + run.stderr)
    expect("archive name", archive.name == f"aws-lc-{manifest['version']}.a")
    header = out / "include" / "crux_aws_lc_prefix.h"
    text = header.read_text(encoding="utf-8") if header.is_file() else ""
    expect("prefix header renames the API", f"#define SHA256 {prefix}SHA256" in text
           and f"#define EVP_AEAD_CTX_seal {prefix}EVP_AEAD_CTX_seal" in text, text[:400])
    sha_h = out / "include" / "openssl" / "sha.h"
    expect("installed openssl/ tree", sha_h.is_file()
           and sha_h.read_text(encoding="utf-8").startswith('#include "crux_aws_lc_prefix.h"'))
    evp_h = out / "include" / "openssl" / "evp.h"
    expect("compat self-define does not undo the rename", evp_h.is_file()
           and "#define EVP_MD_name EVP_MD_name" not in evp_h.read_text(encoding="utf-8"))
    defined = vendor_c.archive_symbols(vendor_c.find_tool(None, ["llvm-nm"]), archive, "--defined-only")
    expect("no plain SHA256 defined", "SHA256" not in defined and f"{prefix}SHA256" in defined)
    undefined = vendor_c.archive_symbols(vendor_c.find_tool(None, ["llvm-nm"]), archive, "--undefined-only")
    expect("weak allocator hook renamed", "OPENSSL_memory_alloc" not in undefined)
    system_libs = ["-lws2_32", "-ladvapi32"] if windows else ["-lpthread"]

    # libssl (slice 2, D-C24): own archive, C++ only inside bssl::crux_aws_lc_<maj>_<min>, no C++ runtime.
    ssl_archive = out / f"aws-lc-ssl-{manifest['version']}.a"
    run = subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(ssl_archive)],
                         capture_output=True, text=True)
    expect("--check-symbols aws-lc-ssl", run.returncode == 0 and "symbols ok" in run.stdout, run.stdout + run.stderr)
    nm = vendor_c.find_tool(None, ["llvm-nm"])
    ssl_undefined = vendor_c.archive_symbols(nm, ssl_archive, "--undefined-only")
    own = vendor_c.cxx_namespace_matcher("bssl", prefix)
    runtime = sorted(n for n in ssl_undefined if vendor_c.CXX_SYMBOL.match(n) and not own(n))
    expect("libssl references no C++ runtime", not runtime, " ".join(runtime[:10]))
    expect("libssl API renamed", f"#define SSL_new {prefix}SSL_new" in text)
    # The relaxed check still refuses a C++ runtime reference and a C++ name outside the namespace.
    expect("cxx namespace matcher", vendor_c.cxx_namespace_matcher("bssl", prefix)(
        f"?tls_new@{prefix.rstrip('_')}@bssl@@YA_NPEAUssl_st@@@Z") and not vendor_c.cxx_namespace_matcher(
        "bssl", prefix)("??2@YAPEAX_K@Z") and not vendor_c.cxx_namespace_matcher("bssl", prefix)("_Znwm"))
    exe = work / ("ssl_smoke.exe" if windows else "ssl_smoke")
    # Plain C driver (clang, not clang++): a C++ runtime need would fail this link.
    build = subprocess.run([clang, "-O1", "-I", str(out / "include"), str(HERE / "aws_lc_ssl_smoke.c"),
                            str(ssl_archive), str(archive), *system_libs, "-o", str(exe)],
                           capture_output=True, text=True, env=env)
    if expect("ssl smoke links (C driver)", build.returncode == 0, build.stdout + build.stderr):
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        expect("ssl smoke runs", run.returncode == 0 and "aws-lc ssl smoke ok" in run.stdout,
               f"rc {run.returncode}: {run.stdout}{run.stderr}")

    exe = work / ("smoke.exe" if windows else "smoke")
    build = subprocess.run([clang, "-O1", "-I", str(out / "include"), str(HERE / "aws_lc_smoke.c"), str(archive),
                            *system_libs, "-o", str(exe)], capture_output=True, text=True, env=env)
    if expect("smoke links", build.returncode == 0, build.stdout + build.stderr):
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        expect("smoke runs", run.returncode == 0 and "aws-lc smoke ok" in run.stdout,
               f"rc {run.returncode}: {run.stdout}{run.stderr}")

    # Clash case: host-linked OpenSSL-named stub + prefixed AWS-LC in one program.
    for name, body in (("host_stub.c", HOST_STUB), ("host_main.c", HOST_MAIN), ("vendored_user.c", VENDORED_USER)):
        (work / name).write_text(body, encoding="utf-8")
    for level in ("-O0", "-O2"):
        exe = work / (f"clash{level}.exe" if windows else f"clash{level}")
        build = subprocess.run([clang, level, "-I", str(out / "include"), str(work / "host_main.c"),
                                str(work / "host_stub.c"), str(work / "vendored_user.c"), str(archive),
                                *system_libs, "-o", str(exe)], capture_output=True, text=True, env=env)
        if expect(f"clash links {level}", build.returncode == 0, build.stdout + build.stderr):
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
            expect(f"clash each caller its own copy {level}", run.returncode == 0
                   and run.stdout.startswith("host 1 vendored 1 ") and "host-openssl-stub" not in
                   run.stdout.split("vendored 1 ", 1)[-1], f"rc {run.returncode}: {run.stdout}{run.stderr}")

    if failures:
        print(f"test_vendor_aws_lc: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_aws_lc: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
