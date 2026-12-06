#!/usr/bin/env python3
"""TCP wire tap for recording SQL client <-> server byte streams into fuzz seed files
(`tests/fuzz/sql_{pg,mysql,tds}/seeds`).

Usage:
  python scripts/sql_wire_tap.py --listen 127.0.0.1:15432 --target 127.0.0.1:55432 --out-dir tests/fuzz/sql_pg/seeds
  python scripts/sql_wire_tap.py --listen 127.0.0.1:13306 --target 127.0.0.1:53306 --out-dir tests/fuzz/sql_mysql/seeds
  python scripts/sql_wire_tap.py --listen 127.0.0.1:11433 --target 127.0.0.1:51433 --out-dir tests/fuzz/sql_tds/seeds

Each proxied TCP connection writes:
- `conn_<id>_server.bin` (when `--direction` is `server` or `both`): concatenated server->client bytes.
- `conn_<id>_client.bin` (when `--direction` is `client` or `both`): concatenated client->server bytes.
- With `--chunks`, individual recv buffers are also saved as `conn_<id>_<dir>_<seq>.bin`.
"""
import argparse
import os
import socket
import sys
import threading


def parse_host_port(spec: str) -> tuple[str, int]:
    """Parses `HOST:PORT` (including `[::1]:PORT`) into `(host, port)`."""
    text = spec.strip()
    if text.startswith("["):
        end = text.find("]")
        if end == -1 or end + 1 >= len(text) or text[end + 1] != ":":
            raise ValueError(f"invalid host:port {spec!r}")
        host = text[1:end]
        port_s = text[end + 2:]
    else:
        idx = text.rfind(":")
        if idx <= 0:
            raise ValueError(f"invalid host:port {spec!r} (expected HOST:PORT)")
        host = text[:idx]
        port_s = text[idx + 1:]
    port = int(port_s)
    if port < 0 or port > 65535:
        raise ValueError(f"port out of range: {port}")
    return host, port


def pump(src: socket.socket, dst: socket.socket, stream_file, chunk_prefix: str | None,
         lock: threading.Lock, buf_size: int) -> None:
    seq = 0
    try:
        while True:
            data = src.recv(buf_size)
            if not data:
                break
            dst.sendall(data)
            if stream_file is not None:
                with lock:
                    stream_file.write(data)
                    stream_file.flush()
            if chunk_prefix is not None:
                chunk_path = f"{chunk_prefix}_{seq:04d}.bin"
                with open(chunk_path, "wb") as cf:
                    cf.write(data)
                seq += 1
    except OSError:
        pass
    finally:
        try:
            dst.shutdown(socket.SHUT_WR)
        except OSError:
            pass


def handle_connection(conn_id: int, client_sock: socket.socket, target: tuple[str, int],
                      out_dir: str, direction: str, chunks: bool, buf_size: int) -> None:
    server_sock = None
    c_file = None
    s_file = None
    try:
        client_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        server_sock = socket.create_connection(target, timeout=10)
        server_sock.settimeout(None)
        server_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        record_server = direction in ("server", "both")
        record_client = direction in ("client", "both")
        prefix = os.path.join(out_dir, f"conn_{conn_id:04d}")
        if record_server:
            s_file = open(f"{prefix}_server.bin", "wb")
        if record_client:
            c_file = open(f"{prefix}_client.bin", "wb")

        s_chunk = f"{prefix}_s" if (chunks and record_server) else None
        c_chunk = f"{prefix}_c" if (chunks and record_client) else None
        s_lock = threading.Lock()
        c_lock = threading.Lock()

        t_c2s = threading.Thread(
            target=pump,
            args=(client_sock, server_sock, c_file, c_chunk, c_lock, buf_size),
            daemon=True,
        )
        t_s2c = threading.Thread(
            target=pump,
            args=(server_sock, client_sock, s_file, s_chunk, s_lock, buf_size),
            daemon=True,
        )
        t_c2s.start()
        t_s2c.start()
        t_c2s.join()
        t_s2c.join()
    except OSError as exc:
        print(f"conn {conn_id}: {exc}", file=sys.stderr)
    finally:
        for fh in (c_file, s_file):
            if fh is not None:
                try:
                    fh.close()
                except OSError:
                    pass
        for sock in (client_sock, server_sock):
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass


def run_proxy(listen_addr: tuple[str, int], target_addr: tuple[str, int], out_dir: str,
              direction: str, chunks: bool, max_conns: int, buf_size: int) -> int:
    os.makedirs(out_dir, exist_ok=True)
    family = socket.AF_INET6 if ":" in listen_addr[0] else socket.AF_INET
    srv = socket.socket(family, socket.SOCK_STREAM)
    if os.name != "nt":
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(listen_addr)
    srv.listen(64)
    srv.settimeout(0.5)
    actual = srv.getsockname()
    print(f"sql_wire_tap: listening on {actual[0]}:{actual[1]} -> {target_addr[0]}:{target_addr[1]} "
          f"(dir={direction}, out={out_dir})", flush=True)

    threads = []
    conn_id = 0
    try:
        while max_conns == 0 or conn_id < max_conns:
            try:
                client_sock, _peer = srv.accept()
            except socket.timeout:
                continue
            conn_id += 1
            t = threading.Thread(
                target=handle_connection,
                args=(conn_id, client_sock, target_addr, out_dir, direction, chunks, buf_size),
                daemon=True,
            )
            t.start()
            threads.append(t)
    except KeyboardInterrupt:
        pass
    finally:
        try:
            srv.close()
        except OSError:
            pass
        for t in threads:
            t.join(timeout=2.0)
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--listen", required=True, metavar="HOST:PORT", help="local address to bind and accept on")
    ap.add_argument("--target", required=True, metavar="HOST:PORT", help="database server address to forward to")
    ap.add_argument("--out-dir", required=True, metavar="DIR", help="directory for recorded fuzz seed files")
    ap.add_argument("--direction", choices=("server", "client", "both"), default="server",
                    help="which traffic direction(s) to record (default: server)")
    ap.add_argument("--chunks", action="store_true",
                    help="also write each individual socket recv as a separate chunk seed file")
    ap.add_argument("--max-conns", type=int, default=0,
                    help="stop accepting after N connections (0 = run until Ctrl+C)")
    ap.add_argument("--buf-size", type=int, default=65536, help="socket read buffer size in bytes")
    args = ap.parse_args(argv)

    try:
        listen_addr = parse_host_port(args.listen)
        target_addr = parse_host_port(args.target)
    except ValueError as exc:
        ap.error(str(exc))
        return 2
    if target_addr[1] == 0:
        ap.error("--target port must be non-zero")
        return 2
    if args.buf_size <= 0:
        ap.error("--buf-size must be positive")
        return 2
    return run_proxy(listen_addr, target_addr, args.out_dir, args.direction,
                     args.chunks, args.max_conns, args.buf_size)


if __name__ == "__main__":
    sys.exit(main())
