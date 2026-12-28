"""The conversion of the short names that an older engine gave an object with a long path.

A name had at most 63 bytes. A scene or prefab names a part of a prefab by its path: the id of the instance and the ids
down to the part, joined by '.'. Where the path is longer, the older engine wrote another name:

- for a part of a prefab, 16 hexadecimal digits of the hash of the path, '~' and the id of the part;
- for another object of a subscene, the start of the path.

Each such name becomes the path that it stands for, when exactly one object of the scene has it. The hash proves the
object, so a prefab is found by the end of its path, in any asset folder of the project and of its packages.
"""

from __future__ import annotations

import re
from collections import defaultdict
from collections.abc import Iterator

from project_conversion.fnv1a import fnv1a64
from project_conversion.project import Project
from project_conversion.project_files import ProjectFiles, as_text, join
from project_conversion.scene_text import Attribute, lines, section

LONGEST_SHORT_NAME = 63
SHORTEST_START = LONGEST_SHORT_NAME - 3  # a cut inside a UTF-8 character moves to its start
HASH_LENGTH = len("0123456789abcdef~")
HASHED_NAME = re.compile(rb"([0-9a-f]{16})~([^./~\"]+)")
QUOTED = re.compile(rb'"([^"]*)"')


def convert(project: Project) -> None:
    names = _Names(project)
    changed, hashed, starts = {}, 0, 0
    for path in project.scene_texts():
        text = project.texts[path]
        if not HASHED_NAME.search(text) and not names.has_subscenes(path):
            continue
        pieces, end = [], 0
        for place, whole in _edits(project, names, path):
            pieces += text[end:place.start], whole
            end = place.start + len(place.value)
            is_hashed = bool(HASHED_NAME.fullmatch(place.value))
            hashed, starts = hashed + is_hashed, starts + (not is_hashed)
        changed[path] = b"".join(pieces) + text[end:]
    project.texts.update(changed)
    if hashed or starts:
        project.notes.append(f"{hashed} hashed name(s) and {starts} name(s) cut at {LONGEST_SHORT_NAME} characters become "
                             "paths.")


def _edits(project: Project, names: _Names, path: str) -> Iterator[tuple[Attribute, bytes]]:
    """The places of the short names in the file, in its order, each with the path that it becomes."""
    is_named_in = True
    for line in lines(project.texts[path]):
        header = section(line)
        if header:
            is_named_in = header.kind != "hierarchy_ui"  # its names are the rows that the Hierarchy shows open
            parent = header.attributes.get("parent")
            whole = names.whole(path, parent.value) if parent else []
            if len(whole) == 1:
                yield parent, whole[0]
            elif parent and names.is_lost(path, parent.value, whole):
                child = as_text(header.value("id") or b"")
                project.problems.append(
                    f'{path}:{line.number}: the parent "{as_text(parent.value)}" of "{child}" ' +
                    (_why_lost(names, path, whole) or "names no part: a prefab does not have it any more. Write another "
                                                      "parent."))
            continue
        if not is_named_in or b"=" not in line.text:
            continue
        for match in QUOTED.finditer(line.text):
            whole = names.whole(path, match.group(1))
            if len(whole) == 1:
                yield Attribute(match.group(1), line.start + match.start(1)), whole[0]
            elif names.is_lost(path, match.group(1), whole):
                place, why = f'{path}:{line.number}: "{as_text(match.group(1))}" ', _why_lost(names, path, whole)
                (project.problems if why else project.notes).append(
                    place + (why or "names no object of this scene. It stays, and the field is empty when the scene opens."))


def _why_lost(names: _Names, path: str, whole: list[bytes]) -> str | None:
    """What a person can do to get the path of a short name, or None when the object is gone."""
    if whole:
        parts = ", ".join(f'"{as_text(name)}"' for name in whole)
        return f"is the short name of more than one object: {parts}. Write one of them."
    if missing := names.missing_prefabs(path):
        return "names no part that the script found, and the scene has a prefab outside this folder: " + \
            ", ".join(sorted(missing)) + ". Run the script with --packages and the folder that has this file. When no " \
            "folder has it any more, write the name of another object."
    return None


