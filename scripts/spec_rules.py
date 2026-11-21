"""Spec rule map for the D3 spec fold (docs/architecture/docs-consolidation.md, "D3 spec fold plan").

A rule is every heading, numbered list item, diagnostic code (E/P/W + 4 digits) and sentence containing
`must` / `never`. Each gets an id `§n.k`: n = section (`## N.` in the spec; ordinal of `##` headings in an
addendum without numbers; 0 = text before the first section), k = ordinal inside that section. Ids of a
source file are prefixed with its file name: `Crux_Ownership_Refinements.md#§2.3`.

Modes (python -I scripts/spec_rules.py ...):
  map FILE... [-o OUT]           write the rule map of each file (JSON) to OUT or stdout
  --diff MAP [--spec SPEC] [--sources NAME...] [--links LINKS]
                                 every rule of the named sources in MAP (default: all but the spec itself)
                                 must hit SPEC: by text (most of its words + code spans inside one spec rule
                                 or one spec subsection) or by an entry in LINKS ({"<source id>":
                                 "§n.k PREFIX: why"} or "superseded by §n.k HEADING: why"; PREFIX = start of
                                 a heading / rule in spec section n, HEADING = exact heading text there,
                                 k informational). A rule with no
                                 content words and no code spans is never text-matched (needs a link).
                                 Prints unmapped ids; exit 1 if any.
  --selftest                     matcher guard checks (vacuous rule, code word boundary, link forms)
Defaults: SPEC = docs/Crux_Language_Spec.md, LINKS = docs/archive/spec/rule-links.json.
"""
import json
import os
import re
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
DEFAULT_SPEC = os.path.join(ROOT, "docs", "Crux_Language_Spec.md")
DEFAULT_LINKS = os.path.join(ROOT, "docs", "archive", "spec", "rule-links.json")

NUMBERED_SECTION = re.compile(r"^##\s+(\d+)\.\s")
HEADING = re.compile(r"^(#{1,6})\s+(.*\S)\s*$")
NUMBERED_ITEM = re.compile(r"^\s*\d+[.)]\s+(.*)$")
CODE = re.compile(r"\b[EPW]\d{4}\b")
MODAL = re.compile(r"\b(must|never)\b", re.IGNORECASE)
SENTENCE_END = re.compile(r"(?<=[.!?;:])\s+(?=[A-Z`(\[*])")
WORD = re.compile(r"[a-z0-9_]+")
SPAN = re.compile(r"`([^`]+)`")
STOP = set("""the and for with that this from into are not its can may use any all one each only when then than
their there which have been does also must never under over other more most such were will would should
these those them they what whose where while ever even still same some""".split())
THRESHOLD = 0.75


def rules_of(path):
    """Ordered rules of one Markdown file: [{id, kind, text, section}]."""
    with open(path, encoding="utf-8") as handle:
        lines = handle.read().splitlines()
    numbered = any(NUMBERED_SECTION.match(line) for line in lines)
    section, ordinal, counter, out = 0, 0, {}, []
    paragraph, in_fence = [], False

    def add(kind, text, section_key):
        counter[section_key] = counter.get(section_key, 0) + 1
        out.append({"id": f"§{section_key}.{counter[section_key]}", "kind": kind, "text": text.strip()})

    def flush():
        text = " ".join(part.strip() for part in paragraph).strip()
        paragraph.clear()
        if not text:
            return
        for sentence in SENTENCE_END.split(text):
            if MODAL.search(sentence):
                add("modal", sentence, section)
            for code in sorted(set(CODE.findall(sentence))):
                add("code", code, section)

    for line in lines:
        if line.lstrip().startswith(("```", "~~~")):
            flush()
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        heading = HEADING.match(line)
        if heading:
            flush()
            level = len(heading.group(1))
            match = NUMBERED_SECTION.match(line)
            if match:
                section = int(match.group(1))
            elif level == 2 and not numbered:
                ordinal += 1
                section = ordinal
            add("heading", heading.group(2), section)
            continue
        item = NUMBERED_ITEM.match(line)
        if item:
            flush()
            add("numbered", item.group(1), section)
            paragraph.append(item.group(1))
            continue
        if not line.strip() or line.lstrip().startswith(("- ", "* ", "|")):
            flush()
        paragraph.append(line)
    flush()
    return out


