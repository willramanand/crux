"""vendor_core_math.py --check ties the MANIFEST to FUNCTIONS (h7-7f nit, so-0).

  python -I tests/vendor/test_vendor_core_math.py
"""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "vendor_core_math.py"
VENDORED = ROOT / "third_party" / "core-math"


class VendorCoreMathCheck(unittest.TestCase):
    def check(self, root):
        return subprocess.run([sys.executable, "-I", str(SCRIPT), "--check", str(root)],
                              capture_output=True, text=True)

    def test_tree_passes(self):
        result = self.check(VENDORED)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_file_deleted_with_its_manifest_line_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            copy = Path(temp) / "core-math"
            shutil.copytree(VENDORED, copy)
            (copy / "src/binary64/sinh/sinh.c").unlink()
            manifest = copy / "MANIFEST"
            lines = manifest.read_text(encoding="ascii").splitlines()
            manifest.write_text("\n".join(l for l in lines if "sinh/sinh.c" not in l) + "\n",
                                encoding="ascii", newline="\n")
            result = self.check(copy)
            self.assertEqual(result.returncode, 1, result.stdout)
            self.assertIn("not in MANIFEST: src/binary64/sinh/sinh.c", result.stderr)


if __name__ == "__main__":
    unittest.main()
