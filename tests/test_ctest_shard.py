"""ctest shards cover every test exactly once (T2, gate-speed-t1.md `### T2`, D-T2.2 / D-T2.3):
tests/ctest_shard.py pick (conformance-*, ir-sink-equivalence-*, conformance-smoke-*) and
tests/test_manual.py shard_chapters (manual-doctest-*), against the real docs/manual chapters."""
import os
from pathlib import Path
import sys
import unittest

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))
import ctest_shard  # noqa: E402
import test_manual  # noqa: E402


class Shards(unittest.TestCase):
    def setUp(self):
        self.old = os.environ.pop("CRUX_TEST_SHARD", None)

    def tearDown(self):
        os.environ.pop("CRUX_TEST_SHARD", None)
        if self.old is not None:
            os.environ["CRUX_TEST_SHARD"] = self.old

    def each(self, count, function, items):
        parts = []
        for index in range(count):
            os.environ["CRUX_TEST_SHARD"] = f"{index}/{count}"
            parts.append(function(items))
        os.environ.pop("CRUX_TEST_SHARD")
        return parts

    def assert_partition(self, parts, items):
        flat = [item for part in parts for item in part]
        self.assertEqual(sorted(flat), sorted(items))  # every item once: no loss, no duplicate
        self.assertTrue(all(parts), parts)

    def test_pick_partitions_names(self):
        names = [f"CompilerTests.test_{i:03}" for i in range(50)]
        for count in (1, 3, 6, 8):
            self.assert_partition(self.each(count, ctest_shard.pick, names), names)
        self.assertEqual(ctest_shard.pick(names), names)

    def test_bad_spec_refused(self):
        for spec in ("3/3", "x", "1/0", "-1/2"):
            os.environ["CRUX_TEST_SHARD"] = spec
            with self.assertRaises(SystemExit):
                ctest_shard.pick(["a"])

    def test_manual_chapters_partition_and_balance(self):
        chapters = sorted((TESTS.parent / "docs" / "manual").glob("*.md"))
        self.assertGreater(len(chapters), 8)
        parts = self.each(4, test_manual.shard_chapters, chapters)
        self.assert_partition(parts, chapters)
        blocks = [sum(path.read_text(encoding="utf-8").count("```crux") for path in part) for part in parts]
        self.assertLess(max(blocks), 2 * min(blocks), blocks)
        self.assertEqual(test_manual.shard_chapters(chapters), chapters)


if __name__ == "__main__":
    unittest.main()
