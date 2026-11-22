"""scripts/wsl_mirror.py (T1.2, D90): content-compared mirror into ~/tmp/crux-gates/, with the delete
guard (containment, no symlink follow, top-level build*/ kept). Usage: test_wsl_mirror.py [unittest args]"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "wsl_mirror.py"
sys.path.insert(0, str(ROOT / "scripts"))
import wsl_mirror  # noqa: E402

OLD = 1_000_000_000  # mtime (s) stamped on destination files to see whether a run rewrote them


def listing(*names):
    return b"".join(name.encode() + b"\0" for name in names)


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode())


def try_symlink(test, target, link, directory=False):
    try:
        os.symlink(target, link, target_is_directory=directory)
    except (OSError, NotImplementedError) as error:  # Windows without the symlink privilege
        test.skipTest(f"cannot create symlinks here: {error}")


class MirrorTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="wsl-mirror-test-")
        base = Path(self.temp.name).resolve()
        self.base = base
        self.src = base / "wt"
        self.root = base / "home" / "tmp" / "crux-gates"
        self.dst = self.root / "label" / "src"
        self.root.mkdir(parents=True)
        write(self.src / "a.txt", "alpha")
        write(self.src / "dir" / "b.txt", "beta")
        write(self.src / "dir" / "deep" / "c.txt", "gamma")

    def tearDown(self):
        self.temp.cleanup()

    def run_mirror(self, data, dst=None):
        return wsl_mirror.mirror(str(self.src), data, str(dst or self.dst), root=str(self.root))

    def stamp_old(self, *relative):
        for name in relative:
            os.utime(self.dst / name, (OLD, OLD))

    def mtime(self, name):
        return os.stat(self.dst / name).st_mtime

    def test_first_run_copies_every_listed_file(self):
        dst, counts = self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt"))
        self.assertEqual(dst, os.path.realpath(self.dst))
        self.assertEqual((self.dst / "dir" / "deep" / "c.txt").read_text(), "gamma")
        self.assertEqual(counts["written"], 3)
        self.assertEqual(counts["unchanged"], 0)

    def test_new_changed_deleted_and_unchanged_files(self):
        self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt"))
        self.stamp_old("a.txt", "dir/b.txt", "dir/deep/c.txt")
        write(self.src / "dir" / "b.txt", "beta2")             # changed (same dir, new content)
        write(self.src / "new.txt", "new")                     # new
        (self.src / "dir" / "deep" / "c.txt").unlink()         # deleted in the work tree, still listed
        _, counts = self.run_mirror(listing("a.txt", "dir/b.txt", "dir/deep/c.txt", "new.txt"))
        self.assertEqual(self.mtime("a.txt"), OLD, "unchanged file must keep its mtime")
        self.assertEqual((self.dst / "dir" / "b.txt").read_text(), "beta2")
        self.assertGreater(self.mtime("dir/b.txt"), OLD, "changed file gets the current mtime")
        self.assertEqual((self.dst / "new.txt").read_text(), "new")
        self.assertFalse((self.dst / "dir" / "deep" / "c.txt").exists())
        self.assertFalse((self.dst / "dir" / "deep").exists(), "emptied extra dir removed")
        self.assertEqual((counts["written"], counts["unchanged"]), (2, 1))

    def test_same_size_different_content_is_rewritten(self):
        self.run_mirror(listing("a.txt"))
        self.stamp_old("a.txt")
        write(self.src / "a.txt", "ALPHA")
        self.run_mirror(listing("a.txt"))
        self.assertEqual((self.dst / "a.txt").read_text(), "ALPHA")
        self.assertGreater(self.mtime("a.txt"), OLD)

    def test_unlisted_files_and_dirs_deleted_top_level_build_kept(self):
        self.run_mirror(listing("a.txt", "dir/b.txt"))
        write(self.dst / "stray.txt", "x")
        write(self.dst / "dir" / "stray.txt", "x")
        write(self.dst / "olddir" / "sub" / "x.txt", "x")
        write(self.dst / "build-linux" / "CMakeCache.txt", "cache")
        write(self.dst / "build-linux-tsan" / "obj" / "o.o", "obj")
        write(self.dst / "dir" / "build" / "nested.txt", "nested build dir is not top-level")
        _, counts = self.run_mirror(listing("a.txt", "dir/b.txt"))
        self.assertFalse((self.dst / "stray.txt").exists())
        self.assertFalse((self.dst / "dir" / "stray.txt").exists())
        self.assertFalse((self.dst / "olddir").exists())
        self.assertFalse((self.dst / "dir" / "build").exists())
        self.assertEqual((self.dst / "build-linux" / "CMakeCache.txt").read_text(), "cache")
        self.assertTrue((self.dst / "build-linux-tsan" / "obj" / "o.o").is_file())
        self.assertEqual(counts["deleted_files"], 4)

    def test_file_dir_conflicts_resolved(self):
        self.run_mirror(listing("a.txt", "dir/b.txt"))
        (self.src / "a.txt").unlink()
        write(self.src / "a.txt" / "inner.txt", "now a dir")   # file -> dir
        write(self.dst / "x", "file")
        for path in (self.dst / "dir").iterdir():
            path.unlink()
        (self.dst / "dir").rmdir()
        write(self.dst / "dir", "dir became a file in dst")     # dst file where a dir is wanted
        self.run_mirror(listing("a.txt/inner.txt", "dir/b.txt"))
        self.assertEqual((self.dst / "a.txt" / "inner.txt").read_text(), "now a dir")
        self.assertEqual((self.dst / "dir" / "b.txt").read_text(), "beta")

    # --- modes (T1.3 carry nit: drvfs reports every file executable, so the source's own bits mean nothing) ---
    @staticmethod
    def index(*entries):
        """`git ls-files -s -z` bytes for (mode, path) pairs."""
        return b"".join(f"{mode} {'0' * 40} 0\t{name}".encode() + b"\0" for mode, name in entries)

    def test_parse_modes_reads_git_ls_files_stage_output(self):
        modes = wsl_mirror.parse_modes(self.index(("100755", "scripts/run.sh"), ("100644", "a.txt")))
        self.assertEqual(modes, {("scripts", "run.sh"): "100755", ("a.txt",): "100644"})
        with self.assertRaises(wsl_mirror.GuardError):
            wsl_mirror.parse_modes(b"scripts/run.sh\0")

    def test_wanted_mode_follows_the_index_then_the_shebang(self):
        write(self.src / "tool.sh", "#!/bin/sh\n")
        write(self.src / "plain.sh", "echo hi\n")
        modes = {("tool.sh",): "100644", ("plain.sh",): "100755"}
        self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh"), ("tool.sh",), modes), 0o644,
                         "tracked 100644 stays 0644 even with a shebang")
        self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "plain.sh"), ("plain.sh",), modes), 0o755,
                         "tracked 100755 is executable without a shebang")
        self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh"), ("new.sh",), modes), 0o755,
                         "untracked: shebang decides")
        self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "plain.sh"), ("new.sh",), modes), 0o644)
        self.assertEqual(wsl_mirror.wanted_mode(str(self.src / "tool.sh")), 0o755, "no modes file: shebang decides")

    @unittest.skipIf(os.name == "nt", "POSIX permission bits")
    def test_mirrored_files_take_their_mode_from_the_index_not_the_source_bits(self):
        write(self.src / "run.sh", "#!/bin/sh\n")
        write(self.src / "untracked.sh", "#!/bin/sh\n")
        write(self.src / "data.txt", "d")
        for name in ("run.sh", "untracked.sh", "data.txt", "a.txt"):
            os.chmod(self.src / name, 0o777)                    # what drvfs shows: everything executable
        modes = self.index(("100755", "run.sh"), ("100644", "data.txt"), ("100644", "a.txt"))
        self.run_mirror_modes(listing("run.sh", "untracked.sh", "data.txt", "a.txt"), modes)
        got = {name: os.stat(self.dst / name).st_mode & 0o777 for name in ("run.sh", "untracked.sh", "data.txt", "a.txt")}
        self.assertEqual(got, {"run.sh": 0o755, "untracked.sh": 0o755, "data.txt": 0o644, "a.txt": 0o644})
        # An unchanged file whose index mode changed is chmod-ed in place (content kept, mtime kept).
        self.stamp_old("data.txt")
        self.run_mirror_modes(listing("run.sh", "untracked.sh", "data.txt", "a.txt"),
                              self.index(("100755", "data.txt"), ("100755", "run.sh"), ("100644", "a.txt")))
        self.assertEqual(os.stat(self.dst / "data.txt").st_mode & 0o777, 0o755)
        self.assertEqual(self.mtime("data.txt"), OLD)

    def run_mirror_modes(self, data, modes):
        return wsl_mirror.mirror(str(self.src), data, str(self.dst), root=str(self.root), modes_data=modes)

    # --- guards: each refuses before any change ---
    def assert_refused(self, data, dst=None):
        with self.assertRaises(wsl_mirror.GuardError):
            self.run_mirror(data, dst)

    def test_destination_outside_root_refused(self):
        outside = self.base / "elsewhere" / "src"
        write(outside / "victim.txt", "keep")
        self.assert_refused(listing("a.txt"), outside)
        self.assert_refused(listing("a.txt"), self.root / ".." / "escape")
        self.assert_refused(listing("a.txt"), self.root)  # the root itself is not a destination
        self.assertEqual((outside / "victim.txt").read_text(), "keep")
        self.assertFalse((self.root.parent / "escape").exists())

    def test_bad_list_entries_refused(self):
        for bad in ("../up.txt", "dir/../../x", "/abs.txt", "C:/abs.txt", "dir//b.txt", "./a.txt",
                    "build-linux/injected.txt", "build/x"):
            with self.subTest(bad=bad):
                self.assert_refused(listing("a.txt", bad))
        self.assertFalse(self.dst.exists(), "refused runs created nothing")

    def test_source_symlink_refused(self):
        try_symlink(self, str(self.src / "a.txt"), str(self.src / "link.txt"))
        self.assert_refused(listing("a.txt", "link.txt"))
        try_symlink(self, str(self.src / "dir"), str(self.src / "linkdir"), directory=True)
        self.assert_refused(listing("a.txt", "linkdir/b.txt"))
        self.assertFalse(self.dst.exists())

    def test_destination_symlink_never_followed(self):
        self.run_mirror(listing("a.txt", "dir/b.txt"))
        outside = self.base / "outside"
        write(outside / "victim.txt", "keep")
        try_symlink(self, str(outside), str(self.dst / "olddir"), directory=True)  # unlisted -> extra
        write(self.dst / "stray.txt", "would be deleted")
        self.assert_refused(listing("a.txt", "dir/b.txt"))
        self.assertEqual((outside / "victim.txt").read_text(), "keep")
        self.assertTrue((self.dst / "stray.txt").exists(), "nothing deleted on a refused run")

    def test_destination_itself_symlink_refused(self):
        outside = self.base / "outside"
        write(outside / "victim.txt", "keep")
        link = self.root / "label2"
        try_symlink(self, str(outside), str(link), directory=True)
        self.assert_refused(listing("a.txt"), link)                 # link itself
        self.assert_refused(listing("a.txt"), link / "src")         # resolves outside the root
        self.assertEqual(sorted(p.name for p in outside.iterdir()), ["victim.txt"])
        inside = self.root / "real" / "src"                         # a link even to a dir inside the root
        write(inside / "keep.txt", "keep")
        try_symlink(self, str(inside), str(self.root / "alias"), directory=True)
        self.assert_refused(listing("a.txt"), self.root / "alias")
        self.assertEqual((inside / "keep.txt").read_text(), "keep")


class CliTests(unittest.TestCase):
    """The command line uses ~/tmp/crux-gates/ (HOME / USERPROFILE redirected to a temp dir)."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="wsl-mirror-cli-")
        self.base = Path(self.temp.name).resolve()
        self.home = self.base / "home"
        (self.home / "tmp" / "crux-gates").mkdir(parents=True)
        self.src = self.base / "wt"
        write(self.src / "a.txt", "alpha")
        self.list = self.base / "files.nul"
        self.list.write_bytes(listing("a.txt"))
        self.env = dict(os.environ, HOME=str(self.home), USERPROFILE=str(self.home))

    def tearDown(self):
        self.temp.cleanup()

    def run_cli(self, dst, *extra):
        return subprocess.run([sys.executable, "-I", str(SCRIPT), "--src", str(self.src), "--list", str(self.list),
                               *extra, "--dst", dst], capture_output=True, text=True, env=self.env, timeout=60)

    def test_git_dir_marker_written_and_kept_across_runs(self):
        # The mirror has no .git; check_zed_grammar_pin.py reads the repository named in .crux-git-dir.
        git_dir = str(self.base / "repo" / ".git")
        result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", git_dir)
        self.assertEqual(result.returncode, 0, result.stderr)
        marker = self.home / "tmp" / "crux-gates" / "lbl" / "src" / ".crux-git-dir"
        self.assertEqual(marker.read_text(encoding="utf-8"), git_dir + "\n")
        result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", git_dir)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("0 deleted", result.stderr)
        self.assertTrue(marker.is_file())
        result = self.run_cli("~/tmp/crux-gates/lbl/src", "--git-dir", "relative/.git")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    @unittest.skipIf(os.name == "nt", "POSIX permission bits")
    def test_modes_flag_sets_the_exec_bit_from_the_index(self):
        modes = self.base / "modes.nul"
        modes.write_bytes(f"100755 {'0' * 40} 0\ta.txt".encode() + b"\0")
        result = self.run_cli("~/tmp/crux-gates/lbl/src", "--modes", str(modes))
        self.assertEqual(result.returncode, 0, result.stderr)
        target = self.home / "tmp" / "crux-gates" / "lbl" / "src" / "a.txt"
        self.assertEqual(os.stat(target).st_mode & 0o777, 0o755)
        bad = self.base / "bad.nul"
        bad.write_bytes(b"a.txt\0")
        result = self.run_cli("~/tmp/crux-gates/lbl/src", "--modes", str(bad))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    def test_tilde_destination_mirrors_and_prints_it(self):
        result = self.run_cli("~/tmp/crux-gates/lbl/src")
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = os.path.realpath(self.home / "tmp" / "crux-gates" / "lbl" / "src")
        self.assertEqual(result.stdout.strip().splitlines()[-1], expected)
        self.assertEqual((Path(expected) / "a.txt").read_text(), "alpha")
        self.assertIn("1 written", result.stderr)

    def test_outside_root_exits_2(self):
        outside = self.base / "outside"
        write(outside / "victim.txt", "keep")
        result = self.run_cli(str(outside))
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("refused", result.stderr)
        self.assertEqual((outside / "victim.txt").read_text(), "keep")


if __name__ == "__main__":
    unittest.main()
