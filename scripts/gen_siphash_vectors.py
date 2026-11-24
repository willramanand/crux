"""Write tests/vectors/siphash.json: SipHash-1-3 and SipHash-2-4 reference vectors.

Source: the reference vectors of Rust's core SipHasher13 / SipHasher tests (key 00..0f, message
00 01 .. (n-1) for n = 0..63, 64-bit output as 8 little-endian bytes), which are the
veorq/SipHash reference implementation's `vectors_sip64` table for 2-4. Every vector is checked
against the Python model below (Aumasson + Bernstein, "SipHash: a fast short-input PRF", 2012,
section 2) before it is written, so a transcription slip fails here.

Usage: python scripts/gen_siphash_vectors.py <path to sip.rs>
"""

import json
import re
import sys
from pathlib import Path

SOURCE = ("https://github.com/rust-lang/rust/blob/master/library/coretests/tests/hash/sip.rs "
          "(test_siphash_1_3, test_siphash_2_4)")
MASK = (1 << 64) - 1


def rotl(x, b):
    return ((x << b) | (x >> (64 - b))) & MASK


def siphash(c_rounds, d_rounds, k0, k1, message):
    v0 = k0 ^ 0x736F6D6570736575
    v1 = k1 ^ 0x646F72616E646F6D
    v2 = k0 ^ 0x6C7967656E657261
    v3 = k1 ^ 0x7465646279746573

    def rounds(n):
        nonlocal v0, v1, v2, v3
        for _ in range(n):
            v0 = (v0 + v1) & MASK
            v1 = rotl(v1, 13) ^ v0
            v0 = rotl(v0, 32)
            v2 = (v2 + v3) & MASK
            v3 = rotl(v3, 16) ^ v2
            v0 = (v0 + v3) & MASK
            v3 = rotl(v3, 21) ^ v0
            v2 = (v2 + v1) & MASK
            v1 = rotl(v1, 17) ^ v2
            v2 = rotl(v2, 32)

    whole = len(message) - len(message) % 8
    for at in range(0, whole, 8):
        m = int.from_bytes(message[at:at + 8], "little")
        v3 ^= m
        rounds(c_rounds)
        v0 ^= m
    b = ((len(message) & 0xFF) << 56) | int.from_bytes(message[whole:], "little")
    v3 ^= b
    rounds(c_rounds)
    v0 ^= b
    v2 ^= 0xFF
    rounds(d_rounds)
    return v0 ^ v1 ^ v2 ^ v3


def table(text, name):
    body = text.split(f"fn {name}()", 1)[1].split("= [", 1)[1].split("];", 1)[0]
    rows = re.findall(r"\[((?:0x[0-9a-f]{2},?\s*){8})\]", body)
    return [int.from_bytes(bytes(int(b, 16) for b in re.findall(r"0x([0-9a-f]{2})", row)), "little")
            for row in rows]


def main():
    text = Path(sys.argv[1]).read_text(encoding="utf-8")
    k0, k1 = 0x0706050403020100, 0x0F0E0D0C0B0A0908
    out = {"source": SOURCE, "key": "000102030405060708090a0b0c0d0e0f",
           "message": "bytes 00 01 .. (n-1), n = case index", "variants": {}}
    for variant, c, d, test in (("siphash13", 1, 3, "test_siphash_1_3"),
                                ("siphash24", 2, 4, "test_siphash_2_4")):
        vectors = table(text, test)
        assert len(vectors) == 64, (variant, len(vectors))
        for n, expected in enumerate(vectors):
            got = siphash(c, d, k0, k1, bytes(range(n)))
            assert got == expected, (variant, n, hex(got), hex(expected))
        out["variants"][variant] = [f"{v:016x}" for v in vectors]
    target = Path(__file__).resolve().parent.parent / "tests/vectors/siphash.json"
    target.write_text(json.dumps(out, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(f"wrote {target}: 2 x 64 vectors, model agrees")


if __name__ == "__main__":
    main()
