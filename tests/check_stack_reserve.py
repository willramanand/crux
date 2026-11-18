"""Checks that each Windows executable given reserves at least an 8 MiB main-thread stack.

Executables that run frontend code without run_on_frontend_stack (test drivers, fuzz harnesses,
the thread-start fallback) rely on main_thread_stack_size (src/stack.hpp); the Windows linker
default is 1 MiB. Usage: check_stack_reserve.py EXE...
"""

import struct
import sys

REQUIRED = 8 * 1024 * 1024


def stack_reserve(path):
    with open(path, "rb") as file:
        data = file.read(4096)
    if data[:2] != b"MZ":
        raise ValueError("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe : pe + 4] != b"PE\0\0":
        raise ValueError("missing PE signature")
    optional = pe + 24
    magic = struct.unpack_from("<H", data, optional)[0]
    if magic == 0x20B:  # PE32+: SizeOfStackReserve is a u64 at offset 72
        return struct.unpack_from("<Q", data, optional + 72)[0]
    if magic == 0x10B:  # PE32: a u32 at offset 72
        return struct.unpack_from("<I", data, optional + 72)[0]
    raise ValueError(f"unknown optional header magic {magic:#x}")


def main(paths):
    failures = 0
    for path in paths:
        reserve = stack_reserve(path)
        if reserve < REQUIRED:
            print(f"{path}: stack reserve {reserve} < {REQUIRED}")
            failures += 1
    print(f"checked {len(paths)} executables, {failures} below 8 MiB")
    return 1 if failures or not paths else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