def tokens(text):
    words = {w for w in WORD.findall(text.lower()) if len(w) >= 3 and w not in STOP}
    spans = {s.strip() for s in SPAN.findall(text) if len(s.strip()) >= 2}
    return words, spans


def spec_units(spec_path):
    """Spec rules plus each subsection's whole text (the unit a paraphrased rule lands in)."""
    with open(spec_path, encoding="utf-8") as handle:
        text = handle.read()
    rules = rules_of(spec_path)
    units, current_id, buffer, section = [], "§0.0", [], 0
    by_heading = iter([r for r in rules if r["kind"] == "heading"])
    in_fence = False
    for line in text.splitlines():
        if line.lstrip().startswith(("```", "~~~")):
            in_fence = not in_fence
        if not in_fence and HEADING.match(line):
            if buffer:
                units.append((current_id, "\n".join(buffer)))
            buffer = []
            current_id = next(by_heading)["id"]
        buffer.append(line)
    if buffer:
        units.append((current_id, "\n".join(buffer)))
    units += [(r["id"], r["text"]) for r in rules]
    return [(uid, tokens(body), body) for uid, body in units], text


def vacuous(rule):
    """No content words and no code spans: a text match would be meaningless -> needs a link."""
    if rule["kind"] == "code":
        return False
    words, spans = tokens(rule["text"])
    return not words and not spans


def hit(rule, units, spec_text):
    if rule["kind"] == "code":
        code = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(rule["text"]) + r"(?![A-Za-z0-9_])")
        return next((uid for uid, _, body in units if code.search(body)), None)
    if vacuous(rule):
        return None
    words, spans = tokens(rule["text"])
    best, best_score = None, 0.0
    for uid, (unit_words, _), body in units:
        word_score = len(words & unit_words) / len(words) if words else 1.0
        span_score = sum(1 for s in spans if s in body) / len(spans) if spans else 1.0
        score = min(word_score, span_score if spans else 1.0) if rule["kind"] != "heading" else word_score
        if score > best_score:
            best, best_score = uid, score
    return best if best_score >= THRESHOLD else None


LINK = re.compile(r"^(?:superseded by )?§(\d+)(?:\.\d+)?\s+(.+?)(?::\s|$)")
SECTION_NUMBER = re.compile(r"^\d+\.\s+")


def link_resolves(target, spec_rules):
    """'§n.k PREFIX: why' (or '§n PREFIX: why') resolves when a rule of spec section n starts with PREFIX
    (k may drift). A `## N. Title` heading also matches without its 'N. ' number, so a link to a top-level
    section reads '§17 Compiler architecture ...' instead of repeating the number.

    'superseded by §n.k HEADING: why' names the winning unit by its exact heading text: a prefix would keep
    resolving after the heading is renamed / repurposed, silently detaching the supersession record.
    """
    match = LINK.match(target)
    if not match:
        return False
    section, prefix = match.group(1), match.group(2).strip()
    in_section = [r for r in spec_rules if r["id"].split(".")[0] == f"§{section}"]

    def texts(rule):
        if rule["kind"] == "heading":
            return (rule["text"], SECTION_NUMBER.sub("", rule["text"]))
        return (rule["text"],)

    if target.startswith("superseded by "):
        return any(r["kind"] == "heading" and prefix in texts(r) for r in in_section)
    return any(t.startswith(prefix) for r in in_section for t in texts(r))


