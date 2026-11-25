"""Crux GDB pretty-printers (H1.3b, docs/architecture/debug-sanitizers.md H1.3; docs/TOOLCHAIN.md).

Load once per session (or from ~/.gdbinit):
    source <toolchain>/share/crux/debug/crux_gdb.py

Same kinds as crux_lldb.py (D296, D297, D501): Slice<T> / SliceMut<T> -> len + elements;
std::collection::array_list::ArrayList<T> -> len + elements; std::string::String -> its text;
Optional<T> -> none | some(v); Result<T, E> -> ok(v) | err(e); payload enums -> the active
variant + its fields; i8 / u8 print as numbers.
"""

import re

import gdb


def _tag(value):
    tag = value["tag"]
    return int(tag), str(tag)


def _fields(value):
    return [field.name for field in value.type.strip_typedefs().fields()]


class ViewPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        return f"len={int(self.value['len'])}"

    def children(self):
        pointer = self.value["ptr"]
        for index in range(int(self.value["len"])):
            yield f"[{index}]", (pointer + index).dereference()

    def display_hint(self):
        return "array"


class ListPrinter(ViewPrinter):
    """std::collection::array_list::ArrayList<T> {ptr, count, room, alloc}: the `count` live elements (R5.4c)."""

    def to_string(self):
        return f"len={int(self.value['count'])}"

    def children(self):
        pointer = self.value["ptr"]
        for index in range(int(self.value["count"])):
            yield f"[{index}]", (pointer + index).dereference()


TEXT_LIMIT = 256  # bytes of a String shown; gdb marks the cut itself


class StringPrinter:
    """std::string::String {bytes: ArrayList<u8>}: the UTF-8 text (R5.5c)."""

    def __init__(self, value):
        self.value = value

    def to_string(self):
        data = self.value["bytes"]
        count = int(data["count"])
        if count == 0:
            return ""
        return data["ptr"].lazy_string(encoding="utf-8", length=min(count, TEXT_LIMIT))

    def display_hint(self):
        return "string"


class OptionalPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        tag, _ = _tag(self.value)
        return "some" if tag == 1 else "none"

    def children(self):
        tag, _ = _tag(self.value)
        if tag == 1:
            yield "value", self.value["value"]


class ResultPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        tag, _ = _tag(self.value)
        return "ok" if tag == 0 else "err"

    def children(self):
        tag, _ = _tag(self.value)
        name = "ok" if tag == 0 else "err"
        if name in _fields(self.value):
            yield name, self.value[name]


class EnumPrinter:
    def __init__(self, value):
        self.value = value

    def to_string(self):
        _, name = _tag(self.value)
        return name

    def children(self):
        _, name = _tag(self.value)
        if name in _fields(self.value):
            payload = self.value[name]
            for field in payload.type.strip_typedefs().fields():
                yield field.name, payload[field.name]


class ByteInt:
    """i8 / u8 (`signed char` / `unsigned char` in DWARF from clang-like names) as a number."""

    def __init__(self, value):
        self.value = value

    def to_string(self):
        return str(int(self.value))


def _is_payload_enum(type_):
    if type_.code != gdb.TYPE_CODE_STRUCT:
        return False
    fields = type_.fields()
    return bool(fields) and fields[0].name == "tag" and str(fields[0].type).endswith("::tag")


_PATTERNS = [
    (re.compile(r"^(struct )?Slice(Mut)?<.+>$"), ViewPrinter),
    (re.compile(r"^(struct )?std::collection::array_list::ArrayList<.+>$"), ListPrinter),
    (re.compile(r"^(struct )?std::string::String$"), StringPrinter),
    (re.compile(r"^(struct )?Optional<.+>$"), OptionalPrinter),
    (re.compile(r"^(struct )?Result<.+>$"), ResultPrinter),
]


def lookup(value):
    type_ = value.type.strip_typedefs()
    name = str(type_.unqualified())
    for pattern, printer in _PATTERNS:
        if pattern.match(name):
            return printer(value)
    # DWARF `i8` reads back as plain `char` on Linux; Crux `char` is UTF-32, never C `char`.
    if name in ("i8", "u8", "char", "signed char", "unsigned char", "int8_t", "uint8_t"):
        return ByteInt(value)
    if _is_payload_enum(type_):
        return EnumPrinter(value)
    return None


def register():
    # Sourcing twice must not stack two copies.
    gdb.pretty_printers[:] = [p for p in gdb.pretty_printers if getattr(p, "__name__", "") != "lookup"
                              or getattr(p, "__module__", "") != __name__]
    gdb.pretty_printers.append(lookup)


register()
