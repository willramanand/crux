"""Start / stop / inspect the throwaway server databases used by the std::sql ODBC conformance tests
and benchmarks (tests/sql_servers/docker-compose.yml: postgres:17, mysql:8.4, SQL Server 2022).

    python scripts/sql_servers.py up       # start, wait until every container is healthy
    python scripts/sql_servers.py down     # stop + remove containers (images kept)
    python scripts/sql_servers.py status   # container health + ODBC driver + connection string per backend

Never needed by the default test suite: live tests skip when a backend is unavailable.
"""
import argparse
import json
import os
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import sql_backends  # noqa: E402

COMPOSE = ["docker", "compose", "-f", sql_backends.COMPOSE_FILE]


def compose(*args, timeout=900):
    return subprocess.run(COMPOSE + list(args), capture_output=True, text=True, timeout=timeout, check=False)


def health():
    """{service: health or state} from `docker compose ps`."""
    r = compose("ps", "--all", "--format", "json", timeout=60)
    out = {}
    if r.returncode != 0:
        return out
    text = r.stdout.strip()
    rows = []
    if text.startswith("["):
        rows = json.loads(text)
    else:
        rows = [json.loads(line) for line in text.splitlines() if line.strip()]
    for row in rows:
        out[row.get("Service", "?")] = row.get("Health") or row.get("State", "?")
    return out


def up(wait_s):
    r = compose("up", "-d")
    if r.returncode != 0:
        print(r.stdout + r.stderr, file=sys.stderr)
        return 1
    deadline = time.monotonic() + wait_s
    while True:
        h = health()
        if h and all(v == "healthy" for v in h.values()):
            print("healthy:", ", ".join(sorted(h)))
            return 0
        if time.monotonic() > deadline:
            print("timed out waiting for healthy containers:", h, file=sys.stderr)
            return 1
        time.sleep(2)


def status():
    h = health()
    for backend in sql_backends.BACKENDS:
        s, reason = sql_backends.conn_str(backend)
        server = backend if backend in sql_backends.PORTS else None
        state = h.get(server, "-") if server else "-"
        print(f"{backend:14} container={state:10} {'ready' if s is not None else 'skip: ' + reason}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=("up", "down", "status"))
    ap.add_argument("--wait", type=int, default=300, help="seconds to wait for healthy containers (up)")
    args = ap.parse_args()
    if args.action == "up":
        return up(args.wait)
    if args.action == "down":
        r = compose("down")
        sys.stdout.write(r.stdout + r.stderr)
        return r.returncode
    return status()


if __name__ == "__main__":
    sys.exit(main())
