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


def shard_spec():
    """(index, count) from CRUX_TEST_SHARD, or None when unset."""
    spec = os.environ.get('CRUX_TEST_SHARD')
    if not spec:
        return None
    try:
        index, count = (int(part) for part in spec.split('/'))
    except ValueError:
        raise SystemExit(f'CRUX_TEST_SHARD={spec!r}: want i/n')
    if count < 1 or not 0 <= index < count:
        raise SystemExit(f'CRUX_TEST_SHARD={spec!r}: want 0 <= i < n')
    return index, count


def pick(names):
    """This shard's part of a list of test names (sorted, i mod n); every name when unset (T2)."""
    spec = shard_spec()
    if spec is None:
        return list(names)
    index, count = spec
    return sorted(names)[index::count]


def load_tests(loader, tests, pattern):
    spec = shard_spec()
    if spec is None:
        return tests
    index, count = spec
    ordered = sorted(_flatten(tests), key=lambda test: test.id())
    return unittest.TestSuite(ordered[index::count])
