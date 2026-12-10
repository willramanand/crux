#!/usr/bin/env python3
"""Generates stdlib/std/time/zone/tzdb_data.cx from IANA zoneinfo and Windows TZ mappings.

Slims TZif v2/v3 payloads by zeroing the redundant v1 32-bit block per RFC 8536/9636,
deduplicates identical payloads, and emits sorted binary-search index tables plus the
Windows TimeZoneKeyName -> IANA zone index table.

Usage:
  python scripts/gen_tzdata.py [--zoneinfo-dir DIR] [--output PATH]
"""
from __future__ import annotations

import argparse
import hashlib
import io
import os
import re
import struct
import subprocess
import sys
import tarfile
from pathlib import Path

ZONE_NAME_RE = re.compile(r"^[A-Za-z0-9_+\-/]+$")
SKIP_FILES = {
    "leap-seconds.list",
    "leapseconds",
    "tzdata.zi",
    "zone.tab",
    "zone1970.tab",
    "iso3166.tab",
    "SECURITY",
    "localtime",
    "posixrules",
}

LEGACY_WIN_TO_IANA = {
    "Alberta Standard Time": "America/Edmonton",
    "British Columbia Standard Time": "America/Vancouver",
    "Kamchatka Standard Time": "Asia/Kamchatka",
    "Manitoba Standard Time": "America/Winnipeg",
    "Mid-Atlantic Standard Time": "Etc/GMT+2",
}

IANA_BACKWARD_LINKS = {
    "America/Buenos_Aires": "America/Argentina/Buenos_Aires",
    "America/Godthab": "America/Nuuk",
    "America/Indianapolis": "America/Indiana/Indianapolis",
    "Asia/Calcutta": "Asia/Kolkata",
    "Asia/Katmandu": "Asia/Kathmandu",
    "Asia/Rangoon": "Asia/Yangon",
    "Asia/Saigon": "Asia/Ho_Chi_Minh",
    "Europe/Kiev": "Europe/Kyiv",
    "US/Central": "America/Chicago",
    "US/Eastern": "America/New_York",
    "US/Mountain": "America/Denver",
    "US/Pacific": "America/Los_Angeles",
}


def slim_tzif(data: bytes) -> bytes:
    """Return RFC 8536/9636 slimmed TZif bytes (zeroing redundant v1 block for v2/v3)."""
    if len(data) < 44 or data[:4] != b"TZif":
        raise ValueError("not a TZif file")
    ver = chr(data[4])
    if ver == "\x00":
        return data
    if ver not in ("2", "3"):
        raise ValueError(f"unsupported TZif version {ver!r}")
    isut, isstd, leap, tc, ty, ch = struct.unpack(">6I", data[20:44])
    v1_body = tc * 5 + ty * 6 + ch + leap * 8 + isstd + isut
    v2_start = 44 + v1_body
    if v2_start + 44 > len(data) or data[v2_start:v2_start + 4] != b"TZif":
        raise ValueError("missing v2/v3 TZif header")
    # Slim v1 header: TZif<ver> + 15 zero bytes + 6 zeroed counts (typecnt=0, charcnt=0 in v1 stub?
    # Note: RFC 8536 §3.1 allows typecnt/charcnt >= 1 in v1 header, or zic slim writes 1 dummy
    # type + 1 '\0' char, or we keep minimal 1 type + 1 char stub if needed; actually standard
    # zic -b slim writes: isut=0, isstd=0, leap=0, timecnt=0, typecnt=1, charcnt=1,
    # ttinfo=(0,0,0), abbr='\0' (7 bytes) = 51 bytes total before v2 header! Let's emit exact
    # zic -b slim 51-byte v1 stub so external RFC 8536 tools accept it too!)
    v1_tt_off = 44 + tc * 5
    if ty >= 1 and ch >= 1 and v1_tt_off + 6 <= len(data):
        stub_tt = data[v1_tt_off:v1_tt_off + 6]
        # Set abbrind = 0 in stub ttinfo so it points to the single NUL byte.
        stub_tt = stub_tt[:5] + b"\x00"
    else:
        stub_tt = b"\x00" * 6
    v1_stub = b"TZif" + data[4:5] + (b"\x00" * 15) + struct.pack(">6I", 0, 0, 0, 0, 1, 1) + stub_tt + b"\x00"
    return v1_stub + data[v2_start:]


