"""The conversion of scene blueprints to prefabs.

- Each `Name.blueprint` gets the name `Name.prefab`.
- In each scene and prefab, `[blueprint version=1]` and `[blueprint id=... source=...]` become `[prefab ...]`. The
  `.blueprint` of each `path=` on a section header (quoted or not) and of each `[path=... guid=...]` value becomes
  `.prefab`. A component name on a line of its own in an instance section becomes `+Component`.
- In `AssetDatabase.assetdb`, each entry of a `.blueprint` file gets the `.prefab` path and the type `Prefab`, so each
  prefab keeps its GUID.

Other text with `.blueprint` (comments, text values, the code and the documents of the project) is listed and stays.
"""

from __future__ import annotations

import re
from pathlib import Path

from project_conversion.project import ASSET_DATABASE_NAME, BLUEPRINT_EXTENSION, Project
from project_conversion.scene_text import UTF8_BOM, section_kind

PROJECT_CODE_EXTENSIONS = {".py", ".cs", ".cpp", ".h", ".hpp", ".json", ".md", ".mdx", ".txt", ".cmake", ".sh", ".ps1"}

# `path="x.blueprint"` or `path=x.blueprint`, on a header or inside a `[path=... guid=...]` value.
PATH_ATTRIBUTE = re.compile(rb'(?i)(\bpath\s*=\s*)("?)([^"\]\s]*?)\.blueprint(\2)')
ANY_OLD_EXTENSION = re.compile(rb"(?i)\.blueprint\b")
OLD_SECTION = re.compile(rb"(?i)\[\s*blueprint\b")
ASSET_DATABASE_PATH = re.compile(rb'("path"\s*:\s*")([^"]*?)\.blueprint(")', re.IGNORECASE)
ASSET_DATABASE_TYPE = re.compile(rb'("type"\s*:\s*")[^"]*(")')


def convert(project: Project) -> None:
    for path in list(project.texts):
        is_asset_database = Path(path).name == ASSET_DATABASE_NAME
        project.texts[path] = (_asset_database if is_asset_database else _scene_text)(project.texts[path])
    mentions = _mentions(project)
    for path in project.scene_texts():
        if Path(path).suffix.lower() == BLUEPRINT_EXTENSION:
            project.rename(path, Path(path).with_suffix(".prefab").as_posix())
    if mentions:
        project.notes.append("These still mention .blueprint and are not edited (comments, text values, the project's "
                             "own code):\n  " + "\n  ".join(mentions))


def _mentions(project: Project) -> list[str]:
    mentions = []
    for path, text in project.texts.items():
        mentions += [f"{path}:{number}" for number, line in enumerate(text.splitlines(), start=1)
                     if ANY_OLD_EXTENSION.search(line) or OLD_SECTION.search(line)]
    for path in project.other_files:
        if Path(path).suffix.lower() not in PROJECT_CODE_EXTENSIONS:
            continue
        try:
            if ANY_OLD_EXTENSION.search((project.root / path).read_bytes()):
                mentions.append(path)
        except OSError:
            continue
    return sorted(mentions)


def _with_section_type(line: bytes, new_type: bytes) -> bytes:
    """`line` with its section type token replaced and every other byte kept."""
    lead = len(line) - len(line.lstrip())
    rest = line[lead:]
    end = 1
    while end < len(rest) and not rest[end:end + 1].isspace() and rest[end:end + 1] != b"]":
        end += 1
    return line[:lead] + b"[" + new_type + rest[end:]


def _with_prefab_paths(line: bytes) -> bytes:
    return PATH_ATTRIBUTE.sub(rb"\1\2\3.prefab\4", line)


def _scene_text(data: bytes) -> bytes:
    """The prefab form of one scene, prefab or blueprint file."""
    if data.startswith(UTF8_BOM):
        return UTF8_BOM + _scene_text(data[len(UTF8_BOM):])
    out: list[bytes] = []
    first_section = True
    in_instance = False
    for line in data.splitlines(keepends=True):
        stripped = line.strip()
        kind = section_kind(stripped)
        if kind is not None:
            in_instance = kind in ("blueprint", "prefab") and not first_section
            if kind == "blueprint":
                line = _with_section_type(line, b"prefab")
            out.append(_with_prefab_paths(line))
            first_section = False
            continue
        if in_instance and stripped and stripped[:1] not in (b";", b"+", b"-") and b"=" not in stripped \
                and b"." not in stripped:
            lead = len(line) - len(line.lstrip())
            line = line[:lead] + b"+" + line[lead:]
        elif b"=" in stripped and ANY_OLD_EXTENSION.search(stripped):
            line = _with_prefab_paths(line)
        out.append(line)
    return b"".join(out)


def _asset_database(data: bytes) -> bytes:
    out: list[bytes] = []
    for line in data.splitlines(keepends=True):
        if ASSET_DATABASE_PATH.search(line):
            line = ASSET_DATABASE_PATH.sub(lambda m: m.group(1) + m.group(2) + b".prefab" + m.group(3), line)
            line = ASSET_DATABASE_TYPE.sub(lambda m: m.group(1) + b"Prefab" + m.group(2), line, count=1)
        out.append(line)
    return b"".join(out)
