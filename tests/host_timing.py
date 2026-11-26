"""Load-robust timing for tests on a shared host (gate-speed-t1.md `### G2 load flake`).

- `SCALE` (CRUX_TEST_TIMEOUT_SCALE, >= 1, default 1) multiplies hang guards: waits for a message or a
  child process that normally take well under a second. scripts/gates.ps1 sets it from the Windows CPU
  load it samples before G2 / G3; each harness process also samples on its first SCALE read (lazy, so
  importers that never read it pay no 0.25 s sleep) and takes the max (D337). ctest TIMEOUT stays the
  fixed outer bound and SCALE <= MAX_SCALE when sampled, so a true hang still fails.
- `cpu_seconds(pid)` = user + kernel CPU time of a live process, for perf guards ("this request does
  bounded work"): CPU time barely moves when other processes take the cores, wall time does.
"""
import ctypes
import os
import sys
import time

MAX_SCALE = 4  # a true hang still fails: inner guards grow at most 4x, ctest TIMEOUT stays fixed


def scale_for_busy(busy):
    """Host CPU busy % -> hang-guard scale 1 (<= 25 %) .. 4 (>= 90 %), 0.1 steps. Same formula as
    scripts/gates.ps1 ConvertTo-TimeoutScale (tests/test_gates_timeout_scale.ps1 pins both)."""
    return round(1 + (MAX_SCALE - 1) * min(1.0, max(0.0, (busy - 25) / 65)), 1)


def host_busy_percent(interval=0.25):
    """Whole-host CPU busy % over `interval` seconds, or None when the platform gives no reading."""
    def sample():
        if sys.platform == 'win32':
            idle, kernel, user = (ctypes.c_ulonglong() for _ in range(3))
            if not ctypes.windll.kernel32.GetSystemTimes(ctypes.byref(idle), ctypes.byref(kernel),
                                                         ctypes.byref(user)):
                return None
            return idle.value, kernel.value + user.value  # kernel time includes idle time
        with open('/proc/stat', encoding='ascii') as stat:
            fields = [int(v) for v in stat.readline().split()[1:9]]
        return fields[3] + fields[4], sum(fields)  # idle + iowait, all
    try:
        first = sample()
        time.sleep(interval)
        second = sample()
    except (OSError, ValueError, IndexError, AttributeError):
        return None
    if first is None or second is None or second[1] <= first[1]:
        return None
    return 100.0 * (1 - (second[0] - first[0]) / (second[1] - first[1]))


def _scale():
    """D337: max of the scale gates.ps1 sampled before ctest started (env) and this harness process's
    own sample at import, so load that arrived mid-run (other ctest -j jobs, a Vortex build) is seen.
    The TSan build (D152 CRUX_SANITIZER_CPU_FACTOR, unset elsewhere) runs every compile 3-10x slower, so
    its hang guards grow by that factor too; the fixed ctest TIMEOUT still catches a true hang."""
    scale = float(os.environ.get('CRUX_TEST_TIMEOUT_SCALE', '1'))
    if not scale >= 1:
        raise SystemExit(f'CRUX_TEST_TIMEOUT_SCALE={scale}: must be >= 1')
    factor = float(os.environ.get('CRUX_SANITIZER_CPU_FACTOR', '1'))
    if not factor >= 1:
        raise SystemExit(f'CRUX_SANITIZER_CPU_FACTOR={factor}: must be >= 1')
    scale *= factor
    busy = host_busy_percent()
    return max(scale, scale_for_busy(busy)) if busy is not None else scale


def __getattr__(name):
    """`SCALE` is sampled on first read (PEP 562), not at import: the sample sleeps 0.25 s, so tools
    that import only cpu_seconds / Stopwatch pay nothing. Cached in the module dict after."""
    if name == 'SCALE':
        globals()['SCALE'] = value = _scale()
        return value
    raise AttributeError(f'module {__name__!r} has no attribute {name!r}')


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


_wall_fallback_logged = False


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
            global _wall_fallback_logged
            if _wall_fallback_logged:
                return False
            _wall_fallback_logged = True  # once per process: a CPU-less host would log every block
            print(f'host_timing: no CPU reading for pid {self.pid}; Stopwatch fell back to wall time '
                  f"({self.seconds:.3f} s, load-sensitive; logged once per process)", file=sys.stderr)
        return False
