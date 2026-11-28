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
# Crux reserved words (compiler/src/syntax/intern.cx `keywords`) plus contextual ones the
# Crux parser refuses as a member name.
KEYWORDS = set(
    "fn pub public module import let var const type if else while for return break continue "
    "true false null as mut own move new struct enum match fails try defer drop unsafe extern "
    "export async await spawn tasks interface impl distinct discard inline noinline static".split())


def names():
    found = set()
    for path in (ROOT / "compiler" / "src").rglob("*.cx"):
        if path.name == "abi.cx":
            continue
        found.update(re.findall(r"CxfTag\.([a-z_][a-z_0-9]*)", path.read_text(encoding="utf-8")))
    for path in (ROOT / "src" / "frontend_cx").glob("*.[ch]pp"):
        found.update(re.findall(r"CxfTag_([a-z_][a-z_0-9]*)", path.read_text(encoding="utf-8")))
    found.discard("none")
    found.discard("tag_limit")
    clash = sorted(found & KEYWORDS)
    if clash:
        # A Crux keyword cannot name an enum member: both sides spell the tag `<field>_`
        # (the generated enum only has that spelling, so a C++ `CxfTag_type` fails to build).
        print("gen_cxf_tags: keyword tags " + ", ".join(clash) + " are spelled with a trailing "
              "'_' (CxfTag_type_ / CxfTag.type_)", file=sys.stderr)
        found = (found - KEYWORDS) | {name + "_" for name in clash}
    return sorted(found)


def main():
    text = ABI.read_text(encoding="utf-8")
    head, rest = text.split(BEGIN, 1)
    _, tail = rest.split(END, 1)
    found = names()
    body = "".join(f"    {name} = {i},\n" for i, name in enumerate(found, 1))
    # One past the last tag: the export `cxf_tag_limit` puts the enum in cxf_abi.h and lets
    # the Reader bound a tag.
    body += f"    tag_limit = {len(found) + 1},\n"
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
