"""Host lease: cooperative exclusive use of a shared build host for timed benchmark blocks.

Sessions that share a host agree on one lease file (JSON):
  {"owner": "<name>", "purpose": "...", "start": "<ISO>", "until": "<ISO>"}
and one wait file next to it (<lease stem>.wait.json):
  {"owner": "<name>", "since": "<ISO>", "poll_s": <seconds between the waiter's polls>}
(`poll_s` optional; missing = 60, values above 600 count as 600). <ISO> = ISO 8601 with a UTC
offset (e.g. 2026-11-17T18:46:26-05:00). An offset-less `start` / `until` makes the lease invalid
(free, logged): Windows and WSL sessions may run in different time zones, so a naive stamp can be
hours off either way - and the writer can be found in the log.
Owner names are unique per run (e.g. `crux-win32-<host>-<pid>`); the part before the first '-'
names the side (`crux`, `vortex`) for humans and other tools. Every other owner, sibling runs of
the same side included, is a separate party: it excludes us and we yield to it.

Protocol:
- Before a timed block, read the lease. Missing, corrupt (logged), expired or starting more than
  5 min in the future (clock skew / bad writer; logged) = free. `until` counts at most 60 min after
  `start` (a longer one is capped). Held by another owner -> write the wait file (re-asserted each
  poll while missing or ours), poll (~1 min).
- Free, but another owner's wait file is up -> that owner is due: back off until it holds the lease
  or withdraws its wait file, at most 2 x the slower of our poll and its `poll_s`, + slack; a
  changed wait file restarts the wait. Then it is presumed gone and exactly that wait record is
  removed, so a live third party can queue; a live waiter re-asserts it next poll.
- Take the lease (at most 60 min, sized to the block), drop our wait file. Delete the lease when
  the block ends, failures included (`with lease(...)` / `release`).
- Renew only while nobody else waits; otherwise yield (release, then queue again behind the waiter).
Normal builds / tests take no lease.

Writes are atomic: content goes to an O_EXCL temp file, then a hard link that fails if a lease
exists. A stale (expired / corrupt) lease is first renamed to a unique tombstone - only one of
several contenders' renames succeeds - and the tombstone must hold exactly the stale bytes seen,
else it is put back. Removing our own record uses the same tombstone check. Our own active lease
is renewed with a rename over it (no other party ever writes an active lease it does not own)
while >= 6 min remain - more than the 5 min clock skew tolerated, so no peer can see it expired
yet; closer to expiry it is renewed like a stale one (tombstone + link), so a peer that saw it
expire cannot lose its takeover to our rename. (Always renewing by tombstone would briefly free
an active lease for any acquirer.) The lease is read back to
confirm the owner. Known limit: between moving a changed record aside and putting it back the
path is briefly missing; a third party that links a new record in that window wins, and the
moved record is dropped (logged) - the next read sees the third party's record.

CLI: python -I scripts/host_lease.py PATH {acquire OWNER MINUTES PURPOSE | release OWNER | show}
"""
import argparse
import contextlib
import datetime
import itertools
import json
import os
from pathlib import Path
import socket
import sys
import time

MAX_MINUTES = 60
SLACK_S = 15.0
DEFAULT_POLL_S = 60.0  # a waiter that does not say how often it polls
MAX_POLL_S = 600.0  # bounds the back-off a wait file can demand
FUTURE_START = datetime.timedelta(minutes=5)  # clock skew tolerated for another writer's `start`
REPLACE_MIN_LEFT = datetime.timedelta(minutes=6)  # renew in place only this far from expiry (> skew)
_names = itertools.count()


def _unique():
    """Temp / tombstone name part unique across hosts, processes and threads (a clock can repeat)."""
    return f"{socket.gethostname()}.{os.getpid()}.{next(_names)}"


def now():
    return datetime.datetime.now().astimezone()


def stamp(moment):
    return moment.isoformat(timespec="seconds")


def parse(text):
    """ISO 8601 stamp with a UTC offset; ValueError without one (its time zone is unknown)."""
    moment = datetime.datetime.fromisoformat(text)
    if moment.tzinfo is None:
        raise ValueError(f"stamp {text!r} has no UTC offset")
    return moment


def side(owner):
    """`crux-win32-host-123` -> `crux`."""
    return owner.split("-", 1)[0]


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


