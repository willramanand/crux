"""Compare the shared UTF-8 core with an independent strict decoder."""
from pathlib import Path
import random
import subprocess
import sys


def main():
    if len(sys.argv) != 3:
        raise SystemExit('usage: test_utf8.py PROBE WORK_DIRECTORY')
    probe = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    work.mkdir(parents=True, exist_ok=True)
    generator = random.Random(20261116)
    samples = [b''] + [bytes([i]) for i in range(256)]
    samples += [bytes([a, b]) for a in range(256) for b in range(256)]
    samples += [bytes(generator.randrange(256) for _ in range(generator.randrange(9)))
                for _ in range(100000)]
    for value in (0, 0x7f, 0x80, 0x7ff, 0x800, 0xd7ff, 0xe000, 0xfffe, 0xffff, 0x10000, 0x10ffff):
        samples += [chr(value).encode(), ('A' + chr(value) + '\0\ufeff').encode()]
    samples += [b'\xff', b'A\xff', b'A\xc3\xa9\xe2(\xa1', b'\xf0\x9f\x98\x80\xed\xa0\x80']
    source, output = work / 'utf8-input.bin', work / 'utf8-output.bin'
    source.write_bytes(b''.join(bytes([len(value)]) + value for value in samples))
    expected = bytearray()
    for value in samples:
        try:
            text = value.decode('utf-8', 'strict')
            expected.extend((1, len(text), len(value)))
        except UnicodeDecodeError as error:
            prefix = value[:error.start].decode('utf-8', 'strict')
            expected.extend((0, len(prefix), error.start))
    subprocess.run([str(probe), str(source), str(output)], check=True, timeout=30)
    actual = output.read_bytes()
    if len(actual) != len(expected):
        raise AssertionError(('probe output length', len(actual), len(expected)))
    if actual != expected:
        mismatch = next(i for i, (a, b) in enumerate(zip(actual, expected)) if a != b) // 3
        raise AssertionError(('strict UTF-8 mismatch', mismatch, samples[mismatch],
                              actual[mismatch * 3:mismatch * 3 + 3],
                              expected[mismatch * 3:mismatch * 3 + 3]))
    print(f'{len(samples)} strict UTF-8 cases match Python, including all one/two-byte inputs.')


if __name__ == '__main__':
    main()
