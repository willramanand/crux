#!/usr/bin/env python3
"""Regenerates the `CxfTag` enum in compiler/src/abi.cx (P3.2, frontend-crux.md "Data layout").

A tag names one C++ AST field (src/crux.hpp); the Crux parser writes `CxfTag.<field>` and the
importer (src/frontend_cx/*.cpp) reads `CxfTag_<field>`. The enum is the sorted union of both
sides' names, numbered from 1 (0 = none), between the BEGIN / END markers. `--check` exits 1
when the file is stale (a build step / test can run it).
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ABI = ROOT / "compiler" / "src" / "abi.cx"
BEGIN = "    // BEGIN generated tags (scripts/gen_cxf_tags.py)\n"
END = "    // END generated tags\n"


def names():
    found = set()
    for path in (ROOT / "compiler" / "src").rglob("*.cx"):
        if path.name == "abi.cx":
            continue
        found.update(re.findall(r"CxfTag\.([a-z_][a-z_0-9]*)", path.read_text(encoding="utf-8")))
    for path in (ROOT / "src" / "frontend_cx").glob("*.[ch]pp"):
        found.update(re.findall(r"CxfTag_([a-z_][a-z_0-9]*)", path.read_text(encoding="utf-8")))
    found.discard("none")
    return sorted(found)


def main():
    text = ABI.read_text(encoding="utf-8")
    head, rest = text.split(BEGIN, 1)
    _, tail = rest.split(END, 1)
    body = "".join(f"    {name} = {i},\n" for i, name in enumerate(names(), 1))
    fresh = head + BEGIN + body + END + tail
    if "--check" in sys.argv:
        if fresh != text:
            print("abi.cx CxfTag is stale: run scripts/gen_cxf_tags.py", file=sys.stderr)
            return 1
        return 0
    if fresh != text:
        ABI.write_text(fresh, encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
