"""scripts/host_lease.py: shared-host lease protocol (free / held / expired / corrupt, wait file,
renew refusal, release only of our own records). Usage: test_host_lease.py WORK [unittest args]"""
import datetime
import json
import os
from pathlib import Path
import shutil
import sys
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
WORK = Path(sys.argv[1]).resolve()
sys.argv[1:] = sys.argv[2:]
sys.path.insert(0, str(ROOT / "scripts"))
import host_lease  # noqa: E402


def quiet(_message):
    pass


def atomic_write(path, content):
    """Stand-in peer write: temp file + rename, so a concurrent acquire never reads a half-written
    (e.g. just truncated, empty) file - which it would rightly treat as corrupt = free."""
    data = content.encode() if isinstance(content, str) else content
    temp = path.with_name(f"{path.name}.test-{threading.get_ident()}.tmp")
    temp.write_bytes(data)
    host_lease._retry(lambda: os.replace(temp, path))


class LeaseTests(unittest.TestCase):
    def setUp(self):
        if WORK.exists():
            shutil.rmtree(WORK)
        WORK.mkdir(parents=True)
        host_lease._presumed_gone.clear()
        self.thread_errors = []  # an exception in a helper thread fails the test (not just a printout)
        self.hook, threading.excepthook = threading.excepthook, lambda info: self.thread_errors.append(
            f"{info.exc_type.__name__}: {info.exc_value}")
        self.path = WORK / "host-lease.json"
        self.wait = WORK / "host-lease.wait.json"

    def tearDown(self):
        threading.excepthook = self.hook
        self.assertEqual(self.thread_errors, [], "helper thread raised")

    def put(self, owner, minutes):
        start = host_lease.now()
        atomic_write(self.path, json.dumps({"owner": owner, "purpose": "test", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(minutes=minutes))}))

    def test_missing_lease_is_free(self):
        record = host_lease.acquire(self.path, "crux", 30, "bench", log=quiet)
        self.assertEqual(json.loads(self.path.read_text()), record)
        until = host_lease.parse(record["until"]) - host_lease.parse(record["start"])
        self.assertEqual(until, datetime.timedelta(minutes=30))
        self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"], "no temp files left")

    def test_minutes_capped_at_sixty(self):
        record = host_lease.acquire(self.path, "crux", 600, "bench", log=quiet)
        span = host_lease.parse(record["until"]) - host_lease.parse(record["start"])
        self.assertEqual(span, datetime.timedelta(minutes=60))

    def test_corrupt_lease_is_free_and_logged(self):
        logged = []
        for text in ("{not json", "[]", '{"owner": "vortex", "until": "yesterday"}', ""):
            with self.subTest(text=text):
                atomic_write(self.path, text)
                logged.clear()
                self.assertIsNotNone(host_lease.acquire(self.path, "crux", 5, "bench", log=logged.append))
                self.assertTrue(any("ignoring" in line for line in logged), logged)
                self.assertEqual(json.loads(self.path.read_text())["owner"], "crux")

    def test_expired_lease_is_free(self):
        self.put("vortex", -1)
        self.assertIsNotNone(host_lease.acquire(self.path, "crux", 5, "bench", max_wait=0, log=quiet))

    def test_active_lease_of_other_blocks_and_announces_wait(self):
        self.put("vortex", 10)
        self.assertIsNone(host_lease.acquire(self.path, "crux", 5, "bench", poll=0.05, max_wait=0.2, log=quiet))
        self.assertEqual(json.loads(self.path.read_text())["owner"], "vortex", "never steals an active lease")
        self.assertFalse(self.wait.exists(), "gave up: wait file withdrawn")

    def test_waits_until_released(self):
        self.put("vortex", 10)
        seen = {}

        def other_side():
            while not self.wait.exists():
                time.sleep(0.01)
            seen["wait"] = host_lease.read(self.wait, log=quiet)
            self.assertTrue(host_lease.someone_waiting(self.path, "vortex", log=quiet))
            host_lease.release(self.path, "vortex", log=quiet)
        thread = threading.Thread(target=other_side)
        thread.start()
        record = host_lease.acquire(self.path, "crux", 5, "bench", poll=0.05, max_wait=30, log=quiet)
        thread.join()
        self.assertEqual(record["owner"], "crux")
        self.assertEqual(seen["wait"]["owner"], "crux")
        self.assertFalse(self.wait.exists(), "our wait file is removed once we hold the lease")

    def test_renew_refused_while_other_waits(self):
        host_lease.acquire(self.path, "crux", 5, "bench", log=quiet)
        self.assertIsNotNone(host_lease.renew(self.path, "crux", 5, "bench", log=quiet))
        atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
        self.assertIsNone(host_lease.renew(self.path, "crux", 5, "bench", log=quiet))

    def test_release_only_own_records(self):
        self.put("vortex", 10)
        atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
        host_lease.release(self.path, "crux", log=quiet)
        self.assertTrue(self.path.exists() and self.wait.exists())
        host_lease.release(self.path, "vortex", log=quiet)
        self.assertFalse(self.path.exists() or self.wait.exists())

    def test_yield_lets_the_waiter_in(self):
        """Renew refused -> release -> queue again: the waiting owner must get the host first."""
        order = []
        host_lease.acquire(self.path, "crux-a", 30, "bench", log=quiet)

        def other_side():
            record = host_lease.acquire(self.path, "vortex", 30, "build", poll=0.2, max_wait=20, log=quiet)
            order.append(("vortex", record is not None))
            time.sleep(0.3)
            host_lease.release(self.path, "vortex", log=quiet)
        thread = threading.Thread(target=other_side)
        thread.start()
        deadline = time.monotonic() + 10
        while not host_lease.someone_waiting(self.path, "crux-a", log=quiet) and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertIsNone(host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet), "renew refused")
        host_lease.release(self.path, "crux-a", log=quiet)
        record = host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.2, max_wait=20, log=quiet)
        order.append(("crux-a", record is not None))
        thread.join()
        self.assertEqual(order, [("vortex", True), ("crux-a", True)])

    def test_stale_lease_has_one_winner(self):
        for trial in range(40):
            with self.subTest(trial=trial):
                self.put("vortex", -1)
                barrier = threading.Barrier(2)
                won = []

                def contender(name):
                    barrier.wait()
                    won.append(host_lease.acquire(self.path, name, 5, "bench", poll=0.01, max_wait=0, log=quiet))
                threads = [threading.Thread(target=contender, args=(f"crux-{i}",)) for i in range(2)]
                for thread in threads:
                    thread.start()
                for thread in threads:
                    thread.join()
                winners = [r for r in won if r is not None]
                self.assertEqual(len(winners), 1, won)
                self.assertEqual(host_lease.read(self.path, log=quiet), winners[0])
                self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"], "no temp / tomb")

    def test_release_never_deletes_a_takeover(self):
        """Our lease is taken over between the owner check and the delete: the new lease survives."""
        host_lease.acquire(self.path, "crux-a", 5, "bench", log=quiet)
        original = host_lease._decode
        path = self.path

        def takeover_after_check(raw, where, log):
            result = original(raw, where, log)
            if Path(where) == path:
                self.put("vortex", 10)
            return result
        host_lease._decode = takeover_after_check
        try:
            host_lease.release(self.path, "crux-a", log=quiet)
        finally:
            host_lease._decode = original
        self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "vortex")

    def test_until_capped_at_start_plus_sixty(self):
        start = host_lease.now()
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(hours=10))}))
        self.assertIsNotNone(host_lease.holder(self.path, log=quiet), "capped, still within 60 min")
        start -= datetime.timedelta(hours=2)
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(hours=10))}))
        logged = []
        self.assertIsNone(host_lease.holder(self.path, log=logged.append), "capped at start + 60 min: expired")
        self.assertTrue(any("capped" in line for line in logged), logged)

    def test_wait_file_reasserted_but_never_clobbered(self):
        self.put("vortex", 10)
        atomic_write(self.wait, json.dumps({"owner": "other", "since": host_lease.stamp(host_lease.now())}))
        seen = []

        def other_withdraws():
            time.sleep(0.15)
            seen.append(host_lease.read(self.wait, log=quiet)["owner"])
            self.wait.unlink()
            deadline = time.monotonic() + 5
            while not self.wait.exists() and time.monotonic() < deadline:
                time.sleep(0.01)
            seen.append(host_lease.read(self.wait, log=quiet)["owner"])
        thread = threading.Thread(target=other_withdraws)
        thread.start()
        host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.05, max_wait=1.0, log=quiet)
        thread.join()
        self.assertEqual(seen, ["other", "crux-a"])

    def waiting(self, owner, poll_s):
        atomic_write(self.wait, json.dumps({"owner": owner, "since": host_lease.stamp(host_lease.now()),
                                         "poll_s": poll_s}))

    def test_backoff_for_a_silent_waiter_is_bounded(self):
        self.waiting("vortex", 0.1)
        silent = self.wait.read_bytes()
        logged = []
        begin = time.monotonic()
        record = host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.1, log=logged.append)
        elapsed = time.monotonic() - begin
        self.assertIsNotNone(record)
        self.assertGreaterEqual(elapsed, 0.3)
        self.assertLess(elapsed, 5)
        self.assertTrue(any("presumed gone" in line for line in logged), logged)
        host_lease.release(self.path, "crux-a", log=quiet)
        atomic_write(self.wait, silent)  # the same stale record shows up again (e.g. removal raced)
        logged.clear()
        host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.1, log=logged.append)
        self.assertFalse(any("letting it go first" in line for line in logged),
                         f"same silent waiter: no second back-off: {logged}")

    def test_waiter_without_poll_gets_the_default_window(self):
        """A wait record without poll_s (older or foreign writer) is given DEFAULT_POLL_S (scaled here)."""
        atomic_write(self.wait, json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
        default = host_lease.DEFAULT_POLL_S
        host_lease.DEFAULT_POLL_S = 0.5
        try:
            logged = []
            begin = time.monotonic()
            record = host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.05, slack=0.1, log=logged.append)
            elapsed = time.monotonic() - begin
        finally:
            host_lease.DEFAULT_POLL_S = default
        self.assertIsNotNone(record)
        self.assertGreaterEqual(elapsed, 1.0, "window 2 * 0.5 + 0.1, not 2 * own 0.05 poll + 0.1")
        self.assertTrue(any("presumed gone" in line for line in logged), logged)

    def test_dead_waiter_does_not_starve_a_live_one(self):
        """A hard-killed waiter's file stays up. Once the holder presumes it gone, a live third party
        must be able to queue and get the host (not be locked out while the holder renews freely)."""
        self.waiting("crux-dead", 0.1)
        self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.1, slack=0.1, log=quiet))
        got = {}

        def live_waiter():
            got["b"] = host_lease.acquire(self.path, "vortex", 30, "build", poll=0.1, slack=0.1, max_wait=3,
                                          log=quiet)
        thread = threading.Thread(target=live_waiter)
        thread.start()
        deadline = time.monotonic() + 4
        while thread.is_alive() and time.monotonic() < deadline:  # crux-a's bench: renew before each build
            if host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet) is None:
                host_lease.release(self.path, "crux-a", log=quiet)  # yield
                break
            time.sleep(0.05)
        thread.join()
        self.assertIsNotNone(got.get("b"), "live waiter got the host")
        self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "vortex")

    def test_slow_polling_waiter_is_not_presumed_gone(self):
        """The back-off window follows the waiter's stated poll, not just our own faster one."""
        host_lease.acquire(self.path, "crux-a", 30, "bench", log=quiet)
        got = {}

        def slow_waiter():
            got["b"] = host_lease.acquire(self.path, "vortex", 30, "build", poll=1.5, slack=0.1, max_wait=10,
                                          log=quiet)
            host_lease.release(self.path, "vortex", log=quiet)
        thread = threading.Thread(target=slow_waiter)
        thread.start()
        deadline = time.monotonic() + 5
        while not self.wait.exists() and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertEqual(host_lease.read(self.wait, log=quiet).get("poll_s"), 1.5, "waiter states its poll")
        host_lease.release(self.path, "crux-a", log=quiet)  # yield right after its poll: next one in 1.5 s
        logged = []
        record = host_lease.acquire(self.path, "crux-a", 30, "bench", poll=0.05, slack=0.1, max_wait=15,
                                    log=logged.append)
        thread.join()
        self.assertIsNotNone(got.get("b"), "slow waiter got the host first")
        self.assertIsNotNone(record)
        self.assertFalse(any("presumed gone" in line for line in logged), logged)

    def test_waiter_poll_is_bounded(self):
        self.assertEqual(host_lease._waiter_poll({"poll_s": 1e12}), host_lease.MAX_POLL_S)
        for bad in (None, {}, {"poll_s": -1}, {"poll_s": "5"}, {"poll_s": True}, {"poll_s": float("nan")}):
            with self.subTest(bad=bad):
                self.assertEqual(host_lease._waiter_poll(bad), host_lease.DEFAULT_POLL_S)

    def test_changed_wait_record_restarts_the_backoff(self):
        """The record is swapped at acquire's first look after it started deferring (inside its own
        loop, no helper thread), so no scheduling stall can let the first window expire unseen."""
        self.waiting("vortex", 0.1)
        logged = []
        swapped = []
        original = host_lease._waiting

        def swap_then_look(*args):
            if not swapped and any("letting it go first" in line for line in logged):
                self.waiting("other", 0.1)
                swapped.append(time.monotonic())
            return original(*args)
        host_lease._waiting = swap_then_look
        try:
            host_lease.acquire(self.path, "crux-a", 5, "bench", poll=0.1, slack=0.6, log=logged.append)
        finally:
            host_lease._waiting = original
        done = time.monotonic()
        self.assertEqual(len(swapped), 1)
        self.assertGreaterEqual(done - swapped[0], 0.8, "window (2 * 0.1 + 0.6 s) restarted at the swap")
        self.assertEqual(sum("letting it go first" in line for line in logged), 2, logged)
        self.assertTrue(any("other did not take" in line for line in logged), logged)
        self.assertFalse(self.wait.exists())

    def test_future_start_is_invalid(self):
        start = host_lease.now() + datetime.timedelta(days=365 * 70)
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
        logged = []
        self.assertIsNone(host_lease.holder(self.path, log=logged.append), "start in 2096: free")
        self.assertTrue(any("future" in line for line in logged), logged)
        start = host_lease.now() + datetime.timedelta(minutes=2)
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
        self.assertIsNotNone(host_lease.holder(self.path, log=quiet), "2 min skew tolerated")
        self.assertIsNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet))
        self.path.unlink()
        start = host_lease.now() + datetime.timedelta(days=365 * 70)
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(start + datetime.timedelta(minutes=30))}))
        self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet),
                             "a future lease is taken over like a stale one")

    def renew_with_left(self, left):
        """Renew our lease with `left` remaining; returns (record, number of rename-over calls)."""
        start = host_lease.now() - datetime.timedelta(minutes=5)
        atomic_write(self.path, json.dumps({"owner": "crux-a", "purpose": "bench", "start": host_lease.stamp(start),
                                         "until": host_lease.stamp(host_lease.now() + left)}))
        original = host_lease._replace
        replaced = []
        host_lease._replace = lambda *a: (replaced.append(a), original(*a))
        try:
            record = host_lease.renew(self.path, "crux-a", 30, "bench", log=quiet)
        finally:
            host_lease._replace = original
        self.assertEqual(host_lease.read(self.path, log=quiet), record)
        self.assertEqual(sorted(p.name for p in WORK.iterdir()), ["host-lease.json"])
        return record, len(replaced)

    def test_renew_near_expiry_never_renames_over(self):
        """A peer whose clock runs up to FUTURE_START (5 min) ahead may already see our lease expire
        and take it over; within that much of expiry our renewal must go through the tombstone check
        (and fail on a takeover), never silently rename over its lease."""
        for left in (datetime.timedelta(seconds=10), datetime.timedelta(minutes=4),
                     host_lease.FUTURE_START + datetime.timedelta(seconds=30)):
            with self.subTest(left=left):
                self.assertEqual(self.renew_with_left(left)[1], 0, "renewed via tombstone + link")
        self.assertEqual(self.renew_with_left(datetime.timedelta(minutes=20))[1], 1, "far from expiry: rename")

    def test_stamps_need_a_utc_offset(self):
        """Windows and WSL may run in different time zones: a stamp without an offset is ambiguous,
        so the lease is invalid (free, logged) instead of read in the local zone."""
        start = datetime.datetime.now()
        atomic_write(self.path, json.dumps({"owner": "vortex", "start": start.isoformat(),
                                         "until": (start + datetime.timedelta(minutes=30)).isoformat()}))
        logged = []
        self.assertIsNone(host_lease.holder(self.path, log=logged.append), "offset-less lease: free")
        self.assertTrue(any("valid 'start'" in line for line in logged), logged)
        self.assertIsNotNone(host_lease.acquire(self.path, "crux-a", 5, "bench", max_wait=0, log=quiet))
        self.assertEqual(host_lease.read(self.path, log=quiet)["owner"], "crux-a")

    def test_context_manager_releases_on_failure(self):
        with self.assertRaises(RuntimeError):
            with host_lease.lease(self.path, "crux", 5, "bench", log=quiet):
                self.assertTrue(self.path.exists())
                raise RuntimeError("block failed")
        self.assertFalse(self.path.exists())


if __name__ == "__main__":
    unittest.main()
