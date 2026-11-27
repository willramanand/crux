"""job_guard.die_with_me(): a harness's children die when the harness dies (Windows).

A parent harness spawns a child that never exits on its own, then the parent exits. Unguarded,
the child survives (the orphan `crux fmt` / `fmt-cx` case); guarded, Windows kills it when the
parent's job handle closes. Both runs are checked, so the probe itself is shown to detect orphans.
"""
import ctypes
import os
import pathlib
import subprocess
import sys
import unittest
from ctypes import wintypes

TESTS = pathlib.Path(__file__).resolve().parent
PARENT = (
    "import os, subprocess, sys\n"
    f"sys.path.insert(0, {str(TESTS)!r})\n"
    "import job_guard\n"
    "if sys.argv[1] == 'on': job_guard.die_with_me()\n"
    "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'],\n"
    "                         stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,\n"
    "                         stderr=subprocess.DEVNULL)\n"
    "print(child.pid, flush=True)\n"
    "os._exit(0)\n"
)


@unittest.skipUnless(os.name == "nt", "job objects are Windows-only")
class JobGuard(unittest.TestCase):
    def child_survives(self, mode):
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenProcess.restype = wintypes.HANDLE
        kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel32.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        kernel32.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
        kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
        run = subprocess.run([sys.executable, "-c", PARENT, mode], capture_output=True, text=True,
                             timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        pid = int(run.stdout.split()[0])
        # SYNCHRONIZE | PROCESS_TERMINATE; a dead, reaped pid fails to open = not alive.
        handle = kernel32.OpenProcess(0x00100000 | 0x0001, False, pid)
        if not handle:
            return False
        try:
            alive = kernel32.WaitForSingleObject(handle, 5000) != 0  # 0 = WAIT_OBJECT_0 (exited)
            if alive:
                kernel32.TerminateProcess(handle, 1)  # our own grandchild: clean up
            return alive
        finally:
            kernel32.CloseHandle(handle)

    def test_unguarded_child_is_orphaned(self):
        self.assertTrue(self.child_survives("off"))

    def test_guarded_child_dies_with_parent(self):
        self.assertFalse(self.child_survives("on"))


if __name__ == "__main__":
    unittest.main()
