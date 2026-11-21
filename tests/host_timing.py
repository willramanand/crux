"""Load-robust timing for tests on a shared host (gate-speed-t1.md `### G2 load flake`).

- `SCALE` (CRUX_TEST_TIMEOUT_SCALE, >= 1, default 1) multiplies hang guards: waits for a message or a
  child process that normally take well under a second. scripts/gates.ps1 sets it from the Windows CPU
  load it samples before G2 / G3; ctest TIMEOUT stays the fixed outer bound, so a true hang still fails.
- `cpu_seconds(pid)` = user + kernel CPU time of a live process, for perf guards ("this request does
  bounded work"): CPU time barely moves when other processes take the cores, wall time does.
"""
import ctypes
import os
import sys
import time

SCALE = float(os.environ.get('CRUX_TEST_TIMEOUT_SCALE', '1'))
if not SCALE >= 1:
    raise SystemExit(f'CRUX_TEST_TIMEOUT_SCALE={SCALE}: must be >= 1')


def cpu_seconds(pid):
    """CPU seconds the process has used so far, or None when the platform gives no reading."""
    if sys.platform == 'win32':
        kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel32.OpenProcess.restype = ctypes.c_void_p
        handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not handle:
            return None
        try:
            times = [ctypes.c_ulonglong() for _ in range(4)]
            if not kernel32.GetProcessTimes(ctypes.c_void_p(handle), *(ctypes.byref(t) for t in times)):
                return None
            return (times[2].value + times[3].value) / 1e7  # kernel + user, 100 ns units
        finally:
            kernel32.CloseHandle(ctypes.c_void_p(handle))
    try:
        with open(f'/proc/{pid}/stat', encoding='ascii') as stat:
            fields = stat.read().rsplit(')', 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')
    except (OSError, ValueError, IndexError):
        return None


class Stopwatch:
    """Measures one block's cost in the process's CPU time, wall time where that is unavailable."""

    def __init__(self, pid):
        self.pid = pid

    def __enter__(self):
        self._wall = time.monotonic()
        self._cpu = cpu_seconds(self.pid)
        return self

    def __exit__(self, *exc):
        cpu = cpu_seconds(self.pid)
        self.cpu = self._cpu is not None and cpu is not None
        if self.cpu:
            self.seconds = cpu - self._cpu
        else:
            self.seconds = time.monotonic() - self._wall
            print(f'host_timing: no CPU reading for pid {self.pid}; Stopwatch fell back to wall time '
                  f'({self.seconds:.3f} s, load-sensitive)', file=sys.stderr)
        return False
