"""Fast offline checks for the compiler's std vendor stage."""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

SCRIPTS = Path(__file__).resolve().parents[2] / "scripts"
sys.path.insert(0, str(SCRIPTS))
import stage_vendors  # noqa: E402
import vendor_c  # noqa: E402


def fixture_build(directory, out, cache):
    """Write small placeholders with the same archive names and dependency layout."""
    manifest = vendor_c.read_manifest(Path(directory))
    recipe = vendor_c.read_recipe(Path(directory))
    for dep in recipe.get("deps", []):
        if not (out.parent / dep / "include").is_dir():
            raise AssertionError(f"{dep} must precede {out.name}")
    (out / "include").mkdir(parents=True)
    for suffix in [""] + ["-" + entry["name"] for entry in recipe.get("archive", [])]:
        (out / f"{out.name}{suffix}-{manifest['version']}.a").write_bytes(b"fixture")


class VendorStage(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.stage = self.root / "vendor-stage"
        self.cache = self.root / "vendor-cache"

    def test_offline_by_default(self):
        result = subprocess.run([sys.executable, "-I", str(SCRIPTS / "stage_vendors.py"), str(self.root)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("--offline", result.stderr)
        self.assertFalse(self.stage.exists())

    def install_fixture(self, name):
        directory = vendor_c.VENDOR / name
        built = self.root / "built" / name
        fixture_build(directory, built, self.cache)
        return vendor_c.stage(str(directory), built, self.stage)

    def test_index_cannot_claim_a_local_archive(self):
        lib = self.install_fixture("argon2")
        local = lib / "argon2-local.a"
        local.write_bytes(b"private archive")
        index = lib / "ARCHIVES"
        edited = index.read_bytes() + b"argon2-local.a\n"
        index.write_bytes(edited)
        candidate = self.root / "candidate"
        candidate.mkdir()
        with self.assertRaises(vendor_c.Refused):
            stage_vendors.publish(candidate, self.stage)
        self.assertEqual(local.read_bytes(), b"private archive")
        self.assertEqual(index.read_bytes(), edited)
        self.assertTrue(candidate.is_dir())

    def test_edited_metadata_and_previous_stage_are_preserved(self):
        lib = self.install_fixture("aws-lc")
        for name in ("ARCHIVES", "DEPS", "NOTICE.txt"):
            path = lib / name
            original = path.read_bytes()
            path.write_bytes(original + b"local\n")
            with self.assertRaises(vendor_c.Refused):
                stage_vendors.check_destination(self.stage)
            self.assertEqual(path.read_bytes(), original + b"local\n")
            path.write_bytes(original)
        previous = self.stage.with_suffix(".previous")
        previous.mkdir()
        with self.assertRaises(vendor_c.Refused):
            stage_vendors.check_destination(self.stage)
        self.assertTrue(previous.is_dir())

    def test_reject_links_at_every_level(self):
        lib = self.install_fixture("argon2")
        for path in (lib / "ARCHIVES", next(lib.glob("*.a")), lib, self.stage):
            saved = self.root / "saved"
            path.rename(saved)
            try:
                path.symlink_to(saved, target_is_directory=saved.is_dir())
            except OSError as error:
                if os.name == "nt" and error.winerror == 1314:
                    self.skipTest("symbolic links need Windows Developer Mode")
                raise
            with self.assertRaises(vendor_c.Refused):
                stage_vendors.check_destination(self.stage)
            self.assertTrue(saved.exists())
            path.unlink()
            saved.rename(path)

    def test_reject_windows_reparse_point(self):
        self.stage.mkdir()
        junction = SimpleNamespace(st_mode=stat.S_IFDIR, st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
        original = Path.lstat
        with patch.object(Path, "lstat", lambda path: junction if path == self.stage else original(path)):
            with self.assertRaises(vendor_c.Refused):
                stage_vendors.check_destination(self.stage)

    def test_layout_refresh_and_failed_build(self):
        with patch.object(vendor_c, "fetch") as fetch, patch.object(vendor_c, "build", fixture_build):
            stage_vendors.stage_std(self.root, self.cache, True)
            self.assertEqual(fetch.call_count, len(stage_vendors.LIBRARIES))
            self.assertTrue(all(not call.kwargs["offline"] for call in fetch.call_args_list))
            bindings = {p.parent.name for p in vendor_c.VENDOR.glob("*/bind.toml")}
            self.assertEqual({p.name for p in self.stage.iterdir()}, bindings | {"c-ares"})
            self.assertEqual((self.stage / "ngtcp2/DEPS").read_text().splitlines(), ["aws-lc"])
            archives = (self.stage / "aws-lc/ARCHIVES").read_text().splitlines()
            self.assertTrue(archives[0].startswith("aws-lc-ssl-"))
            self.assertTrue((self.stage / "aws-lc" / archives[0]).is_file())
            archive = next((self.stage / "argon2").glob("*.a"))
            archive.write_bytes(b"old")

            # A later library fails after argon2 has already been staged in scratch.
            def fail_second(directory, out, cache):
                if out.name != "argon2":
                    raise vendor_c.Refused("failed")
                fixture_build(directory, out, cache)

            with patch.object(vendor_c, "build", fail_second):
                with self.assertRaises(vendor_c.Refused):
                    stage_vendors.stage_std(self.root, self.cache, False)
            self.assertEqual(archive.read_bytes(), b"old")
            stage_vendors.stage_std(self.root, self.cache, False)
            self.assertEqual(archive.read_bytes(), b"fixture")
            self.assertFalse(self.stage.with_suffix(".previous").exists())
            local = self.stage / "argon2/argon2-local.a"
            local.write_bytes(b"private archive")
            with self.assertRaisesRegex(vendor_c.Refused, "unexpected entry"):
                stage_vendors.stage_std(self.root, self.cache, False)
            self.assertEqual(local.read_bytes(), b"private archive")

    def test_dependency_must_name_a_recipe(self):
        (self.root / "recipe.toml").write_text('sources = ["test.c"]\ndeps = ["../outside"]\n')
        with self.assertRaisesRegex(vendor_c.Refused, "deps"):
            vendor_c.read_recipe(self.root)

    def test_keep_local_files_and_restore_on_failed_publish(self):
        self.stage.mkdir()
        local = self.stage / "local"
        local.write_text("user data")
        with self.assertRaisesRegex(vendor_c.Refused, "unexpected entry"):
            stage_vendors.publish(self.root / "missing", self.stage)
        self.assertEqual(local.read_text(), "user data")
        local.unlink()
        with self.assertRaises(FileNotFoundError):
            stage_vendors.publish(self.root / "missing", self.stage)
        self.assertTrue(self.stage.is_dir())

    def test_worker_limit(self):
        with patch.object(os, "cpu_count", return_value=4), patch.dict(os.environ, CRUX_BUILD_JOBS="2"):
            self.assertEqual(vendor_c.build_workers(), 2)
            os.environ["CRUX_BUILD_JOBS"] = "8"
            self.assertEqual(vendor_c.build_workers(), 4)
            for value in ("0", "-1", "two"):
                os.environ["CRUX_BUILD_JOBS"] = value
                with self.assertRaises(vendor_c.Refused):
                    vendor_c.build_workers()


if __name__ == "__main__":
    unittest.main()
