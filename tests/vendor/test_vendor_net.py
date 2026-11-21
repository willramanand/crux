"""ctests vendor-nghttp2 / vendor-c-ares / vendor-curl (docs/architecture/vendored-c.md step 5).

Usage: python -I tests/vendor/test_vendor_net.py <lib> <work_dir> <cache_dir>   (lib = nghttp2 | c-ares | curl)

Fetch (cache hit after the first run) -> deps first (curl: aws-lc, nghttp2, c-ares into sibling dirs)
-> build (own two-pass rename) -> --check-symbols -> installed headers rename the API -> offline C
smoke (nghttp2: in-process client -> server HTTP/2 round trip + HPACK; c-ares: name from a local hosts
file, lookups "f", no network; curl: HTTP/1.1 GET of `localhost` (c-ares) from a 127.0.0.1 server in
this process + AWS-LC / nghttp2 / c-ares wiring + http/https-only protocol list) -> clash case: a
host stub defining the plain API names (`nghttp2_session_client_new` / `ares_init` / `curl_easy_init`)
links beside the prefixed archives, each caller reaching its own copy, at -O0 and -O2.
"""
import http.server
import shutil
import subprocess
import sys
import threading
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


# Per library: consumer defines, API names the prefix header must rename, the smoke file + its args
# + output marker, system libraries per OS, and the clash stub (host side, plain names) / user (vendored).
LIBS = {
    "nghttp2": {
        "defines": ["-DNGHTTP2_STATICLIB", "-DNGHTTP2_NO_SSIZE_T"],
        "api": ["nghttp2_session_client_new", "nghttp2_version", "nghttp2_submit_request2"],
        "smoke": "nghttp2_smoke.c",
        "marker": "nghttp2 smoke ok 1.66.0",
        "libs_windows": [], "libs_unix": [],
        "host_stub": r"""
int nghttp2_session_client_new(void** session, const void* callbacks, void* user) {
    (void)callbacks; (void)user; *session = (void*)0; return 4242; }
const char* nghttp2_version_str_host(void) { return "host-nghttp2-stub"; }
""",
        "host_call": "void* s; int host_ok = nghttp2_session_client_new(&s, 0, 0) == 4242;",
        "host_decl": "int nghttp2_session_client_new(void** session, const void* callbacks, void* user);",
        "user": r"""#include <nghttp2/nghttp2.h>
int vendored_ok(void) {
    nghttp2_session_callbacks* cb; nghttp2_session* s;
    if (nghttp2_session_callbacks_new(&cb) != 0) return 0;
    int rc = nghttp2_session_client_new(&s, cb, 0);
    if (rc != 0) return 0;
    nghttp2_session_del(s); nghttp2_session_callbacks_del(cb);
    return nghttp2_version(0)->version_num == 0x014200; }
""",
    },
    "curl": {
        "defines": ["-DCURL_STATICLIB", "-DCURL_DISABLE_TYPECHECK"],
        "api": ["curl_easy_init", "curl_easy_setopt", "curl_easy_perform", "curl_version_info"],
        "smoke": "curl_smoke.c",
        "marker": "curl smoke ok 8.14.1",
        "libs_windows": ["-lws2_32", "-ladvapi32", "-liphlpapi", "-lbcrypt", "-lcrypt32"],
        "libs_unix": ["-lpthread"],
        "host_stub": r"""
void* curl_easy_init(void) { return (void*)0x4242; }
""",
        "host_call": "int host_ok = curl_easy_init() == (void*)0x4242;",
        "host_decl": "void* curl_easy_init(void);",
        "user": r"""#include <curl/curl.h>
#include <string.h>
int vendored_ok(void) {
    CURL* easy = curl_easy_init();
    if (!easy || easy == (CURL*)0x4242) return 0;
    curl_easy_cleanup(easy);
    return strcmp(curl_version_info(CURLVERSION_NOW)->version, "8.14.1") == 0; }
""",
    },
    "c-ares": {
        "defines": ["-DCARES_STATICLIB"],
        "api": ["ares_init", "ares_getaddrinfo", "ares_library_init"],
        "smoke": "c_ares_smoke.c",
        "marker": "c-ares smoke ok 10.1.2.3 1.34.5",
        "libs_windows": ["-lws2_32", "-ladvapi32", "-liphlpapi"], "libs_unix": ["-lpthread"],
        "host_stub": r"""
int ares_init(void** channel) { *channel = (void*)0; return 4242; }
""",
        "host_call": "void* c; int host_ok = ares_init(&c) == 4242;",
        "host_decl": "int ares_init(void** channel);",
        "user": r"""#include <ares.h>
int vendored_ok(void) {
    if (ares_library_init(ARES_LIB_INIT_ALL) != ARES_SUCCESS) return 0;
    int version = 0; ares_version(&version);
    ares_library_cleanup();
    return version == 0x012205; }
""",
    },
}

HOST_MAIN = r"""#include <stdio.h>
{decl}
int vendored_ok(void);
int main(void) {{
    {call}
    int vendored = vendored_ok();
    printf("host %d vendored %d\n", host_ok, vendored);
    return host_ok && vendored ? 0 : 1;
}}
"""


