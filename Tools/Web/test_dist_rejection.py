#!/usr/bin/env python3
"""Assert the web Player refuses malformed export dists.

WebDistLoader and the content archive's reader parse bytes fetched over HTTP, so their
rejection paths are the part worth testing: a happy-path export exercises none
of them, and a hole here writes attacker-chosen files into the Player's MEMFS
or boots it on content that is not what the manifest describes.

Each case builds a dist whose player template is symlinked (the wasm is ~575 MB
and nothing here executes past the manifest), serves it, and requires the
Player to name the fault and refuse to boot.

    python3 Tools/Web/test_dist_rejection.py --template build/wasm-debug/bin \\
        --build-tree build/macos-arm64-ninja

Needs the same headless Chrome browser_gate.py drives.
"""

from __future__ import annotations

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import content_archive  # noqa: E402

kRepoRoot = Path(__file__).resolve().parents[2]
kTemplateFiles = ("WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm")
# The archive's header (ContentArchiveFormat.h): 76 bytes; the index offset and size at 20, the index hash at 36.
kHeaderBytes = 76
kIndexOffsetAt = 20
kIndexHashAt = 36


def WriteDist(root: Path, template: Path, packImage: bytes, manifestPack: dict) -> None:
    for name in kTemplateFiles:
        (root / name).symlink_to((template / name).resolve())
    (root / "content.gepak").write_bytes(packImage)
    (root / "player-manifest.json").write_text(json.dumps({
        "schemaVersion": 1,
        "project": "RejectionCase",
        "entryScene": "x",
        "packs": [{"role": "content", "file": "content.gepak", **manifestPack}],
        "managedAssemblies": [],
    }, indent=2))


def ValidPackImage(archiveTool: Path) -> bytes:
    """A pack of one game.config, written by the archive's one writer."""
    with tempfile.TemporaryDirectory(prefix="ge_dist_rejection_pack_") as scratch:
        (Path(scratch) / "files").mkdir()
        (Path(scratch) / "files" / "game.config").write_bytes(b'{"gameName":"Case"}')
        content_archive.Pack(archiveTool, Path(scratch) / "files", ["game.config"], Path(scratch) / "pack.gepak")
        return (Path(scratch) / "pack.gepak").read_bytes()


def EscapingPackImage(archiveTool: Path) -> bytes:
    """A pack whose file path walks out of the unpack root.

    The writer refuses such a path, so the test writes "ab/escaped.txt" and edits its index to
    "../escaped.txt" with the index hash made true again: only the path check can refuse it.
    """
    with tempfile.TemporaryDirectory(prefix="ge_dist_rejection_pack_") as scratch:
        (Path(scratch) / "files" / "ab").mkdir(parents=True)
        (Path(scratch) / "files" / "ab" / "escaped.txt").write_bytes(b"owned")
        content_archive.Pack(archiveTool, Path(scratch) / "files", ["ab/escaped.txt"], Path(scratch) / "pack.gepak")
        image = bytearray((Path(scratch) / "pack.gepak").read_bytes())
    indexOffset, indexBytes = struct.unpack_from("<QQ", image, kIndexOffsetAt)
    at = image.rindex(b"ab/escaped.txt", indexOffset)
    image[at:at + 2] = b".."
    struct.pack_into("<Q", image, kIndexHashAt,
                     content_archive.Fnv1a64(bytes(image[indexOffset:indexOffset + indexBytes])))
    return bytes(image)


def NotAPackImage() -> bytes:
    """Header-sized bytes carrying the wrong magic."""
    return b"NOTGEPAK" + bytes(kHeaderBytes - 8)


def Fields(image: bytes, entries: int) -> dict:
    return {"bytes": len(image), "entries": entries, "fnv1a64": f"0x{content_archive.Fnv1a64(image):016x}"}


def Cases(archiveTool: Path) -> list[tuple[str, bytes, dict, str]]:
    """(name, pack image, manifest pack fields, expected substring)."""
    escaping = EscapingPackImage(archiveTool)
    valid = ValidPackImage(archiveTool)
    validFields = Fields(valid, 1)
    return [
        ("path escapes the unpack root", escaping, Fields(escaping, 1), "is corrupt (a file path is not legal)"),
        ("content hash does not match the manifest", valid,
         {**validFields, "fnv1a64": "0xdeadbeefdeadbeef"},
         "does not match the manifest"),
        ("byte count does not match the manifest", valid,
         {**validFields, "bytes": len(valid) + 1},
         "arrived"),
        ("entry count does not match the manifest", valid,
         {**validFields, "entries": 7},
         "manifest declares"),
        # Long enough to reach the magic check: a shorter blob is refused one
        # step earlier, by the header-length bound.
        ("pack is not a .gepak", NotAPackImage(), Fields(NotAPackImage(), 1), "is not a .gepak file"),
        ("pack is shorter than a header", b"tiny", Fields(b"tiny", 1), "is shorter than its header"),
    ]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--template", type=Path, required=True,
                        help="directory holding the built WebPlayer.{html,js,wasm}")
    parser.add_argument("--build-tree", type=Path, required=True,
                        help="a desktop build whose ContentArchiveTool writes the packs")
    parser.add_argument("--port", type=int, default=8131)
    parser.add_argument("--seconds", type=float, default=20.0)
    args = parser.parse_args()

    gate = kRepoRoot / "Tools" / "Web" / "browser_gate.py"
    failures = []
    cases = Cases(content_archive.FindTool(args.build_tree, "ContentArchiveTool"))
    for index, (name, image, fields, expected) in enumerate(cases):
        with tempfile.TemporaryDirectory(prefix="ge_dist_rejection_") as tempDir:
            root = Path(tempDir) / "dist"
            root.mkdir()
            WriteDist(root, args.template, image, fields)
            result = subprocess.run(
                [sys.executable, str(gate), "--root", str(root), "--page", "WebPlayer.html",
                 "--seconds", str(args.seconds), "--port", str(args.port + index)],
                capture_output=True, text=True)
            transcript = result.stdout + result.stderr
            if expected in transcript and "no loadable export dist" in transcript:
                print(f"  ok   refused: {name}")
            else:
                failures.append(name)
                print(f"  FAIL not refused as expected: {name}", file=sys.stderr)
                print(f"       wanted '{expected}' in the console transcript", file=sys.stderr)

    print(f"dist rejection: {len(cases) - len(failures)}/{len(cases)} cases refused")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
