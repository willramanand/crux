"""Fixtures for swapping only the compiler while a driver or worker stays on build A."""
import os
import shutil


def alternate_compiler(source, destination, build_id):
    # Replace the constant and section record together in a disposable copy.
    # Keep the binary size, mode and timestamp so metadata alone cannot distinguish B.
    image = source.read_bytes()
    old = build_id.encode("ascii")
    new = b"b" * 64 if old != b"b" * 64 else b"a" * 64
    if len(old) != len(new) or old not in image:
        raise AssertionError("compiler does not contain its reported build ID")
    destination.write_bytes(image.replace(old, new))
    shutil.copystat(source, destination)
    if ((source.stat().st_size, source.stat().st_mtime_ns) !=
            (destination.stat().st_size, destination.stat().st_mtime_ns)):
        raise AssertionError("alternate compiler metadata changed")
    return new.decode("ascii")


def daemon_environment(name):
    env = {**os.environ, "CLYNX_DAEMON_ID": name, "CLYNX_DAEMON_IDLE_SECS": "60",
           "CRUX_INTERNAL_BORROW_SMALL": "", "CLYNX_DAEMON_SOCKET": "", "CRUX_DAEMON_SOCKET": ""}
    for key in ("CLYNX_COMPILER", "CRUX_COMPILER"):
        env.pop(key, None)
    return env