def load_zoneinfo_from_dir(zoneinfo_dir: Path) -> dict[str, bytes]:
    zones: dict[str, bytes] = {}
    for root, _, files in os.walk(zoneinfo_dir):
        for name in files:
            p = Path(root) / name
            rel = p.relative_to(zoneinfo_dir).as_posix()
            if rel.startswith(("posix/", "right/")) or rel in SKIP_FILES:
                continue
            if not ZONE_NAME_RE.match(rel) or "//" in rel or rel.startswith("/") or rel.endswith("/"):
                continue
            if not p.is_file():
                continue
            raw = p.read_bytes()
            if raw[:4] == b"TZif":
                zones[rel] = slim_tzif(raw)
    return zones


def load_zoneinfo_from_wsl() -> dict[str, bytes]:
    res = subprocess.run(
        ["wsl", "tar", "-C", "/usr/share/zoneinfo", "-cf", "-", "."],
        capture_output=True,
        check=True,
    )
    zones: dict[str, bytes] = {}
    raw_members: dict[str, bytes] = {}
    links: list[tuple[str, str]] = []
    with tarfile.open(fileobj=io.BytesIO(res.stdout), mode="r:") as tf:
        for member in tf.getmembers():
            rel = member.name.lstrip("./")
            if not rel or rel.startswith(("posix/", "right/")) or rel in SKIP_FILES:
                continue
            if not ZONE_NAME_RE.match(rel) or "//" in rel or rel.startswith("/") or rel.endswith("/"):
                continue
            if member.issym() or member.islnk():
                target = member.linkname
                if member.issym():
                    resolved = os.path.normpath(os.path.join(os.path.dirname(rel), target)).replace("\\", "/")
                else:
                    resolved = target.lstrip("./")
                links.append((rel, resolved))
            elif member.isfile():
                f = tf.extractfile(member)
                if f is not None:
                    data = f.read()
                    if data[:4] == b"TZif":
                        raw_members[rel] = slim_tzif(data)
    zones.update(raw_members)
    for rel, target in links:
        if rel not in zones and target in raw_members:
            zones[rel] = raw_members[target]
    for alias, target in IANA_BACKWARD_LINKS.items():
        if alias not in zones and target in zones:
            zones[alias] = zones[target]
    return zones


def load_windows_mappings(zones: dict[str, bytes]) -> dict[str, str]:
    """Return Windows TimeZoneKeyName -> IANA zone id mapping."""
    if os.name == "nt":
        import winreg

        win_keys: list[str] = []
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE,
            r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Time Zones",
        ) as k:
            i = 0
            while True:
                try:
                    win_keys.append(winreg.EnumKey(k, i))
                    i += 1
                except OSError:
                    break
        ps_lines = []
        for wk in win_keys:
            esc = wk.replace("'", "''")
            ps_lines.append(
                f"$x=''; if ([TimeZoneInfo]::TryConvertWindowsIdToIanaId('{esc}', [ref]$x)) {{ Write-Output ('{esc}' + \"`t\" + $x) }}"
            )
        res = subprocess.run(
            ["pwsh", "-NoProfile", "-Command", "\n".join(ps_lines)],
            capture_output=True,
            text=True,
            check=True,
        )
        mapping: dict[str, str] = {}
        for line in res.stdout.splitlines():
            if "\t" in line:
                wk, iana = line.split("\t", 1)
                canonical = IANA_BACKWARD_LINKS.get(iana, iana)
                if canonical in zones:
                    mapping[wk] = canonical
                elif iana in zones:
                    mapping[wk] = iana
        for wk, iana in LEGACY_WIN_TO_IANA.items():
            if wk not in mapping and iana in zones:
                mapping[wk] = iana
        return mapping

    # Fallback minimal map when regenerated on non-Windows hosts
    fallback = {
        "UTC": "UTC",
        "Eastern Standard Time": "America/New_York",
        "Central Standard Time": "America/Chicago",
        "Mountain Standard Time": "America/Denver",
        "Pacific Standard Time": "America/Los_Angeles",
        "GMT Standard Time": "Europe/London",
        "W. Europe Standard Time": "Europe/Berlin",
        "Romance Standard Time": "Europe/Paris",
        "Tokyo Standard Time": "Asia/Tokyo",
        "China Standard Time": "Asia/Shanghai",
        "India Standard Time": "Asia/Kolkata",
        "AUS Eastern Standard Time": "Australia/Sydney",
    }
    return {k: v for k, v in fallback.items() if v in zones}


def format_bytes_literal(data: bytes) -> str:
    return "".join(f"\\x{b:02X}" for b in data)


