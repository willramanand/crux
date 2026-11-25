"""Crux LLDB formatters (H1.3b, docs/architecture/debug-sanitizers.md H1.3; docs/TOOLCHAIN.md).

Load once per session (or from ~/.lldbinit):
    command script import <toolchain>/share/crux/debug/crux_lldb.py

Shapes as cruxc describes them (D296, D297, D501):
  Slice<T> / SliceMut<T>   {ptr: *T, len: usize}         -> len=N + the N elements
  ArrayList<T>             {ptr, count, room, alloc}      -> len=N + the N elements (R5.4c)
  String                   {bytes: ArrayList<u8>}         -> the text, quoted (R5.5c)
  Optional<T>              {tag: OptionalTag, value: T}  -> none | some(v), value only when some
  Result<T, E>             {tag: ResultTag, ok: T, err: E} -> ok(v) | err(e), the active payload only
  payload enum             {tag: <E>::tag, <Variant>: {fields}...} -> active variant + its fields
  i8 / u8                  printed as numbers, not characters (D295)
"""

import json

import lldb

MODULE = __name__


def _text(value):
    """A short one-line rendering of `value` (its value, else its summary)."""
    if value is None or not value.IsValid():
        return "?"
    text = value.GetValue()
    if text is None:
        text = value.GetSummary()
    return text if text is not None else "{...}"


def _tag(value):
    tag = value.GetNonSyntheticValue().GetChildMemberWithName("tag")
    return tag.GetValueAsUnsigned(0), tag.GetValue()


class ViewProvider:
    """Slice<T> / SliceMut<T>: the elements behind `ptr`, `len` of them. Also
    `ArrayList<T>` (`LEN = "count"`, R5.4c): the first `count` of its `room` slots."""

    LEN = "len"

    def __init__(self, value, internal_dict):
        self.value = value
        self.update()

    def update(self):
        raw = self.value.GetNonSyntheticValue()
        self.ptr = raw.GetChildMemberWithName("ptr")
        self.len = raw.GetChildMemberWithName(self.LEN).GetValueAsUnsigned(0)
        self.element = self.ptr.GetType().GetPointeeType()
        self.size = self.element.GetByteSize()
        return False

    def num_children(self, max_count=None):
        if max_count is not None:
            return min(self.len, max_count)
        return self.len

    def get_child_index(self, name):
        try:
            return int(name.lstrip("[").rstrip("]"))
        except ValueError:
            return -1

    def get_child_at_index(self, index):
        if index < 0 or index >= self.len or self.size == 0:
            return None
        address = self.ptr.GetValueAsUnsigned(0) + index * self.size
        return self.value.CreateValueFromAddress(f"[{index}]", address, self.element)

    def has_children(self):
        return True


def view_summary(value, internal_dict):
    raw = value.GetNonSyntheticValue()
    return f"len={raw.GetChildMemberWithName('len').GetValueAsUnsigned(0)}"


class ListProvider(ViewProvider):
    """std::collection::array_list::ArrayList<T> {ptr, count, room, alloc}: the `count` live elements."""

    LEN = "count"


def list_summary(value, internal_dict):
    raw = value.GetNonSyntheticValue()
    return f"len={raw.GetChildMemberWithName('count').GetValueAsUnsigned(0)}"


TEXT_LIMIT = 256  # bytes of a String shown; longer text ends in an ellipsis


def string_summary(value, internal_dict):
    """std::string::String {bytes: ArrayList<u8>}: the text, quoted (R5.5c). It is always well-formed
    UTF-8, so only the TEXT_LIMIT cut can split a scalar (shown as U+FFFD)."""
    raw = value.GetNonSyntheticValue().GetChildMemberWithName("bytes")
    pointer = raw.GetChildMemberWithName("ptr").GetValueAsUnsigned(0)
    count = raw.GetChildMemberWithName("count").GetValueAsUnsigned(0)
    if count == 0:
        return '""'
    process = value.GetProcess()
    error = lldb.SBError()
    data = process.ReadMemory(pointer, min(count, TEXT_LIMIT), error)
    if not error.Success() or data is None:
        return "<unreadable>"
    text = bytes(data).decode("utf-8", errors="replace")
    shown = json.dumps(text, ensure_ascii=False)
    return shown + "..." if count > TEXT_LIMIT else shown


class OptionalProvider:
    """Optional<T>: `value` only when the tag is some."""

    def __init__(self, value, internal_dict):
        self.value = value

    def update(self):
        return False

    def _active(self):
        tag, _ = _tag(self.value)
        return self.value.GetNonSyntheticValue().GetChildMemberWithName("value") if tag == 1 else None

    def num_children(self, max_count=None):
        return 1 if self._active() else 0

    def get_child_index(self, name):
        return 0 if name == "value" and self._active() else -1

    def get_child_at_index(self, index):
        return self._active() if index == 0 else None

    def has_children(self):
        return self._active() is not None


