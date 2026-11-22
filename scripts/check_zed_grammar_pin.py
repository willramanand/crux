"""Zed grammar pin covers the Zed queries.

Zed clones the grammar at editors/zed/extension.toml `[grammars.crux] rev`, but loads the queries
in editors/zed/languages/crux/*.scm from the working tree. A query naming a node or token the
pinned grammar lacks makes Zed refuse the whole language ("failed to load language Crux ...
Invalid node type"), e.g. a `+%=` operator added to the grammar without bumping `rev`.

Checks, against `git show <rev>:editors/tree-sitter-crux/src/node-types.json` (and the working
tree's node-types.json, so a query is never ahead of the grammar either):
- `rev` is a commit reachable from HEAD (Zed must be able to check it out);
- every named node `(name ...)`, anonymous token `"tok"` and field `field:` / `!field` used in a
  query exists in that grammar (fields checked on their parent node when it is concrete).
A pinned grammar older than the working tree's is reported as a note (stale highlighting) but only
fails when a query uses something the pin lacks. Pure stdlib + git. A tree copy without `.git`
(the WSL gate mirror) reads the repository named in its `.crux-git-dir` file.
Usage: check_zed_grammar_pin.py [--rev REV] [--queries FILE...]"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
GRAMMAR_DIR = "editors/tree-sitter-crux"
NODE_TYPES = f"{GRAMMAR_DIR}/src/node-types.json"
ZED = ROOT / "editors" / "zed"
BUILTIN_NODES = {"_", "ERROR", "MISSING"}
MAX_QUERY_BYTES = 4 * 1024 * 1024
GIT_DIR_MARKER = ".crux-git-dir"


class Grammar:
    def __init__(self, node_types: list[dict]):
        self.named: set[str] = set()
        self.anonymous: set[str] = set()
        self.fields: dict[str, set[str]] = {}
        self.all_fields: set[str] = set()
        self.supertypes: set[str] = set()
        for entry in node_types:
            kind = entry["type"]
            (self.named if entry.get("named") else self.anonymous).add(kind)
            if "subtypes" in entry:
                self.supertypes.add(kind)
            names = set(entry.get("fields", {}))
            if entry.get("named"):
                self.fields.setdefault(kind, set()).update(names)
            self.all_fields |= names
            for children in [*entry.get("fields", {}).values(), entry.get("children", {})]:
                for child in children.get("types", []) if children else []:
                    (self.named if child.get("named") else self.anonymous).add(child["type"])


def tokenize(text: str):
    """S-expression tokens: (, ), [, ], strings (decoded), and atoms. Comments dropped."""
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
        elif c == ";":
            while i < n and text[i] != "\n":
                i += 1
        elif c in "()[]":
            yield ("punct", c, i)
            i += 1
        elif c == '"':
            start, i, out = i, i + 1, []
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    i += 1
                    out.append({"n": "\n", "t": "\t", "r": "\r", "0": "\0"}.get(text[i], text[i]))
                else:
                    out.append(text[i])
                i += 1
            if i >= n:
                raise ValueError(f"unterminated string at offset {start}")
            i += 1
            yield ("string", "".join(out), start)
        else:
            start = i
            while i < n and not text[i].isspace() and text[i] not in '()[]";':
                i += 1
            yield ("atom", text[start:i], start)


def line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def check_query(path: Path, text: str, grammar: Grammar) -> list[str]:
    """Problems in one query file, as `file:line: message`."""
    problems: list[str] = []
    # Stack of open groups: ("(", node name or None, is_predicate) / ("[", None, False).
    stack: list[tuple[str, str | None, bool]] = []
    tokens = list(tokenize(text))
    i = 0

    def where(offset: int) -> str:
        return f"{path.name}:{line_of(text, offset)}"

    def in_predicate() -> bool:
        return any(entry[2] for entry in stack)

    def parent_node() -> str | None:
        for kind, name, _ in reversed(stack):
            if kind == "(":
                return name
        return None

    def check_field(name: str, offset: int) -> None:
        parent = parent_node()
        if name not in grammar.all_fields:
            problems.append(f"{where(offset)}: unknown field `{name}`")
        elif (parent and parent not in BUILTIN_NODES and parent not in grammar.supertypes
              and name not in grammar.fields.get(parent, set())):
            problems.append(f"{where(offset)}: node `{parent}` has no field `{name}`")

    while i < len(tokens):
        kind, value, offset = tokens[i]
        if kind == "punct" and value == "(":
            nxt = tokens[i + 1] if i + 1 < len(tokens) else None
            if in_predicate() or (nxt and nxt[0] == "atom" and nxt[1].startswith("#")):
                stack.append(("(", None, True))
                i += 2 if nxt and nxt[0] == "atom" and nxt[1].startswith("#") else 1
                continue
            if nxt and nxt[0] == "atom" and not nxt[1].startswith(("@", "!")) and not nxt[1].endswith(":"):
                name = nxt[1]
                if name not in BUILTIN_NODES and name not in grammar.named:
                    problems.append(f"{where(nxt[2])}: unknown node type `({name})`")
                stack.append(("(", name, False))
                i += 2
                continue
            stack.append(("(", None, False))  # grouping `( ... )` or anonymous `("x")`
        elif kind == "punct" and value == "[":
            stack.append(("[", None, in_predicate()))
        elif kind == "punct" and value in ")]":
            if not stack:
                problems.append(f"{where(offset)}: unbalanced `{value}`")
            else:
                stack.pop()
        elif in_predicate():
            pass
        elif kind == "string":
            if value not in grammar.anonymous:
                problems.append(f"{where(offset)}: unknown anonymous token `\"{value}\"`")
        elif kind == "atom":
            if value.endswith(":") and len(value) > 1:
                check_field(value[:-1], offset)
            elif value.startswith("!") and len(value) > 1:
                check_field(value[1:], offset)
        i += 1
    if stack:
        problems.append(f"{path.name}: unclosed `{stack[-1][0]}`")
    return problems


def git_location() -> list[str]:
    """`git` arguments that open this tree's repository. A copy without `.git` (the WSL gate
    mirror) names the repository's git dir in GIT_DIR_MARKER (scripts/wsl_mirror.py --git-dir);
    neither present -> the rev checks fail below, never skipped."""
    marker = ROOT / GIT_DIR_MARKER
    if not (ROOT / ".git").exists() and marker.is_file():
        git_dir = marker.read_text(encoding="utf-8").strip()
        if git_dir:
            return ["--git-dir", git_dir]
    return ["-C", str(ROOT)]


def git(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["git", *git_location(), *args], capture_output=True, text=True,
                          encoding="utf-8")


def load_grammar(source: str, text: str) -> Grammar:
    try:
        return Grammar(json.loads(text))
    except (json.JSONDecodeError, KeyError, TypeError, AttributeError) as error:
        raise SystemExit(f"{source}: bad node-types.json: {error}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--rev", help="grammar commit to check (default: extension.toml rev)")
    parser.add_argument("--queries", nargs="*", type=Path, help="query files (default: Zed's)")
    args = parser.parse_args()

    with open(ZED / "extension.toml", "rb") as file:
        extension = tomllib.load(file)
    pin = extension.get("grammars", {}).get("crux", {})
    rev = args.rev or pin.get("rev")
    if not rev:
        print("FAIL: extension.toml has no [grammars.crux] rev", file=sys.stderr)
        return 1
    if Path(pin.get("path", "")).as_posix() != GRAMMAR_DIR:
        print(f"FAIL: [grammars.crux] path is not {GRAMMAR_DIR}", file=sys.stderr)
        return 1

    queries = args.queries or sorted((ZED / "languages" / "crux").glob("*.scm"))
    if not queries:
        print("FAIL: no Zed query files", file=sys.stderr)
        return 1

    failures: list[str] = []
    commit = git("rev-parse", "--verify", "--quiet", f"{rev}^{{commit}}")
    if commit.returncode != 0:
        print(f"FAIL: rev {rev} is not a commit in this repository (git {' '.join(git_location())}: "
              f"{commit.stderr.strip()[-300:]}; a copy without .git needs {GIT_DIR_MARKER})",
              file=sys.stderr)
        return 1
    if git("merge-base", "--is-ancestor", rev, "HEAD").returncode != 0:
        failures.append(f"rev {rev[:10]} is not reachable from HEAD (rebased / squashed away?)")
    shown = git("show", f"{rev}:{NODE_TYPES}")
    if shown.returncode != 0:
        print(f"FAIL: rev {rev[:10]} has no {NODE_TYPES}", file=sys.stderr)
        return 1
    grammars = {f"pinned rev {rev[:10]}": load_grammar(f"{rev[:10]}:{NODE_TYPES}", shown.stdout)}
    working = (ROOT / NODE_TYPES).read_text(encoding="utf-8")
    grammars["working tree"] = load_grammar(NODE_TYPES, working)

    for path in queries:
        if path.stat().st_size > MAX_QUERY_BYTES:
            failures.append(f"{path.name}: larger than {MAX_QUERY_BYTES} bytes")
            continue
        text = path.read_text(encoding="utf-8")
        for label, grammar in grammars.items():
            try:
                problems = check_query(path, text, grammar)
            except ValueError as error:
                problems = [f"{path.name}: {error}"]
            failures += [f"{label}: {problem}" for problem in problems]

    if json.loads(shown.stdout) != json.loads(working):
        print(f"note: pinned rev {rev[:10]} grammar differs from the working tree; bump "
              f"extension.toml rev to `git log -1 --format=%H -- {GRAMMAR_DIR}` once committed")
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        print(f"{len(failures)} problem(s). Zed would not load the Crux language: bump "
              f"[grammars.crux] rev in editors/zed/extension.toml to the latest commit touching "
              f"{GRAMMAR_DIR}.", file=sys.stderr)
        return 1
    print(f"ok: {len(queries)} query files match pinned grammar {rev[:10]} and the working tree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