def generate(zones: dict[str, bytes], win_map: dict[str, str]) -> str:
    sorted_names = sorted(zones.keys(), key=lambda s: s.encode("ascii"))
    name_to_zone_idx = {name: i for i, name in enumerate(sorted_names)}

    payloads: list[bytes] = []
    hash_to_idx: dict[str, int] = {}
    zone_names_buf = bytearray()
    zone_index_buf = bytearray()

    for name in sorted_names:
        blob = zones[name]
        h = hashlib.sha256(blob).hexdigest()
        pidx = hash_to_idx.get(h)
        if pidx is None:
            pidx = len(payloads)
            hash_to_idx[h] = pidx
            payloads.append(blob)
        nb = name.encode("ascii")
        zone_index_buf.extend(struct.pack("<3I", len(zone_names_buf), len(nb), pidx))
        zone_names_buf.extend(nb)

    payload_index_buf = bytearray()
    payload_bytes_buf = bytearray()
    for blob in payloads:
        payload_index_buf.extend(struct.pack("<2I", len(payload_bytes_buf), len(blob)))
        payload_bytes_buf.extend(blob)

    win_names_buf = bytearray()
    win_index_buf = bytearray()
    for wk in sorted(win_map.keys(), key=lambda s: s.encode("utf-8")):
        iana = win_map[wk]
        zidx = name_to_zone_idx.get(iana)
        if zidx is None:
            continue
        wb = wk.encode("utf-8")
        win_index_buf.extend(struct.pack("<3I", len(win_names_buf), len(wb), zidx))
        win_names_buf.extend(wb)

    win_count = len(win_index_buf) // 12

    parts = [
        "/// Embedded compact IANA timezone database snapshot (RFC 8536 / RFC 9636 slimmed TZif v2/v3)",
        "/// and Windows `TimeZoneKeyName` to IANA ID mapping table.",
        "///",
        "/// Generated by scripts/gen_tzdata.py; do not edit by hand.",
        "/// Layer: core.",
        "module std::time::zone::tzdb_data;",
        "",
        "/// Number of IANA zone entries in `zone_index()`.",
        f"pub(std) const ZONE_COUNT: usize = {len(sorted_names)};",
        "",
        "/// Number of unique slimmed TZif payloads in `payload_index()`.",
        f"pub(std) const PAYLOAD_COUNT: usize = {len(payloads)};",
        "",
        "/// Number of Windows timezone key mappings in `win_index()`.",
        f"pub(std) const WIN_ZONE_COUNT: usize = {win_count};",
        "",
        "/// Concatenated ASCII IANA zone IDs.",
        "pub(std) fn zone_names(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(zone_names_buf))}";',
        "}",
        "",
        "/// Sorted 12-byte records `(name_off: u32 LE, name_len: u32 LE, payload_idx: u32 LE)`.",
        "pub(std) fn zone_index(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(zone_index_buf))}";',
        "}",
        "",
        "/// 8-byte records `(payload_off: u32 LE, payload_len: u32 LE)`.",
        "pub(std) fn payload_index(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(payload_index_buf))}";',
        "}",
        "",
        "/// Concatenated slimmed RFC 8536/9636 TZif v2/v3 payloads.",
        "pub(std) fn payload_bytes(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(payload_bytes_buf))}";',
        "}",
        "",
        "/// Concatenated UTF-8 Windows `TimeZoneKeyName` strings.",
        "pub(std) fn win_names(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(win_names_buf))}";',
        "}",
        "",
        "/// Sorted 12-byte records `(win_off: u32 LE, win_len: u32 LE, zone_idx: u32 LE)`.",
        "pub(std) fn win_index(): Slice<u8> {",
        f'    return b"{format_bytes_literal(bytes(win_index_buf))}";',
        "}",
        "",
    ]
    return "\n".join(parts)


def main() -> int:
    repo_root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser()
    parser.add_argument("--zoneinfo-dir", type=Path, default=None)
    parser.add_argument(
        "--output",
        type=Path,
        default=repo_root / "stdlib" / "std" / "time" / "zone" / "tzdb_data.cx",
    )
    args = parser.parse_args()

    if args.zoneinfo_dir is not None:
        zones = load_zoneinfo_from_dir(args.zoneinfo_dir)
    elif os.name != "nt" and Path("/usr/share/zoneinfo").is_dir():
        zones = load_zoneinfo_from_dir(Path("/usr/share/zoneinfo"))
    else:
        zones = load_zoneinfo_from_wsl()

    if "UTC" not in zones:
        raise RuntimeError("UTC missing from loaded zoneinfo")

    win_map = load_windows_mappings(zones)
    text = generate(zones, win_map)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text, encoding="utf-8", newline="\n")
    print(
        f"Generated {args.output}: {len(zones)} zones, {len(set(zones.values()))} unique payloads, {len(win_map)} Windows mappings"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
