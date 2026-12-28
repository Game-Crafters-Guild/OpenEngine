"""The scenes, the prefabs and the other assets of a project, found by the names that a scene has for them."""

from __future__ import annotations

import json
import posixpath
import re
from collections import defaultdict
from collections.abc import Callable

from project_conversion.project import ASSET_DATABASE_NAME, Project
from project_conversion.scene_text import Section, lines, section

_LINK = re.compile(r'(path|guid)="([^"]*)"')


class Document:
    """The sections of a scene or prefab file."""

    def __init__(self, text: bytes):
        self.entities: list[bytes] = []
        self.prefabs: list[tuple[bytes, bytes]] = []  # the id of the instance and its [resource]
        self.subscenes: list[tuple[bytes, bytes]] = []
        self.parents: dict[bytes, bytes] = {}
        self.resources: dict[bytes, tuple[str, str]] = {}  # the path and the GUID
        self.includes: list[str] = []
        for header in filter(None, map(section, lines(text))):
            self._add(header)

    def _add(self, header: Section) -> None:
        id, source = header.value("id"), header.value("source") or b""
        if header.kind == "include" and header.value("path"):
            self.includes.append(as_text(header.value("path")))
        if id is None:
            return
        if header.kind == "resource":
            self.resources[id] = (as_text(header.value("path") or b""), as_text(header.value("guid") or b""))
        elif header.kind == "entity":
            self.entities.append(id)
        elif header.kind == "prefab":
            self.prefabs.append((id, source))
        elif header.kind == "subscene":
            self.subscenes.append((id, source))
        if header.kind in ("entity", "prefab") and header.value("parent") is not None:
            self.parents[id] = header.value("parent")

    def address(self, name: bytes, whole: Callable[[bytes], bytes] = lambda parent: parent) -> bytes:
        """The ids from the root of a prefab file down to `name`, the id of an object or the path of a part; b"" for the
        root. `whole` gives the path that a short name of a parent stands for."""
        address, passed = [], set()
        while name not in passed:
            passed.add(name)
            id, _, part = whole(name).partition(b".")
            if part:
                address.append(part)
            if id not in self.parents:
                break
            address.append(id)
            name = self.parents[id]
        return b".".join(reversed(address))


class ProjectFiles:
    """Reads each file once, as its text is at the first question."""

    def __init__(self, project: Project):
        self._project = project
        self._documents: dict[str, Document] = {}
        self._paths_by_file_name: defaultdict[str, list[str]] = defaultdict(list)
        for path in project.all_texts:
            self._paths_by_file_name[posixpath.basename(path).lower()].append(path)
        self._path_by_guid = _paths_of_guids(project)

    def document(self, path: str) -> Document:
        if path not in self._documents:
            self._documents[path] = Document(self._project.all_texts[path])
        return self._documents[path]

    def whole_link(self, path: str, value: bytes) -> bytes:
        """The value of a field in the file `path`. A link to a [resource] becomes its path and GUID, for any file to read."""
        return b'[path="%s" guid="%s"]' % tuple(text.encode() for text in self.resource(path, value[1:])) \
            if value.startswith(b"#") else value

    def linked(self, owner: str, link: bytes) -> list[str]:
        """The files that a link in the file `owner` can mean: `[path="..." guid="..."]`, with one of the two or both, or a
        GUID alone."""
        said = dict(_LINK.findall(as_text(link))) or {"guid": as_text(link).strip('"')}
        return self.assets(owner, said.get("path", ""), said.get("guid", ""))

    def sources(self, path: str, id: bytes) -> list[str]:
        """The files that the resource `id` of the file `path` can mean."""
        return self.assets(path, *self.resource(path, id))

    def assets(self, owner: str, name: str, guid: str) -> list[str]:
        """The files that an asset with the path `name` and the GUID can mean in the file `owner`."""
        by_guid = self._path_by_guid.get(guid.lower())
        return by_guid and self._find(owner, by_guid) or self._find(owner, name)

    def resource(self, path: str, id: bytes) -> tuple[str, str]:
        """The path and the GUID of the resource `id` of the file `path`, which can stand in a file that it includes."""
        waiting, passed = [path], set()
        while waiting:
            file = waiting.pop()
            passed.add(file)
            document = self.document(file)
            if id in document.resources:
                return document.resources[id]
            waiting += [found for name in document.includes for found in self._find(file, name)[:1] if found not in passed]
        return f'the resource "{as_text(id)}"', ""

    def _find(self, owner: str, name: str) -> list[str]:
        """The files that `name`, a path in the file `owner`, can mean: the one beside it, then each whose path ends so."""
        name = name.replace("\\", "/").rpartition(":")[2].lstrip("/")
        candidates = self._paths_by_file_name.get(posixpath.basename(name).lower(), [])
        beside = posixpath.normpath(posixpath.join(posixpath.dirname(owner), name)).lower()
        end = "/" + posixpath.normpath(name).lower()
        return sorted((path for path in candidates if path.lower() == beside or ("/" + path.lower()).endswith(end)),
                      key=lambda path: path.lower() != beside)


def as_text(value: bytes) -> str:
    return value.decode("utf-8", "replace")


def join(first: bytes, second: bytes) -> bytes:
    return first + b"." + second if first and second else first or second


def _paths_of_guids(project: Project) -> dict[str, str]:
    paths = {}
    for database in (path for path in project.all_texts if posixpath.basename(path) == ASSET_DATABASE_NAME):
        for line in project.all_texts[database].splitlines():
            if line[:1] != b"{":
                continue
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if "guid" in row and "path" in row:
                paths[str(row["guid"]).lower()] = str(row["path"])
    return paths
