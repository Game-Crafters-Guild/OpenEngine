"""The files of a project that a conversion changes, held in memory until every conversion has run."""

from __future__ import annotations

import os
import shutil
import subprocess
from collections import ChainMap
from collections.abc import Collection, Iterator
from pathlib import Path

ASSET_DATABASE_NAME = "AssetDatabase.assetdb"
BLUEPRINT_EXTENSION = ".blueprint"
OCEAN_PRESET_EXTENSION = ".oceanpreset"
SCENE_TEXT_EXTENSIONS = {".scene", ".prefab", BLUEPRINT_EXTENSION}
TEXT_EXTENSIONS = {*SCENE_TEXT_EXTENSIONS, OCEAN_PRESET_EXTENSION}
SKIPPED_FOLDERS = {".git", "node_modules", ".Cache"}
SKIPPED_FOLDERS_OF_A_PROJECT = {"build", "Cache", "Intermediate", "Saved"}  # directly in it; an asset folder can have the name
NEW_FILE = ".converted"  # stands beside a file until all new files are written
OLD_FILE = ".before-conversion"  # the text to go back to, until all files are replaced


class _CannotWrite(Exception):
    pass


class Project:
    """Each file by its path under `root`, with `/`. A conversion changes `texts`, moves an entry to its new path in
    `renames`, and adds to `problems` what a person has to repair first. `write` writes all files or none. The files of
    `packages`, by their whole path, are read only."""

    def __init__(self, root: Path, packages: list[Path] | None = None):
        self.root = root
        self.texts: dict[str, bytes] = {}
        self.package_texts: dict[str, bytes] = {}
        self.all_texts = ChainMap(self.texts, self.package_texts)
        self.renames: dict[str, str] = {}  # the new path of a file, and the path that it has on the disk
        self.other_files: list[str] = []
        self.problems: list[str] = []
        self.notes: list[str] = []
        for path in _files(root):
            relative = path.relative_to(root).as_posix()
            if path.name.endswith(OLD_FILE):
                self.problems.append(f"{relative} is the old text of a file from a run that did not end. Give it back its "
                                     "name without the last part, or delete it")
            elif _is_text(path):
                self._read_into(self.texts, relative, path)
            else:
                self.other_files.append(relative)
        for package in packages or []:
            for path in filter(_is_text, _files(package)):
                self._read_into(self.package_texts, path.as_posix(), path)
        self._read = dict(self.texts)

    def _read_into(self, texts: dict[str, bytes], name: str, path: Path) -> None:
        try:
            texts[name] = path.read_bytes()
        except OSError as error:
            self.problems.append(f"{name} cannot be read: {error.strerror}")

    def scene_texts(self) -> list[str]:
        """The paths of the scenes and the prefabs."""
        return [path for path in self.texts if Path(path).suffix.lower() in SCENE_TEXT_EXTENSIONS]

    def rename(self, path: str, new_path: str) -> None:
        if new_path in self.texts or (self.root / new_path).exists():
            self.problems.append(f"{new_path} already exists, so {path} cannot get this name")
            return
        self.texts[new_path] = self.texts.pop(path)
        self.renames[new_path] = path

    def changed_files(self) -> dict[str, bytes]:
        """The new text of each file that a conversion changed, by the path that the file has on the disk."""
        texts = {self.renames.get(path, path): text for path, text in self.texts.items()}
        return {path: text for path, text in sorted(texts.items()) if text != self._read[path]}

    def write(self) -> list[str]:
        """Writes each new file and a copy of each old one beside it, then puts each new file in its place. When a step
        fails or a person stops the script, all files get back what they had. Gives what went wrong, or nothing."""
        changed = self.changed_files()
        new_paths = {path: new_path for new_path, path in self.renames.items()}
        paths = sorted({*changed, *new_paths})
        path, replaced = "", []
        try:
            for path in paths:
                self._prepare(path, changed.get(path, self._read[path]))
            for path in paths:
                if (self.root / path).read_bytes() != self._read[path]:
                    raise _CannotWrite("another program changed it while this script ran. Close the editor on the project")
            for path in paths:
                replaced.append(path)
                os.replace(self._beside(path, NEW_FILE), self.root / new_paths.get(path, path))
                if path in new_paths:
                    os.remove(self.root / path)
        except (Exception, KeyboardInterrupt) as error:
            left = {path: self._put_back(path, new_paths.get(path)) for path in reversed(replaced)}
            left = {path: problem for path, problem in left.items() if problem}
            self._remove_beside(paths, left)
            reason = "The script was stopped" if isinstance(error, KeyboardInterrupt) else \
                f"{path} cannot be written: {getattr(error, 'strerror', None) or error}"
            return [reason, *left.values()]
        self._remove_beside(paths)
        return []

    def _beside(self, path: str, extension: str) -> Path:
        return self.root / (path + extension)

    def _prepare(self, path: str, text: bytes) -> None:
        if not os.access(self.root / path, os.W_OK):
            raise _CannotWrite("it is read-only")
        for extension, content in ((OLD_FILE, self._read[path]), (NEW_FILE, text)):
            with open(self._beside(path, extension), "wb") as file:
                file.write(content)
                file.flush()
                os.fsync(file.fileno())
            shutil.copymode(self.root / path, file.name)

    def _put_back(self, path: str, new_path: str | None) -> str:
        """Gives what is left for a person to do, or nothing."""
        try:
            os.replace(self._beside(path, OLD_FILE), self.root / path)
        except OSError:
            return f"{path} did not get its old text back. It is in {path}{OLD_FILE}"
        try:
            if new_path:
                (self.root / new_path).unlink(missing_ok=True)
        except OSError as error:
            return f"{new_path} is new and cannot be deleted: {error.strerror}. Delete it: {path} has its old text"
        return ""

    def _remove_beside(self, paths: list[str], left: Collection[str] = ()) -> None:
        for path in paths:
            for extension in (NEW_FILE, OLD_FILE) if path not in left else (NEW_FILE,):
                try:
                    self._beside(path, extension).unlink(missing_ok=True)
                except OSError as error:
                    self.notes.append(f"{path}{extension} is no longer needed and cannot be deleted: {error.strerror}")


def _is_text(path: Path) -> bool:
    return path.suffix.lower() in TEXT_EXTENSIONS or path.name == ASSET_DATABASE_NAME


def _files(root: Path) -> Iterator[Path]:
    for folder, subfolders, names in os.walk(root):
        skipped = SKIPPED_FOLDERS | SKIPPED_FOLDERS_OF_A_PROJECT if Path(folder) == root else SKIPPED_FOLDERS
        subfolders[:] = sorted(name for name in subfolders if name not in skipped)
        for name in sorted(names):
            yield Path(folder) / name


def uncommitted_changes(root: Path) -> list[str] | None:
    """The uncommitted paths of the work tree holding `root`, or None when no git work tree does."""
    try:
        inside = subprocess.run(["git", "-C", str(root), "rev-parse", "--is-inside-work-tree"],
                                capture_output=True, text=True)
    except OSError:
        return None
    if inside.returncode != 0 or inside.stdout.strip() != "true":
        return None
    # Without the option, git can write the index of the user's repository.
    status = subprocess.run(["git", "--no-optional-locks", "-C", str(root), "status", "--porcelain", "--", "."],
                            capture_output=True, text=True, check=True)
    return [line for line in status.stdout.splitlines() if line.strip()]
