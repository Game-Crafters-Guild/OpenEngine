"""The packages of a project whose files are outside the project folder, found as the engine finds them (PackageResolver.cpp)."""

from __future__ import annotations

import json
import os
import re
import sys
import tempfile
from pathlib import Path


def package_folders(root: Path) -> list[Path]:
    """The folder of each package that the project uses and this machine has. An embedded one is in the project folder."""
    specs = _objects(root / "Packages/manifest.json", "dependencies")
    pins = _objects(root / "Packages/packages-lock.json", "packages")
    folders = []
    for name, spec in specs.items():
        if not isinstance(spec, str):
            continue
        folder = None
        pin = pins.get(name)
        if spec.startswith("file:"):
            folder = root / "Packages" / spec[len("file:"):]
        elif isinstance(pin, dict) and pin.get("spec") == spec:
            alias = re.sub("[/._]", "-", name.removeprefix("@"))
            folder = _cache_root() / f"{alias}@{pin.get('version')}-{str(pin.get('commit'))[:12]}"
        if folder and folder.is_dir() and not folder.resolve().is_relative_to(root):
            folders.append(folder.resolve())
    return folders


def _objects(path: Path, key: str) -> dict:
    try:
        value = json.loads(path.read_bytes()).get(key)
    except (OSError, ValueError, AttributeError):
        return {}  # the engine says what is wrong with this file
    return value if isinstance(value, dict) else {}


def _cache_root() -> Path:
    """GlobalPackageCacheRoot (PackageGitSource.cpp)."""
    if folder := os.environ.get("GE_PACKAGE_CACHE_DIR"):
        return Path(folder)
    if sys.platform == "win32":
        base = os.environ.get("LOCALAPPDATA")
    else:
        home = os.environ.get("HOME")
        base = os.environ.get("XDG_CACHE_HOME") or home and f"{home}/.cache"
    return Path(base or tempfile.gettempdir()) / "GameEngine/PackageCache"
