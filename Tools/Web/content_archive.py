"""The content archive (.gepak) for the web scripts, through the engine's ContentArchiveTool.

The archive's one writer and its whole reader are C++ (Engine/Modules/FileSystem, ContentArchive.h and
ContentArchiveWriter.h); the web Player and the web library unpack an archive through the same reader.
Tools/Scripts/publish_game.py reads the index alone, to check a release without an engine build.
These functions run the tool a desktop build writes to bin/<config>/Tools; a refusal raises
ContentArchiveError with the tool's message, which names the file and the fix.
"""

from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

kToolConfigs = ("DebugFast", "Release", "RelWithDebInfo", "Debug")
kFnv1a64OffsetBasis = 0xCBF29CE484222325
kFnv1a64Prime = 0x100000001B3
kUint64Mask = (1 << 64) - 1


class ContentArchiveError(Exception):
    """A content archive the tool refused to write or read, or a build tool that is missing."""


def FindTool(buildTree: Path, name: str) -> Path:
    """The program `name` (ContentArchiveTool, MaterialVariantCook) of the desktop build `buildTree`, from the
    folder bin/<config>/Tools of the first configuration that holds it."""
    for config in kToolConfigs:
        tool = ToolIn(Path(buildTree) / "bin" / config / "Tools", name)
        if tool:
            return tool
    raise ContentArchiveError(f"{buildTree} has no {name}: build that target in it "
                              "(configure with -DBUILD_TOOLS=ON, or build the Editor).")


def FindToolBeside(executable: Path) -> Path:
    """The ContentArchiveTool in the folder of another tool of the same build (MaterialVariantCook)."""
    tool = ToolIn(Path(executable).parent, "ContentArchiveTool")
    if tool:
        return tool
    raise ContentArchiveError(f"{Path(executable).parent} has no ContentArchiveTool: build that target in the "
                              "build tree that holds the material cook (the Editor builds both).")


def ToolIn(folder: Path, name: str) -> Path | None:
    for fileName in (f"{name}.exe", name):
        if (folder / fileName).is_file():
            return folder / fileName
    return None


def Run(tool: Path, *arguments: str | Path) -> str:
    # The tool prints UTF-8; without `encoding` the text would decode in the locale's code page (the ANSI code page on
    # Windows).
    result = subprocess.run([str(tool), *map(str, arguments)], capture_output=True, encoding="utf-8")
    if result.returncode != 0:
        raise ContentArchiveError(result.stderr.strip() or f"{tool} failed with exit code {result.returncode}")
    return result.stdout


def Pack(tool: Path, root: Path, paths: list[str], archive: Path) -> None:
    """Write the files at `paths` (relative to `root`, '/' separators) into `archive`."""
    Path(archive).parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="content_archive_") as scratch:
        listFile = Path(scratch) / "paths.txt"
        listFile.write_text("".join(f"{path}\n" for path in paths), encoding="utf-8", newline="\n")
        Run(tool, "pack", root, archive, listFile)


def Paths(tool: Path, archive: Path) -> list[str]:
    """The paths of every file in `archive`, sorted by their lower-case form."""
    return Run(tool, "list", archive).splitlines()


def Check(tool: Path, archive: Path) -> None:
    """Open `archive` and read every file in it."""
    Run(tool, "check", archive)


def Unpack(tool: Path, archive: Path, folder: Path) -> None:
    """Write every file of `archive` under `folder`."""
    Run(tool, "unpack", archive, folder)


def Fnv1a64(data: bytes) -> int:
    """FNV-1a 64 of a whole file, as Engine/Modules/Types/Include/Types/Fnv1a.h computes it: the hash a
    manifest carries of a pack against a truncated or stale download, not against an adversary."""
    hashValue = kFnv1a64OffsetBasis
    for byte in data:
        hashValue = ((hashValue ^ byte) * kFnv1a64Prime) & kUint64Mask
    return hashValue
