"""Run one half of G2. Both Clang patches exercise the backends and sanitizers."""
import argparse
import json
import re
import subprocess


COMMON = {"llvm-smoke", "ergonomics-s09-lowering", "sanitize-address", "vendor-stage"}
SMOKE = {f"conformance-smoke-{i}" for i in range(3)}


def inventory(command):
    output = subprocess.check_output([*command, "--show-only=json-v1"])
    tests = json.loads(output)["tests"]
    names = {test["name"] for test in tests}
    if len(names) != len(tests):
        raise SystemExit("Duplicate Fast test names")
    return names


def selections(command):
    names = inventory(command)
    missing = (COMMON | SMOKE | {"gates-timeout-scale", "heavy-gate-lock"}) - names
    if missing:
        raise SystemExit(f"Missing Fast tests: {sorted(missing)}")
    rest = sorted(names - COMMON)
    for index in range(2):
        shard = set(rest[index::2])
        if not shard.intersection(SMOKE):
            raise SystemExit(f"Fast shard {index} has no compiler smoke coverage")
        expected = shard | COMMON
        pattern = "^(" + "|".join(map(re.escape, sorted(expected))) + ")$"
        selected = [*command, "-R", pattern]
        if inventory(selected) != expected:
            raise SystemExit(f"CTest selection mismatch for Fast shard {index}")
        print(f"Fast shard {index}: {len(expected)} of {len(names)} tests", flush=True)
        yield selected


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build")
    parser.add_argument("shard", type=int, choices=(0, 1))
    args = parser.parse_args()
    base = ["ctest", "--test-dir", args.build, "-C", "Fast", "-L", "^fast$"]
    commands = list(selections(base))
    raise SystemExit(subprocess.call([*commands[args.shard], "--no-tests=error", "-j2",
                                      "--output-on-failure"]))
