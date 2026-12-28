"""The lines of a scene or prefab file, read as the engine reads them (SceneSectionHeader.h, SceneIO.cpp)."""

from __future__ import annotations

import re
from collections.abc import Iterator
from dataclasses import dataclass

UTF8_BOM = b"\xef\xbb\xbf"
_LINE = re.compile(rb"[^\n]+")
_SECTION_KIND = re.compile(rb"\[\s*([^\s\]]+)")
# A value is quoted or runs to the next space. A quoted value has no escape: it ends at the next quote.
_ATTRIBUTE = re.compile(rb'([A-Za-z0-9_.]+)\s*=\s*(?:"([^"]*)"|([^\s"]\S*))')


@dataclass
class Line:
    number: int
    start: int  # the offset of `text` in the file
    text: bytes  # without the spaces around it


@dataclass
class Attribute:
    value: bytes
    start: int  # the offset of `value` in the file


@dataclass
class Section:
    kind: str
    attributes: dict[str, Attribute]
    line: int

    def value(self, key: str) -> bytes | None:
        attribute = self.attributes.get(key)
        return attribute.value if attribute else None


@dataclass
class FieldLine:
    """`address/Component.field = value`. The address leads from the root of an instance to a part, b"" for the root."""

    address: bytes
    component: str  # in lower case, as `field_name`
    field_name: str
    value: bytes


@dataclass
class PartChange:
    """`+address/Component`, `-address/Component` or `-entity address`, or a component alone, which adds it."""

    address: bytes
    component: str | None  # in lower case; None for a part that goes
    is_added: bool


def lines(data: bytes) -> Iterator[Line]:
    """Each line of `data` that holds text and is no comment."""
    number, counted = 1, 0
    for match in _LINE.finditer(data, len(UTF8_BOM) if data.startswith(UTF8_BOM) else 0):
        number += data.count(b"\n", counted, match.start())
        counted = match.start()
        text = match.group().strip(b" \t\r")
        if text and text[:1] != b";":
            yield Line(number, match.start() + match.group().index(text), text)


def line_end(data: bytes, start: int) -> int:
    """The end of the line that has `start` in it, before its line break."""
    end = data.find(b"\n", start)
    return len(data) if end < 0 else end - (data[end - 1:end] == b"\r")


def line_break(data: bytes) -> bytes:
    """The line break of a file, as the line of its header has it."""
    return b"\r\n" if data[line_end(data, 0):].startswith(b"\r") else b"\n"


def section_kind(text: bytes) -> str | None:
    """The type of the section header `text` (`[type key=value ...]`, without spaces around it), or None."""
    kind = _SECTION_KIND.match(text) if text[-1:] == b"]" else None
    return kind.group(1).decode("ascii", "replace").lower() if kind else None


def section(line: Line) -> Section | None:
    """The section that `line` starts, or None for another line."""
    kind = section_kind(line.text)
    if not kind:
        return None
    attributes = {}
    for match in _ATTRIBUTE.finditer(line.text, _SECTION_KIND.match(line.text).end(), len(line.text) - 1):
        group = 3 if match.group(2) is None else 2
        attributes[match.group(1).decode().lower()] = Attribute(match.group(group), line.start + match.start(group))
    return Section(kind, attributes, line.number)


def sections(data: bytes) -> Iterator[tuple[Section, list[Line]]]:
    """Each section of a file with the lines below its header."""
    header, body = None, []
    for line in lines(data):
        next_header = section(line)
        if not next_header:
            body.append(line)
            continue
        if header:
            yield header, body
        header, body = next_header, []
    if header:
        yield header, body


def field_line(line: Line) -> FieldLine | None:
    """What the line of a component's field says, or None for another line."""
    left, equals, right = line.text.partition(b"=")
    if not equals or line.text[:1] == b"[":
        return None
    address, _, name = left.rstrip().rpartition(b"/")
    component, dot, field = name.partition(b".")
    if not dot:
        return None
    return FieldLine(address, component.decode("ascii", "replace").lower(), field.decode("ascii", "replace").lower(),
                     right.strip())


def part_change(line: Line) -> PartChange | None:
    """The component or the part that the line adds or takes away, or None for another line."""
    if b"=" in line.text or line.text[:1] == b"[":
        return None
    is_added = line.text[:1] != b"-"
    text = line.text.lstrip(b"+-")
    word, _, removed = text.partition(b" ")
    if not is_added and word.lower() == b"entity" and removed.strip():
        return PartChange(removed.strip(), None, False)
    address, _, component = text.rpartition(b"/")
    return PartChange(address, component.decode("ascii", "replace").lower(), is_added)