class _Names:
    """The names of the objects of each scene and prefab file of a project."""

    def __init__(self, project: Project):
        self._files = ProjectFiles(project)
        self._parts: dict[str, list[bytes]] = {}
        self._objects: dict[str, tuple[set[bytes], set[bytes]]] = {}
        self._long_parts: dict[str, dict[bytes, list[bytes]]] = {}
        self._by_hashed_name: dict[tuple[str, bytes], dict[bytes, list[bytes]]] = {}

    def has_subscenes(self, path: str) -> bool:
        return bool(self._files.document(path).subscenes)

    def whole(self, path: str, name: bytes) -> list[bytes]:
        """The paths that `name` stands for in the file `path`, sorted. Empty for a name that is no short one."""
        hashed = HASHED_NAME.fullmatch(name)
        is_start = SHORTEST_START <= len(name) <= LONGEST_SHORT_NAME and self.has_subscenes(path)
        if not hashed and not is_start:
            return []
        if hashed:
            return self._parts_by_hashed_name(path, hashed.group(2)).get(name, [])
        of_prefabs, others = self._objects_of(path)
        if name in of_prefabs or name in others:
            return []
        return sorted(other for other in others if other.startswith(name) and start_of(other) == name)

    def is_lost(self, path: str, name: bytes, whole: list[bytes]) -> bool:
        """Whether `name`, which stands for the objects `whole` in the file `path`, is a short name and not one path."""
        return len(whole) != 1 and bool(whole or HASHED_NAME.search(name)) and \
            not any(name in objects for objects in self._objects_of(path))

    def missing_prefabs(self, path: str, passed: frozenset[str] = frozenset()) -> set[str]:
        """The files that the scene or prefab `path` places, also through another one, and that the script did not find."""
        document, missing = self._files.document(path), set()
        for _, source in document.prefabs + document.subscenes:
            sources = self._files.sources(path, source)
            if not sources:
                missing.add(self._files.resource(path, source)[0])
            for file in set(sources) - passed - {path}:
                missing |= self.missing_prefabs(file, passed | {path})
        return missing

    def _parts_by_hashed_name(self, path: str, id: bytes) -> dict[bytes, list[bytes]]:
        """The names in the file `path` that were too long for the older engine, of the parts with the id `id`."""
        if (path, id) not in self._by_hashed_name:
            by_name = self._by_hashed_name[path, id] = defaultdict(list)
            for part in sorted(self._long_parts_of(path).get(id, [])):
                by_name[hashed_name(part)].append(part)
        return self._by_hashed_name[path, id]

    def _long_parts_of(self, path: str) -> dict[bytes, list[bytes]]:
        """The names of parts in the file `path` that were too long for the older engine, by the id of the part."""
        if path not in self._long_parts:
            by_id = self._long_parts[path] = defaultdict(list)
            for part in self._objects_of(path)[0]:
                if len(part) > LONGEST_SHORT_NAME:
                    by_id[hashed_name(part)[HASH_LENGTH:]].append(part)
        return self._long_parts[path]

    def _objects_of(self, path: str) -> tuple[set[bytes], set[bytes]]:
        """The names that the file has for its objects: those that prefabs placed, and the others."""
        if path in self._objects:
            return self._objects[path]
        of_prefabs, others = self._objects[path] = set(), set()  # already here for a file that holds itself
        document = self._files.document(path)
        others.update(document.entities)
        for id, source in document.prefabs:
            for prefab in self._files.sources(path, source):
                of_prefabs.update(join(id, part) for part in self._parts_of(prefab))
        for id, source in document.subscenes:
            others.add(id)
            for scene in self._files.sources(path, source):
                in_scene = self._objects_of(scene)
                of_prefabs.update([join(id, name) for name in in_scene[0]])  # a list: a scene can hold itself
                others.update([join(id, name) for name in in_scene[1]])
        return of_prefabs, others

    def _parts_of(self, path: str) -> list[bytes]:
        """The address of each entity of the prefab file `path` under its root. The root has the address b""."""
        if path in self._parts:
            return self._parts[path]
        parts = self._parts[path] = []  # already here for a prefab that holds itself
        document = self._files.document(path)
        nested = {id: [part for prefab in self._files.sources(path, source) for part in self._parts_of(prefab)]
                  for id, source in document.prefabs}
        for id in document.entities:
            parts.append(self._address(path, id))
        for id, addresses in nested.items():
            instance = self._address(path, id)
            parts.extend(join(instance, address) for address in addresses)
        return parts

    def _address(self, path: str, id: bytes) -> bytes:
        def whole(parent: bytes) -> bytes:
            names = self.whole(path, parent)
            return names[0] if len(names) == 1 else parent
        return self._files.document(path).address(id, whole)


def hashed_name(path: bytes) -> bytes:
    """The name that the older engine gave a part with a long path: the FNV-1a hash, '~' and the id of the part. The
    instance of a prefab in a subscene could have so long an id that the engine cut this name too."""
    return start_of(b"%016x~%s" % (fnv1a64(path), _last_id(path)))


def start_of(path: bytes) -> bytes:
    """The start that the older engine kept of a long path: 63 bytes, and never a part of a UTF-8 character."""
    end = LONGEST_SHORT_NAME
    while len(path) > end and path[end] & 0xC0 == 0x80:
        end -= 1
    return path[:end]


def _last_id(path: bytes) -> bytes:
    return path[path.rfind(b".") + 1:]
