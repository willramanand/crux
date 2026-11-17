"""scripts/host_lease.py: shared-host lease protocol (free / held / expired / corrupt, wait file,
renew refusal, release only of our own records). Usage: test_host_lease.py WORK [unittest args]"""
import datetime
import json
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


class LeaseTests(unittest.TestCase):
    def setUp(self):
        if WORK.exists():
            shutil.rmtree(WORK)
        WORK.mkdir(parents=True)
        self.path = WORK / "host-lease.json"
        self.wait = WORK / "host-lease.wait.json"

    def put(self, owner, minutes):
        start = host_lease.now()
        self.path.write_text(json.dumps({"owner": owner, "purpose": "test", "start": host_lease.stamp(start),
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
                self.path.write_text(text)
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
        self.wait.write_text(json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
        self.assertIsNone(host_lease.renew(self.path, "crux", 5, "bench", log=quiet))

    def test_release_only_own_records(self):
        self.put("vortex", 10)
        self.wait.write_text(json.dumps({"owner": "vortex", "since": host_lease.stamp(host_lease.now())}))
        host_lease.release(self.path, "crux", log=quiet)
        self.assertTrue(self.path.exists() and self.wait.exists())
        host_lease.release(self.path, "vortex", log=quiet)
        self.assertFalse(self.path.exists() or self.wait.exists())

    def test_context_manager_releases_on_failure(self):
        with self.assertRaises(RuntimeError):
            with host_lease.lease(self.path, "crux", 5, "bench", log=quiet):
                self.assertTrue(self.path.exists())
                raise RuntimeError("block failed")
        self.assertFalse(self.path.exists())


if __name__ == "__main__":
    unittest.main()
