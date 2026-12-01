"""ctest vendor-ngtcp2 (docs/architecture/vortex-net-crypto.md NC.6):
fetch/build(deps aws-lc)/symbol-check/stage ngtcp2 1.26.0 against prefixed AWS-LC headers,
run C smoke + plain-name clash at -O0 and -O2, and run upstream ngtcp2 munit unit tests.

Usage: python -I tests/vendor/test_vendor_ngtcp2.py <work_dir> <cache_dir>
"""
import concurrent.futures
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

UPSTREAM_TESTS = [
    "main.c",
    "ngtcp2_pkt_test.c",
    "ngtcp2_range_test.c",
    "ngtcp2_rob_test.c",
    "ngtcp2_rtb_test.c",
    "ngtcp2_acktr_test.c",
    "ngtcp2_transport_params_test.c",
    "ngtcp2_idtr_test.c",
    "ngtcp2_conn_test.c",
    "ngtcp2_ringbuf_test.c",
    "ngtcp2_conv_test.c",
    "ngtcp2_ksl_test.c",
    "ngtcp2_map_test.c",
    "ngtcp2_gaptr_test.c",
    "ngtcp2_vec_test.c",
    "ngtcp2_strm_test.c",
    "ngtcp2_pv_test.c",
    "ngtcp2_pmtud_test.c",
    "ngtcp2_str_test.c",
    "ngtcp2_tstamp_test.c",
    "ngtcp2_cc_test.c",
    "ngtcp2_qlog_test.c",
    "ngtcp2_wf_test.c",
    "ngtcp2_settings_test.c",
    "ngtcp2_callbacks_test.c",
    "ngtcp2_ppe_test.c",
    "ngtcp2_dcidtr_test.c",
    "ngtcp2_addr_test.c",
    "ngtcp2_pcg_test.c",
    "ngtcp2_ratelim_test.c",
    "ngtcp2_conn_info_test.c",
    "ngtcp2_cid_test.c",
    "ngtcp2_log_test.c",
    "ngtcp2_fmt_test.c",
    "ngtcp2_macro_test.c",
    "ngtcp2_test_helper.c",
    "munit/munit.c",
]


def main():
    work, cache = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    built_root = work / "built"
    built_root.mkdir(parents=True)
    clang = vendor_c.find_tool(None, ["clang"])
    env = vendor_c.msvc_environment()

    for lib in ("aws-lc", "ngtcp2"):
        subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", lib, "--cache", str(cache)], check=True)
        subprocess.run(
            [sys.executable, "-I", str(SCRIPT), "build", lib, "--out", str(built_root / lib), "--cache", str(cache)],
            check=True,
        )

    aws_dir = built_root / "aws-lc"
    ng_dir = built_root / "ngtcp2"
    ng_archive = ng_dir / "ngtcp2-1.26.0.a"
    ssl_archive = aws_dir / "aws-lc-ssl-5.12.0.a"
    crypto_archive = aws_dir / "aws-lc-5.12.0.a"

    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(ng_archive)], check=True)

    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "ngtcp2", "--built", str(ng_dir), "--into", str(staged)],
                   check=True)
    assert (staged / "ngtcp2" / "ngtcp2-1.26.0.a").is_file()
    assert (staged / "ngtcp2" / "DEPS").read_text(encoding="utf-8").strip() == "aws-lc"

    # C smoke + plain-name clash at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text(
        "int ngtcp2_version_num_host(void) { return 0x4242; }\n"
        "const void* ngtcp2_version(int least) { (void)least; return (const void*)0x1234; }\n",
        encoding="utf-8",
    )
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        "const void* ngtcp2_version(int least);\n"
        "int host_ngtcp2_clash_ok(void) { return ngtcp2_version(0) == (const void*)0x1234; }\n",
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <ngtcp2/ngtcp2.h>
        #include <ngtcp2/ngtcp2_crypto_boringssl.h>
        #include <openssl/ssl.h>
        #include <string.h>
        int host_ngtcp2_clash_ok(void);
        int main(void) {
            if (!host_ngtcp2_clash_ok()) return 1;
            const ngtcp2_info *info = ngtcp2_version(NGTCP2_VERSION_NUM);
            if (!info || info == (const ngtcp2_info *)0x1234) return 2;
            SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
            if (!ctx) return 3;
            if (ngtcp2_crypto_boringssl_configure_client_context(ctx) != 0) return 4;
            SSL_CTX_free(ctx);
            return 0;
        }
        """,
        encoding="utf-8",
    )
    sys_libs = ["-ladvapi32", "-lws2_32"] if os.name == "nt" else ["-lpthread"]
    common_defs = [
        "-DNGTCP2_STATICLIB",
        "-DNGTCP2_USE_GENERIC_SOCKADDR",
        "-DNGTCP2_AF_INET=2",
        "-DNGTCP2_AF_INET6=10",
    ]
    for opt in ("-O0", "-O2"):
        exe = work / f"smoke_{opt[1:]}{EXE}"
        cmd = [
            clang, opt, *common_defs,
            "-I", str(ng_dir / "include"), "-I", str(aws_dir / "include"),
            str(user_c), str(host_call_c), str(host_c),
            str(ng_archive), str(ssl_archive), str(crypto_archive),
            *sys_libs, "-o", str(exe),
        ]
        subprocess.run(cmd, check=True, env=env)
        subprocess.run([str(exe)], check=True, env=env)

    # Compile & run upstream ngtcp2 munit test suite against the prefixed archive.
    src_root = ng_dir / "src"
    test_obj_dir = work / "upstream_obj"
    test_obj_dir.mkdir()
    internal_hdr = src_root / "crux_ngtcp2_prefix_internal.h"
    test_defs = [
        *common_defs,
        "-include", str(internal_hdr),
        "-I", str(src_root / "lib"),
        "-I", str(src_root / "lib" / "includes"),
        "-I", str(src_root / "tests" / "munit"),
        "-D_CRT_SECURE_NO_WARNINGS" if os.name == "nt" else "-D_GNU_SOURCE",
        *(["-Dssize_t=__int64"] if os.name == "nt" else ["-DHAVE_UNISTD_H=1", "-DHAVE_ARPA_INET_H=1", "-DHAVE_NETINET_IN_H=1"]),
    ]

    def compile_test(rel):
        src_path = src_root / "tests" / rel
        obj_path = test_obj_dir / (rel.replace("/", "__") + ".o")
        cmd = [clang, "-O2", *test_defs, "-c", str(src_path), "-o", str(obj_path)]
        res = subprocess.run(cmd, capture_output=True, text=True, env=env)
        if res.returncode != 0:
            raise RuntimeError(f"failed compiling ngtcp2 test {rel}:\n{res.stderr}")
        return str(obj_path)

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
        objs = list(pool.map(compile_test, UPSTREAM_TESTS))

    upstream_exe = work / f"ngtcp2_upstream_tests{EXE}"
    subprocess.run([clang, "-O2", *objs, str(ng_archive), *sys_libs, "-o", str(upstream_exe)],
                   check=True, env=env)
    subprocess.run([str(upstream_exe)], check=True, env=env)

    shutil.rmtree(work, ignore_errors=True)
    print("test_vendor_ngtcp2: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
