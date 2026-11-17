"""Host lease: cooperative exclusive use of a shared build host for timed benchmark blocks.

Sessions that share a host agree on one lease file (JSON):
  {"owner": "<name>", "purpose": "...", "start": "<ISO local>", "until": "<ISO local>"}
and one wait file next to it (<lease stem>.wait.json): {"owner": "<name>", "since": "<ISO local>"}.

Protocol:
- Before a timed block, read the lease. Missing, corrupt (logged) or expired (`until` in the past)
  = free. Held by another owner with `until` in the future -> write the wait file, poll (~1 min).
- Take the lease (at most 60 min, sized to the block), drop our wait file. Delete the lease when
  the block ends, failures included (`with lease(...)` / `release`).
- Renew only while nobody else waits (wait file absent or ours); otherwise yield at the end.
Normal builds / tests take no lease.

Writes are atomic: content goes to an O_EXCL temp file first, then a hard link (new lease: fails if
another session created one meanwhile) or a rename (replacing a free = expired / corrupt lease); the
lease is read back to confirm the owner.

CLI: python -I scripts/host_lease.py PATH {acquire OWNER MINUTES PURPOSE | release OWNER | show}
"""
import argparse
import contextlib
import datetime
import json
import os
from pathlib import Path
import sys
import time

MAX_MINUTES = 60


def now():
    return datetime.datetime.now().astimezone()


def stamp(moment):
    return moment.isoformat(timespec="seconds")


def parse(text):
    moment = datetime.datetime.fromisoformat(text)
    return moment if moment.tzinfo else moment.astimezone()  # naive = local time


def wait_path(path):
    path = Path(path)
    return path.with_name(path.stem + ".wait.json")


def _retry(action, attempts=40, delay=0.05):
    """Windows: a file being replaced or read by another process briefly gives a sharing violation
    (PermissionError); retry it rather than treating a busy lease as corrupt (= free)."""
    for attempt in range(attempts):
        try:
            return action()
        except PermissionError:
            if attempt == attempts - 1:
                raise
            time.sleep(delay)


def read(path, log=print):
    """The lease / wait record, or None if missing or corrupt (corrupt is logged and counts as free)."""
    try:
        data = json.loads(_retry(lambda: Path(path).read_text(encoding="utf-8")))
        if not isinstance(data, dict) or not isinstance(data.get("owner"), str):
            raise ValueError("not a lease object")
        return data
    except FileNotFoundError:
        return None
    except PermissionError:
        raise  # still busy after retries: never mistake a held lease for a free one
    except (OSError, ValueError) as error:
        log(f"host lease: ignoring unreadable {path}: {error}")
        return None


def holder(path, log=print, moment=None):
    """The active lease (other or ours), or None if free."""
    lease = read(path, log)
    if lease is None:
        return None
    try:
        if parse(lease["until"]) > (moment or now()):
            return lease
    except (KeyError, TypeError, ValueError) as error:
        log(f"host lease: ignoring lease without a valid 'until' in {path}: {error}")
    return None


def _write(path, data, exclusive):
    """Atomic write: O_EXCL temp file, then link (exclusive: fails if `path` exists) or replace."""
    path = Path(path)
    temp = path.with_name(f"{path.name}.{os.getpid()}.{time.monotonic_ns()}.tmp")
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(json.dumps(data) + "\n")
        if exclusive:
            try:
                os.link(temp, path)
            except FileExistsError:
                return False
        else:
            _retry(lambda: os.replace(temp, path))
            temp = None
        return True
    finally:
        if temp is not None:
            with contextlib.suppress(FileNotFoundError):
                os.unlink(temp)


def _remove_if_owner(path, owner, log=print):
    record = read(path, log)
    if record is not None and record["owner"] == owner:
        with contextlib.suppress(FileNotFoundError):
            _retry(lambda: os.unlink(path))


def someone_waiting(path, owner, log=print):
    """Another owner has a wait file up (we must not renew)."""
    record = read(wait_path(path), log)
    return record is not None and record["owner"] != owner


def acquire(path, owner, minutes, purpose, poll=60.0, max_wait=None, log=print):
    """Waits until the lease is free (or ours), then takes it for `minutes` (<= 60). Returns the
    lease record, or None if `max_wait` seconds passed while another owner held it."""
    minutes = max(1.0, min(float(minutes), MAX_MINUTES))
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    waited, announced = 0.0, False
    while True:
        current = holder(path, log)
        if current is None or current["owner"] == owner:
            start = now()
            record = {"owner": owner, "purpose": purpose, "start": stamp(start),
                      "until": stamp(start + datetime.timedelta(minutes=minutes))}
            exists = Path(path).exists()
            if _write(path, record, exclusive=not exists) and read(path, log) == record:
                _remove_if_owner(wait_path(path), owner, log)
                log(f"host lease: {owner} holds {path} until {record['until']}")
                return record
            continue  # lost a race: re-read
        if max_wait is not None and waited >= max_wait:
            _remove_if_owner(wait_path(path), owner, log)
            return None
        if not announced:
            log(f"host lease: {current['owner']} holds the host until {current['until']} "
                f"({current.get('purpose', '')}); waiting")
            _write(wait_path(path), {"owner": owner, "since": stamp(now())}, exclusive=False)
            announced = True
        time.sleep(poll)
        waited += poll


def release(path, owner, log=print):
    """Deletes our lease and our wait file (never another owner's)."""
    _remove_if_owner(path, owner, log)
    _remove_if_owner(wait_path(path), owner, log)


def renew(path, owner, minutes, purpose, log=print):
    """Extends our lease if nobody else waits; returns the new record, or None (then yield)."""
    if someone_waiting(path, owner, log):
        return None
    current = holder(path, log)
    if current is not None and current["owner"] != owner:
        return None
    return acquire(path, owner, minutes, purpose, max_wait=0, log=log)


@contextlib.contextmanager
def lease(path, owner, minutes, purpose, poll=60.0, log=print):
    record = acquire(path, owner, minutes, purpose, poll=poll, log=log)
    try:
        yield record
    finally:
        release(path, owner, log)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("path", type=Path)
    sub = parser.add_subparsers(dest="action", required=True)
    take = sub.add_parser("acquire")
    take.add_argument("owner")
    take.add_argument("minutes", type=float)
    take.add_argument("purpose")
    take.add_argument("--poll", type=float, default=60.0)
    give = sub.add_parser("release")
    give.add_argument("owner")
    sub.add_parser("show")
    args = parser.parse_args(argv)
    if args.action == "acquire":
        acquire(args.path, args.owner, args.minutes, args.purpose, poll=args.poll)
    elif args.action == "release":
        release(args.path, args.owner)
    else:
        print(json.dumps({"lease": read(args.path), "active": holder(args.path) is not None,
                          "wait": read(wait_path(args.path))}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
