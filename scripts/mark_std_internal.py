"""SO.2 D939: mark std-internal declarations `pub(std)` (re-runnable: marked lines are skipped).

Every top-level `pub` declaration of the OS backend modules (`std::sys::*` except the
`sys::windows::cmdline` leaf, whose `split` is the tested argv splitter) plus the D945 sibling-leaf
helpers. Usage: python -I scripts/mark_std_internal.py [--check]
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / 'stdlib' / 'std'
WHOLE = ['sys/posix.cx', 'sys/windows.cx', 'sys/rt.cx']
NAMED = {'sync/mutex.cx': ['key'], 'io/error.cx': ['os_error'], 'io/buffered.cx': ['after_last_newline']}
DECL = re.compile(r'^pub (?!import\b|\(std\))')


def mark(path, names=None):
    lines = path.read_text(encoding='utf-8').split('\n')
    changed = 0
    for k, line in enumerate(lines):
        if not DECL.match(line):
            continue
        if names is not None and not any(re.match(rf'^pub (\w+ )*fn {re.escape(n)}\b', line) for n in names):
            continue
        lines[k] = 'pub(std) ' + line[len('pub '):]
        changed += 1
    return '\n'.join(lines), changed


def main():
    check = '--check' in sys.argv[1:]
    todo = [(ROOT / p, None) for p in WHOLE] + [(ROOT / p, n) for p, n in NAMED.items()]
    total = 0
    for path, names in todo:
        text, changed = mark(path, names)
        total += changed
        if changed and not check:
            path.write_bytes(text.encode('utf-8'))
        if changed:
            print(f'{path.relative_to(ROOT.parent.parent).as_posix()}: {changed}')
    if check and total:
        sys.exit(1)
    print(f'{total} declaration(s) {"to mark" if check else "marked"}')


if __name__ == '__main__':
    main()
