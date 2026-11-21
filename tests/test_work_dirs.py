"""Harnesses never leave files in the caller's CWD (C batch 13).

`test_lsp.py crux doc_check_findings ...` (a name where WORK goes) used to create
`doc_check_findings/lsp work-*` in the CWD; run from the repo root it dirtied the tree. Each
harness runs here from an empty CWD with a relative WORK and a missing test id (fails at once,
after the module top made WORK); the CWD must stay empty.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent
FAKE = str(TESTS / 'no-such-tool.exe')
# harness -> positional args before WORK
HARNESSES = {
    'test_lsp.py': [FAKE],
    'test_formatter.py': [FAKE],
    'test_project.py': [FAKE, FAKE],
    'test_compiler.py': [FAKE],
    'test_borrow_harness.py': [FAKE],
}
NAME = 'crux_work_dir_probe'


class WorkDirTests(unittest.TestCase):
    def test_relative_work_never_lands_in_the_cwd(self):
        for harness, before in HARNESSES.items():
            with self.subTest(harness=harness), tempfile.TemporaryDirectory() as cwd:
                subprocess.run([sys.executable, str(TESTS / harness), *before, NAME, 'NoSuch.test_missing'],
                               cwd=cwd, capture_output=True, timeout=120)
                self.assertEqual(sorted(p.name for p in Path(cwd).iterdir()), [], harness)
        shutil.rmtree(Path(tempfile.gettempdir()) / 'crux-test-work' / NAME, ignore_errors=True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
