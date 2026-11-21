"""Harness WORK dir from a command-line argument (C batch 13).

ctest passes an absolute build-tree path. A relative one (say a test name typed where WORK goes:
`test_lsp.py crux doc_check_findings`) used to resolve against the caller's CWD, so a run from the
repo root left `doc_check_findings/lsp work-*` dirs in the tree. A relative WORK now lands under the
system temp dir instead, never the CWD.
"""
from pathlib import Path
import sys
import tempfile


def work_dir(arg):
    path = Path(arg)
    if not path.is_absolute():
        path = Path(tempfile.gettempdir()) / 'crux-test-work' / path
        print(f'note: relative WORK {arg!r} -> {path}', file=sys.stderr)
    path = path.resolve()
    path.mkdir(parents=True, exist_ok=True)
    return path
