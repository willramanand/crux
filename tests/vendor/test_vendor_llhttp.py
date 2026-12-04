"""ctest vendor-llhttp:
fetch/build/stage/symbol-check for llhttp, and C HTTP/1.1 smoke + plain-name clash.

Usage: python -I tests/vendor/test_vendor_llhttp.py <work_dir> <cache_dir>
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

    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "llhttp", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "llhttp", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "llhttp-9.5.0.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "llhttp", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "llhttp" / "llhttp-9.5.0.a").is_file()

    # Plain-name clash + C HTTP/1.1 smoke at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text(
        r"""
        const char* llhttp_errno_name(int err) { (void)err; return "host-fake-llhttp"; }
        """,
        encoding="utf-8",
    )
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        r"""
        const char* llhttp_errno_name(int err);
        const char* host_err(void) { return llhttp_errno_name(0); }
        """,
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <llhttp.h>
        #include <string.h>
        const char* host_err(void);
        static int g_done = 0;
        static int on_complete(llhttp_t* p) { (void)p; g_done = 1; return 0; }
        int main(void) {
            if (strcmp(host_err(), "host-fake-llhttp") != 0) return 1;
            llhttp_t parser;
            llhttp_settings_t settings;
            llhttp_settings_init(&settings);
            settings.on_message_complete = on_complete;
            llhttp_init(&parser, HTTP_REQUEST, &settings);
            const char* req = "GET /hello HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
            if (llhttp_execute(&parser, req, strlen(req)) != HPE_OK) return 2;
            if (!g_done || llhttp_get_method(&parser) != HTTP_GET) return 3;
            const char* bad = "GET /hello HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n";
            llhttp_init(&parser, HTTP_REQUEST, &settings);
            if (llhttp_execute(&parser, bad, strlen(bad)) == HPE_OK) return 4;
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
    print("test_vendor_llhttp: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