def diff(map_path, spec_path, sources, links_path):
    with open(map_path, encoding="utf-8") as handle:
        before = json.load(handle)
    links = {}
    if os.path.exists(links_path):
        with open(links_path, encoding="utf-8") as handle:
            links = {k: v for k, v in json.load(handle).items() if not k.startswith("_")}
    units, spec_text = spec_units(spec_path)
    spec_rules = rules_of(spec_path)
    spec_name = os.path.basename(spec_path)
    names = sources or [name for name in before if name != spec_name]
    unmapped, total, linked = [], 0, 0
    for source_id, target in links.items():
        if not link_resolves(target, spec_rules):
            unmapped.append(f"{source_id} [link] target not in spec: {target[:110]}")
    for name in names:
        if name not in before:
            print(f"unknown source in map: {name}")
            return 1
        for rule in before[name]["rules"]:
            total += 1
            source_id = f"{name}#{rule['id']}"
            if source_id in links:
                linked += 1
                continue
            if vacuous(rule):
                unmapped.append(f"{source_id} [{rule['kind']}, needs-link] {rule['text'][:110]}")
            elif hit(rule, units, spec_text) is None:
                unmapped.append(f"{source_id} [{rule['kind']}] {rule['text'][:110]}")
    for line in unmapped:
        print("unmapped:", line)
    print(f"spec_rules diff: {total} source rules, {linked} linked, {len(unmapped)} unmapped")
    return 1 if unmapped else 0


def selftest():
    """Matcher guards: vacuous rules never auto-map, codes match on word boundaries, both link forms parse."""
    units = [("§1.1", tokens("Diagnostic E00012 and other text"), "Diagnostic E00012 and other text"),
             ("§1.2", tokens("E0002 is here"), "E0002 is here")]
    spec_rules = [{"id": "§3.4", "kind": "heading", "text": "Interfaces and impl blocks"}]
    checks = [
        ("vacuous heading needs a link", vacuous({"kind": "heading", "text": "1. A"})),
        ("vacuous heading not text-matched", hit({"kind": "heading", "text": "1. A"}, units, "") is None),
        ("E0001 does not match inside E00012", hit({"kind": "code", "text": "E0001"}, units, "") is None),
        ("E0002 matches whole code", hit({"kind": "code", "text": "E0002"}, units, "") == "§1.2"),
        ("plain link resolves", link_resolves("§3.9 Interfaces: why", spec_rules)),
        ("superseded link resolves", link_resolves("superseded by §3.1 Interfaces and impl blocks: why",
                                                   spec_rules)),
        ("superseded link to a renamed heading fails",
         not link_resolves("superseded by §3.1 Interfaces: why", spec_rules)),
        ("wrong section link fails", not link_resolves("§4.1 Interfaces: why", spec_rules)),
        ("top-level link without its number resolves",
         link_resolves("§17 Compiler architecture: why",
                       [{"id": "§17.1", "kind": "heading", "text": "17. Compiler architecture and build"}])),
    ]
    failed = [name for name, ok in checks if not ok]
    for name in failed:
        print("selftest FAIL:", name)
    print(f"spec_rules selftest: {len(checks) - len(failed)}/{len(checks)} pass")
    return 1 if failed else 0


def main(argv):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    if argv and argv[0] == "--selftest":
        return selftest()
    if argv and argv[0] == "map":
        files, out = [], None
        rest = iter(argv[1:])
        for arg in rest:
            if arg == "-o":
                out = next(rest)
            else:
                files.append(arg)
        data = {os.path.basename(f): {"rules": rules_of(f)} for f in files}
        text = json.dumps(data, ensure_ascii=False, indent=1) + "\n"
        if out:
            with open(out, "w", encoding="utf-8", newline="\n") as handle:
                handle.write(text)
        else:
            sys.stdout.write(text)
        return 0
    if argv and argv[0] == "--diff":
        map_path, spec, links, sources = argv[1], DEFAULT_SPEC, DEFAULT_LINKS, []
        rest = iter(argv[2:])
        for arg in rest:
            if arg == "--spec":
                spec = next(rest)
            elif arg == "--links":
                links = next(rest)
            elif arg == "--sources":
                sources = list(rest)
        return diff(map_path, spec, sources, links)
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