def _raw(path):
    """File bytes, or None if missing (sharing violations retried, never read as missing)."""
    try:
        return _retry(lambda: Path(path).read_bytes())
    except FileNotFoundError:
        return None


def _decode(raw, path, log):
    if raw is None:
        return None
    try:
        data = json.loads(raw.decode("utf-8"))
        if not isinstance(data, dict) or not isinstance(data.get("owner"), str):
            raise ValueError("not a lease object")
        return data
    except ValueError as error:  # bad JSON / UTF-8 included
        log(f"host lease: ignoring unreadable {path}: {error}")
        return None


def read(path, log=print):
    """The lease / wait record, or None if missing or corrupt (corrupt is logged and counts as free)."""
    return _decode(_raw(path), path, log)


def _active(lease, path, log, moment=None):
    """`lease` if it still runs (`until` capped at `start` + 60 min), else None (logged if invalid;
    a `start` more than 5 min ahead of our clock is invalid, so a skewed clock cannot hold the host)."""
    if lease is None:
        return None
    moment = moment or now()
    try:
        start, until = parse(lease["start"]), parse(lease["until"])
    except (KeyError, TypeError, ValueError) as error:
        log(f"host lease: ignoring lease without a valid 'start' / 'until' in {path}: {error}")
        return None
    if start > moment + FUTURE_START:
        log(f"host lease: ignoring {lease['owner']}'s lease starting in the future ({lease['start']}) in {path}")
        return None
    cap = start + datetime.timedelta(minutes=MAX_MINUTES)
    if until > cap:
        log(f"host lease: {lease['owner']}'s lease runs past start + {MAX_MINUTES} min; capped at {stamp(cap)}")
        until = cap
    return lease if until > moment else None


def holder(path, log=print, moment=None):
    """The active lease (other or ours), or None if free."""
    return _active(read(path, log), path, log, moment)


def _temp(path, data):
    path = Path(path)
    temp = path.with_name(f"{path.name}.{_unique()}.tmp")
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        handle.write(json.dumps(data) + "\n")
    return temp


def _link_new(path, data):
    """Creates `path` with `data` only if it does not exist (atomic). True on success."""
    temp = _temp(path, data)
    try:
        os.link(temp, path)
        return True
    except FileExistsError:
        return False
    finally:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(temp)


def _replace(path, data):
    temp = _temp(path, data)
    try:
        _retry(lambda: os.replace(temp, path))
        temp = None
    finally:
        if temp is not None:
            with contextlib.suppress(FileNotFoundError):
                os.unlink(temp)


def _tombstone(path, expected, log):
    """Deletes `path` iff it still holds exactly `expected` bytes; True if this call deleted it.
    The file is first renamed to a unique tombstone - only one of several concurrent callers can
    rename a given file. A file that changed between the read and the rename is linked back
    (False); if a third party created a new record meanwhile, that one stays and the moved one is
    dropped (logged; see the module docstring)."""
    path = Path(path)
    tomb = path.with_name(f"{path.name}.{_unique()}.tomb")
    try:
        _retry(lambda: os.rename(path, tomb))
    except FileNotFoundError:
        return False
    try:
        if _raw(tomb) == expected:
            return True
        try:  # not what we saw: someone else's newer record - restore it unless a newer one exists
            _retry(lambda: os.link(tomb, path))
        except (FileExistsError, FileNotFoundError):
            log(f"host lease: {path} changed during removal; a newer record exists, dropped the moved one")
        return False
    finally:
        with contextlib.suppress(FileNotFoundError):
            _retry(lambda: os.unlink(tomb))


def _remove_if_owner(path, owner, log=print):
    raw = _raw(path)
    record = _decode(raw, path, log)
    if record is not None and record["owner"] == owner:
        _tombstone(path, raw, log)


_presumed_gone = set()  # (wait path, bytes) of waiters that let a free lease pass 2 polls + slack


def _waiting(path, owner, log):
    """(raw bytes, record) of another owner's wait file that still counts, else (None, None)."""
    wait = wait_path(path)
    raw = _raw(wait)
    record = _decode(raw, wait, log)
    if record is not None and record["owner"] != owner and (str(wait), raw) not in _presumed_gone:
        return raw, record
    return None, None


def someone_waiting(path, owner, log=print):
    """Another owner has a wait file up (we must not renew, and must let it go first)."""
    return _waiting(path, owner, log)[0] is not None


