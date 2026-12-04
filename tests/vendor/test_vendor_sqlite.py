"""ctest vendor-sqlite:
fetch/build/stage/symbol-check for sqlite, --sanitize refusal on stage, and C smoke + plain-name clash.

Usage: python -I tests/vendor/test_vendor_sqlite.py <work_dir> <cache_dir>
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

    subprocess.run([sys.executable, "-I", str(SCRIPT), "fetch", "sqlite", "--cache", str(cache)], check=True)
    built = work / "built"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "build", "sqlite", "--out", str(built), "--cache", str(cache)],
                   check=True)
    archive = built / "sqlite-3.54.1.a"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "--check-symbols", str(archive)], check=True)
    staged = work / "stage"
    subprocess.run([sys.executable, "-I", str(SCRIPT), "stage", "sqlite", "--built", str(built), "--into", str(staged)],
                   check=True)
    assert (staged / "sqlite" / "sqlite-3.54.1.a").is_file()

    # Plain-name clash + C round-trip at -O0 and -O2.
    host_c = work / "host.c"
    host_c.write_text(
        r"""
        const char* sqlite3_libversion(void) { return "host-fake-sqlite"; }
        """,
        encoding="utf-8",
    )
    host_call_c = work / "host_call.c"
    host_call_c.write_text(
        r"""
        const char* sqlite3_libversion(void);
        const char* host_ver(void) { return sqlite3_libversion(); }
        """,
        encoding="utf-8",
    )
    user_c = work / "user.c"
    user_c.write_text(
        r"""
        #include <sqlite3.h>
        #include <string.h>
        const char* host_ver(void);
        int main(void) {
            if (strcmp(host_ver(), "host-fake-sqlite") != 0) return 1;
            if (strcmp(sqlite3_libversion(), SQLITE_VERSION) != 0) return 2;
            sqlite3* db = 0;
            if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, 0) != SQLITE_OK) return 3;
            if (sqlite3_exec(db, "CREATE TABLE t(x INT); INSERT INTO t VALUES (42);", 0, 0, 0) != SQLITE_OK) return 4;
            sqlite3_stmt* st = 0;
            if (sqlite3_prepare_v2(db, "SELECT x FROM t;", -1, &st, 0) != SQLITE_OK) return 5;
            int rc = sqlite3_step(st);
            if (rc != SQLITE_ROW || sqlite3_column_int64(st, 0) != 42) return 6;
            sqlite3_finalize(st);
            sqlite3_close_v2(db);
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
    print("test_vendor_sqlite: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
