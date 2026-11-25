"""Git-tracked file listing that also works in the WSL gate mirror (which has no `.git`).

scripts/wsl_mirror.py writes `<root>/.crux-git-dir` (the worktree's git dir, as a path WSL can open); when
that marker exists the listing runs `git --git-dir=<marker> --work-tree=<root> ls-files`, otherwise plain
`git -C <root> ls-files`.
"""

import pathlib
import subprocess

GIT_DIR_MARKER = ".crux-git-dir"


def git_command(root, *args):
    root = pathlib.Path(root)
    marker = root / GIT_DIR_MARKER
    if marker.is_file():
        git_dir = marker.read_text(encoding="utf-8").strip()
        return ["git", f"--git-dir={git_dir}", f"--work-tree={root}", *args]
    return ["git", "-C", str(root), *args]


def tracked_names(root, patterns):
    """Repo-relative tracked paths (forward slashes) matching the pathspecs, in git order."""
    listed = subprocess.run(git_command(root, "ls-files", "-z", "--", *patterns),
                            capture_output=True, check=True).stdout.decode("utf-8")
    return [name for name in listed.split("\0") if name]