def optional_summary(value, internal_dict):
    tag, _ = _tag(value)
    if tag != 1:
        return "none"
    return f"some({_text(value.GetNonSyntheticValue().GetChildMemberWithName('value'))})"


class ResultProvider:
    """Result<T, E>: the active payload only (`ok` is absent for a void T)."""

    def __init__(self, value, internal_dict):
        self.value = value

    def update(self):
        return False

    def _active(self):
        tag, _ = _tag(self.value)
        child = self.value.GetNonSyntheticValue().GetChildMemberWithName("ok" if tag == 0 else "err")
        return child if child.IsValid() else None

    def num_children(self, max_count=None):
        return 1 if self._active() else 0

    def get_child_index(self, name):
        active = self._active()
        return 0 if active and active.GetName() == name else -1

    def get_child_at_index(self, index):
        return self._active() if index == 0 else None

    def has_children(self):
        return self._active() is not None


def result_summary(value, internal_dict):
    tag, _ = _tag(value)
    name = "ok" if tag == 0 else "err"
    child = value.GetNonSyntheticValue().GetChildMemberWithName(name)
    return f"{name}({_text(child)})" if child.IsValid() else name


def is_payload_enum(sbtype, internal_dict):
    """A Crux payload enum: a struct whose first member is `tag` of type `<E>::tag`."""
    sbtype = sbtype.GetCanonicalType()
    if sbtype.GetTypeClass() not in (lldb.eTypeClassStruct, lldb.eTypeClassClass):
        return False
    if sbtype.GetNumberOfFields() < 1:
        return False
    first = sbtype.GetFieldAtIndex(0)
    return first.GetName() == "tag" and first.GetType().GetName().endswith("::tag")


class EnumProvider:
    """Payload enum: the active variant's fields (a fieldless variant has none)."""

    def __init__(self, value, internal_dict):
        self.value = value

    def update(self):
        return False

    def _payload(self):
        _, name = _tag(self.value)
        if not name:
            return None
        payload = self.value.GetNonSyntheticValue().GetChildMemberWithName(name)
        return payload if payload.IsValid() else None

    def num_children(self, max_count=None):
        payload = self._payload()
        return payload.GetNumChildren() if payload else 0

    def get_child_index(self, name):
        payload = self._payload()
        if not payload:
            return -1
        for index in range(payload.GetNumChildren()):
            if payload.GetChildAtIndex(index).GetName() == name:
                return index
        return -1

    def get_child_at_index(self, index):
        payload = self._payload()
        return payload.GetChildAtIndex(index) if payload else None

    def has_children(self):
        return self.num_children() > 0


def enum_summary(value, internal_dict):
    _, name = _tag(value)
    return name if name else f"<invalid tag {_tag(value)[0]}>"


def __lldb_init_module(debugger, internal_dict):
    def run(command):
        debugger.HandleCommand(command)

    category = "-w crux"
    for pattern in ("^Slice<.+>$", "^SliceMut<.+>$"):
        run(f'type synthetic add {category} -x "{pattern}" -l {MODULE}.ViewProvider')
        run(f'type summary add -e {category} -x "{pattern}" -F {MODULE}.view_summary')
    # R5.4c / R5.5c: std::collection::array_list::ArrayList<T> lists its elements, std::string::String shows its text.
    run(f'type synthetic add {category} -x "^std::collection::array_list::ArrayList<.+>$" -l {MODULE}.ListProvider')
    run(f'type summary add -e {category} -x "^std::collection::array_list::ArrayList<.+>$" -F {MODULE}.list_summary')
    run(f'type summary add {category} -x "^std::string::String$" -F {MODULE}.string_summary')
    run(f'type synthetic add {category} -x "^Optional<.+>$" -l {MODULE}.OptionalProvider')
    run(f'type summary add -e {category} -x "^Optional<.+>$" -F {MODULE}.optional_summary')
    run(f'type synthetic add {category} -x "^Result<.+>$" -l {MODULE}.ResultProvider')
    run(f'type summary add -e {category} -x "^Result<.+>$" -F {MODULE}.result_summary')
    run(f"type synthetic add {category} --recognizer-function {MODULE}.is_payload_enum -l {MODULE}.EnumProvider")
    run(f"type summary add -e {category} --recognizer-function {MODULE}.is_payload_enum -F {MODULE}.enum_summary")
    # D295: CodeView (and lldb's builtin mapping) shows 1-byte ints as characters. DWARF `i8`
    # reads back as plain `char` on Linux; Crux `char` is a UTF-32 type, never C `char`.
    for name, form in (("signed char", "d"), ("unsigned char", "u"), ("char", "d"),
                       ("int8_t", "d"), ("uint8_t", "u")):
        run(f'type format add {category} -f {form} "{name}"')
    run("type category enable crux")