def _announce(path, owner, poll, log):
    """Re-asserts our wait file each poll: written when missing (or corrupt), kept when ours. Another
    waiter's file is never overwritten (that would erase its claim); ours goes up once it is gone."""
    wait = wait_path(path)
    raw = _raw(wait)
    if raw is not None and _decode(raw, wait, log) is None:
        _tombstone(wait, raw, log)  # corrupt
        raw = None
    if raw is None:
        _link_new(wait, {"owner": owner, "since": stamp(now()), "poll_s": poll})


def _waiter_poll(record):
    """The waiter's stated poll interval in seconds (missing / invalid = 60, at most 600)."""
    value = record.get("poll_s") if record else None
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not value > 0:
        return DEFAULT_POLL_S
    return min(float(value), MAX_POLL_S)


def _drop_silent_waiter(path, raw, log):
    """A waiter let the free lease pass 2 of its polls + slack: presumed gone (e.g. hard-killed).
    Exactly the wait record seen when the back-off started is removed, so a live third party can
    announce itself - otherwise that party could never queue and we would renew past it forever.
    A live waiter re-asserts on its next poll. Remembered too, in case the removal fails."""
    wait = wait_path(path)
    record = _decode(raw, wait, log) or {}
    log(f"host lease: waiting owner {record.get('owner')} did not take the lease; presumed gone")
    _presumed_gone.add((str(wait), raw))
    if raw is not None:
        _tombstone(wait, raw, log)


def _take(path, owner, minutes, purpose, log):
    """One attempt to take a free lease (or extend ours). Returns the record or None (lost a race)."""
    raw = _raw(path)
    seen = _decode(raw, path, log)
    active = _active(seen, path, log)
    if active is not None and active["owner"] != owner:
        return None
    start = now()
    record = {"owner": owner, "purpose": purpose, "start": stamp(start),
              "until": stamp(start + datetime.timedelta(minutes=minutes))}
    if raw is None:
        taken = _link_new(path, record)
    elif active is not None and parse(active["until"]) - start >= REPLACE_MIN_LEFT:
        _replace(path, record)  # ours and running for a while yet: nobody else writes it
        taken = True
    else:  # stale (expired / corrupt / capped out) or ours about to expire: one contender clears it
        taken = _tombstone(path, raw, log) and _link_new(path, record)
    return record if taken and read(path, log) == record else None


def acquire(path, owner, minutes, purpose, poll=60.0, max_wait=None, slack=SLACK_S, log=print):
    """Waits until the lease is free (or ours) and no other owner is due, then takes it for
    `minutes` (<= 60). Returns the record, or None if `max_wait` seconds passed first."""
    minutes = max(1.0, min(float(minutes), MAX_MINUTES))
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    announced = False
    deferring = None  # monotonic time we started letting a waiting owner go first
    deferred_raw, window = None, None  # its wait record as seen then; how long we let it take
    step = min(poll, 1.0)
    while True:
        current = holder(path, log)
        mine = current is not None and current["owner"] == owner
        if current is None or mine:
            raw, waiter = (None, None) if mine else _waiting(path, owner, log)
            due = raw is not None
            if due:
                if deferring is None or raw != deferred_raw:  # new or changed wait record: (re)start
                    deferring, deferred_raw = time.monotonic(), raw
                    window = 2 * max(poll, _waiter_poll(waiter)) + slack
                    log(f"host lease: free, but {waiter.get('owner')} waits; letting it go first")
            if due and time.monotonic() - deferring < window:
                pass  # keep backing off
            else:
                if due:
                    _drop_silent_waiter(path, deferred_raw, log)
                record = _take(path, owner, minutes, purpose, log)
                if record is not None:
                    _remove_if_owner(wait_path(path), owner, log)
                    log(f"host lease: {owner} holds {path} until {record['until']}")
                    return record
                continue  # lost a race: re-read
        else:
            deferring = None
            if not announced:
                log(f"host lease: {current['owner']} holds the host until {current['until']} "
                    f"({current.get('purpose', '')}); waiting")
                announced = True
        if max_wait is not None and time.monotonic() - started >= max_wait:
            _remove_if_owner(wait_path(path), owner, log)
            return None
        if current is not None and not mine:
            _announce(path, owner, poll, log)
        time.sleep(step if deferring is not None else poll)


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
