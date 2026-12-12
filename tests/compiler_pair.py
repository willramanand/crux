"""Fixtures for swapping only the compiler while a driver or worker stays on build A."""
import mmap
import os
import shutil


def alternate_compiler(source, destination, build_id):
    # Replace the constant and section record together in a disposable copy.
    # Keep the binary size, mode and timestamp so metadata alone cannot distinguish B.
    old = build_id.encode("ascii")
    new = b"b" * 64 if old != b"b" * 64 else b"a" * 64
    shutil.copyfile(source, destination)
    with destination.open("r+b") as file, mmap.mmap(file.fileno(), 0) as image:
        offset = image.find(old)
        if len(old) != len(new) or offset < 0:
            raise AssertionError("compiler does not contain its reported build ID")
        while offset >= 0:
            image[offset:offset + len(old)] = new
            offset = image.find(old, offset + len(old))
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
