"""ctest sharding for unittest files (gate-speed-t1.md `### 8`).

CRUX_TEST_SHARD=i/n keeps the tests whose position in the id-sorted list is i mod n, so the n
shards together run every test exactly once; unset runs them all. A test file opts in with
`load_tests = ctest_shard.load_tests`.
"""
import os
import unittest


def _flatten(suite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from _flatten(test)
        else:
            yield test


def load_tests(loader, tests, pattern):
    spec = os.environ.get('CRUX_TEST_SHARD')
    if not spec:
        return tests
    try:
        index, count = (int(part) for part in spec.split('/'))
    except ValueError:
        raise SystemExit(f'CRUX_TEST_SHARD={spec!r}: want i/n')
    if count < 1 or not 0 <= index < count:
        raise SystemExit(f'CRUX_TEST_SHARD={spec!r}: want 0 <= i < n')
    ordered = sorted(_flatten(tests), key=lambda test: test.id())
    return unittest.TestSuite(ordered[index::count])
