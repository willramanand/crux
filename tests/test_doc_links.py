"""Self-test for scripts/check_doc_links.py bare doc-name rule (`name.md` in backticks, no path).

Usage: python -I tests/test_doc_links.py <work_dir>
Builds a tiny fake repo in work_dir: one real cited doc passes, one planted dead name fails.
"""
import os
import shutil
import subprocess
import sys

SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "scripts", "check_doc_links.py")


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)


def run(root):
    proc = subprocess.run([sys.executable, "-I", SCRIPT, root], capture_output=True, text=True)
    return proc.returncode, proc.stdout


def main():
    work = os.path.abspath(sys.argv[1])
    shutil.rmtree(work, ignore_errors=True)
    write(os.path.join(work, "docs", "architecture", "real-doc.md"), "# Real\n")
    write(os.path.join(work, "docs", "manual", "01-tour.md"), "# Tour\n")
    write(os.path.join(work, "ROADMAP.md"), "Planned: `future-doc.md`.\n")
    page = os.path.join(work, "docs", "architecture", "cite.md")
    write(page, "See `real-doc.md` \"Steps\" and `01-tour.md:3`.\n")
    code, out = run(work)
    if code != 0:
        print("FAIL: real names reported dead:\n" + out)
        return 1
    write(page, "See `real-doc.md` and `planted-dead.md` \"one copy\".\n")
    code, out = run(work)
    if code != 1 or "doc planted-dead.md" not in out or "real-doc.md" in out:
        print(f"FAIL: planted dead name not caught (exit {code}):\n" + out)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("test_doc_links: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