def main():
    lib, work, cache = sys.argv[1], Path(sys.argv[2]).resolve(), Path(sys.argv[3]).resolve()
    spec = LIBS[lib]
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    env = vendor_c.msvc_environment()
    clang = vendor_c.find_tool(None, ["clang"])
    target = subprocess.run([clang, "-dumpmachine"], capture_output=True, text=True, env=env).stdout.strip()
    windows = "windows" in target
    manifest = vendor_c.read_manifest(vendor_c.lib_dir(lib))
    prefix = vendor_c.symbol_prefix(manifest)
    system_libs = spec["libs_windows" if windows else "libs_unix"]

    # Deps (curl -> aws-lc / nghttp2 / c-ares) build first into sibling dirs; link order = lib, deps.
    links = []
    for dep in vendor_c.read_recipe(vendor_c.lib_dir(lib)).get("deps", []):
        vendor_c.fetch(dep, str(cache), None, False)
        dep_archive = vendor_c.build(dep, work / dep, str(cache))
        extra = sorted(work.joinpath(dep).glob(f"{dep}-*-*.a"))  # aws-lc-ssl before aws-lc
        links += [str(p) for p in extra] + [str(dep_archive)]
    vendor_c.fetch(lib, str(cache), None, False)
    out = work / lib
    archive = vendor_c.build(lib, out, str(cache))
    links = [str(archive)] + links
    run = subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)],
                         capture_output=True, text=True)
    expect(f"--check-symbols {lib}", run.returncode == 0 and "symbols ok" in run.stdout, run.stdout + run.stderr)
    tag = lib.replace("-", "_")
    header = out / "include" / f"crux_{tag}_prefix.h"
    text = header.read_text(encoding="utf-8") if header.is_file() else ""
    for name in spec["api"]:
        expect(f"prefix header renames {name}", f"#define {name} {prefix}{name}" in text)
    nm = vendor_c.find_tool(None, ["llvm-nm"])
    defined = vendor_c.archive_symbols(nm, archive, "--defined-only")
    plain = sorted(n for n in defined if n in spec["api"])
    expect("no plain API name defined", not plain, " ".join(plain))
    cxx = sorted(n for n in defined if vendor_c.CXX_SYMBOL.match(n) and not vendor_c.COMDAT_CONSTANT.match(n))
    expect("archive is C only", not cxx, " ".join(cxx[:10]))

    args = []
    if lib == "c-ares":
        hosts = work / "hosts"
        hosts.write_text("10.1.2.3 crux-vendor-test.invalid\n", encoding="utf-8")
        # Own hosts file (ARES_OPT_HOSTS_FILE), lookups "f": never the system hosts file, never DNS.
        args = [str(hosts), "crux-vendor-test.invalid", "10.1.2.3"]
    server = None
    if lib == "curl":
        # Local HTTP/1.1 server on 127.0.0.1, ephemeral port, in this process: never the internet.
        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_GET(self):
                payload = b"crux-vendored-curl" if self.path == "/hello" else b"missing"
                self.send_response(200 if self.path == "/hello" else 404)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *args):
                pass
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        args = [f"http://localhost:{server.server_address[1]}/hello", "crux-vendored-curl"]
    exe = work / ("smoke.exe" if windows else "smoke")
    build = subprocess.run([clang, "-O1", *spec["defines"], "-I", str(out / "include"), str(HERE / spec["smoke"]),
                            *links, *system_libs, "-o", str(exe)], capture_output=True, text=True, env=env)
    if expect("smoke links", build.returncode == 0, build.stdout + build.stderr):
        run = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120)
        expect("smoke runs", run.returncode == 0 and spec["marker"] in run.stdout,
               f"rc {run.returncode}: {run.stdout}{run.stderr}")
    if server:
        server.shutdown()
        server.server_close()

    # Clash case: host-linked stub with the plain API names + prefixed archive in one program.
    (work / "host_stub.c").write_text(spec["host_stub"], encoding="utf-8")
    (work / "host_main.c").write_text(HOST_MAIN.format(decl=spec["host_decl"], call=spec["host_call"]),
                                      encoding="utf-8")
    (work / "vendored_user.c").write_text(spec["user"], encoding="utf-8")
    for level in ("-O0", "-O2"):
        exe = work / (f"clash{level}.exe" if windows else f"clash{level}")
        build = subprocess.run([clang, level, *spec["defines"], "-I", str(out / "include"),
                                str(work / "host_main.c"), str(work / "host_stub.c"), str(work / "vendored_user.c"),
                                *links, *system_libs, "-o", str(exe)], capture_output=True, text=True, env=env)
        if expect(f"clash links {level}", build.returncode == 0, build.stdout + build.stderr):
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
            expect(f"clash each caller its own copy {level}", run.returncode == 0
                   and run.stdout.startswith("host 1 vendored 1"), f"rc {run.returncode}: {run.stdout}{run.stderr}")

    if failures:
        print(f"test_vendor_net {lib}: {len(failures)} failed")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print(f"test_vendor_net {lib}: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
