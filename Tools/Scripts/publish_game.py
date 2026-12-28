#!/usr/bin/env python3
"""Portable game release staging, SteamPipe publishing, and SSH Deck deployment.

Python 3.10+, standard library only. Build recipes are argument arrays, never
shell fragments. Steam credentials stay in SteamCMD's own authenticated session.
"""
from __future__ import annotations

import argparse
import hashlib
import inspect
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid


class ReleaseError(ValueError):
    pass


def read_json(path):
    with open(path, encoding="utf-8-sig") as stream:
        return json.load(stream)


def write_json(path, data):
    Path(path).write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def relative(value):
    if not isinstance(value, str) or not value or "\\" in value or ":" in value:
        raise ReleaseError(f"Expected a portable relative path: {value!r}")
    path = PurePosixPath(value)
    if path.is_absolute() or any(p in ("..", ".") for p in value.split("/")):
        raise ReleaseError(f"Path must stay inside its package: {value!r}")
    return Path(*path.parts)


def under(root, value):
    path = root / relative(value)
    if not path.resolve().is_relative_to(root.resolve()):
        raise ReleaseError(f"Path escapes its package: {value}")
    return path


def export_file(root, folder, value):
    """The file that the relative path `value` in an export's record names, joined to `folder` as the engine joins it.
    The path may leave `folder` (a macOS export records a module in Contents/Frameworks from Contents/Resources), but
    not the export `root`, through '..' or a symbolic link."""
    if not isinstance(value, str) or not value or "\\" in value or ":" in value or value.startswith("/"):
        raise ReleaseError(f"Expected a portable relative path: {value!r}")
    path = folder.joinpath(*value.split("/"))
    if not path.resolve().is_relative_to(root.resolve()):
        raise ReleaseError(f"Path leaves the export: {value}; export the game again")
    return path


def identifier(value, label):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,79}", str(value)):
        raise ReleaseError(f"{label} must use letters, digits, dots, underscores or hyphens")
    return str(value)


# The packed content file at the root of an export's content, in the layout of
# Engine/Modules/FileSystem/Source/ContentArchive/ContentArchiveFormat.h. This tool reads only the index.
CONTENT_ARCHIVE = "Content.gepak"
ARCHIVE_MAGIC = b"GEPAK\0\0\0"
ARCHIVE_VERSION = 3
# Magic, version, file count, part count, index offset, index bytes, index hash, the two identities.
ARCHIVE_HEADER = struct.Struct("<8s3I3Q32s")
# Offset, stored bytes, decoded bytes, storage.
ARCHIVE_PART = struct.Struct("<3QB")
# Flags, bytes, part count: the fields after a file record's path.
ARCHIVE_FILE_FIELDS = struct.Struct("<IQI")
ARCHIVE_MIN_FILE_RECORD_BYTES = 20
ARCHIVE_STORED_AS_IS = 0
ARCHIVE_STORED_AS_ZSTD_FRAME = 1
# The fix for a file that another engine wrote: the tool and the export must come from one engine.
ARCHIVE_OTHER_ENGINE = "prepare the release with the publish_game.py of the engine that exported the game"
# The most bytes a compressed part decodes to or is stored in.
ARCHIVE_PART_BYTES = 1 << 20
ARCHIVE_MAX_INDEX_BYTES = 1 << 26
ARCHIVE_MAX_FILE_BYTES = 1 << 36
ARCHIVE_MAX_FILE_PARTS = 1 << 16
# The engine's lookups in the packed file fold ASCII letters only, on every platform.
ASCII_LOWER = str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz")
ASCII_LOWER_BYTES = bytes.maketrans(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ", b"abcdefghijklmnopqrstuvwxyz")


def fnv1a64(data):
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def archive_refusal(archive, reason, fix="export the game again"):
    return ReleaseError(f"The packed content {archive} {reason}; {fix}")


def archive_path_is_legal(path):
    return bool(path) and "\\" not in path and not path.startswith("/") and ":" not in path.split("/")[0] and not any(
        part in ("", ".", "..") for part in path.split("/"))


def read_archive_index(archive):
    """The index bytes, file count and part count of the packed content file `archive`, after the header checks
    of ContentArchive::Open."""
    try:
        with open(archive, "rb") as stream:
            size = os.fstat(stream.fileno()).st_size
            header = stream.read(ARCHIVE_HEADER.size)
            if len(header) < ARCHIVE_HEADER.size:
                raise archive_refusal(archive, "is shorter than its header")
            magic, version, file_count, part_count, index_offset, index_bytes, index_hash, identities = (
                ARCHIVE_HEADER.unpack(header))
            if magic != ARCHIVE_MAGIC:
                raise archive_refusal(archive, "is not a .gepak file")
            if version != ARCHIVE_VERSION:
                raise archive_refusal(archive, f"has format version {version}, but this tool reads version "
                                               f"{ARCHIVE_VERSION}", ARCHIVE_OTHER_ENGINE)
            if any(identities):
                raise archive_refusal(archive, "sets an archive or base identity, which this tool does not read",
                                      ARCHIVE_OTHER_ENGINE)
            if index_bytes > ARCHIVE_MAX_INDEX_BYTES:
                raise archive_refusal(archive, f"is corrupt (its index of {index_bytes} bytes is more than the "
                                               f"{ARCHIVE_MAX_INDEX_BYTES} bytes an index may hold)")
            if index_offset < ARCHIVE_HEADER.size or index_offset > size or index_bytes != size - index_offset:
                raise archive_refusal(archive, "is truncated or has extra bytes after its index")
            stream.seek(index_offset)
            index = stream.read(index_bytes)
    except OSError as error:
        raise archive_refusal(archive, f"cannot be read ({error.strerror or error})") from error
    if len(index) != index_bytes:
        raise archive_refusal(archive, "cannot be read")
    if fnv1a64(index) != index_hash:
        raise archive_refusal(archive, "is corrupt (its index does not match its hash)")
    if part_count * ARCHIVE_PART.size + file_count * ARCHIVE_MIN_FILE_RECORD_BYTES > index_bytes:
        raise archive_refusal(archive, "is corrupt (its counts do not fit its index)")
    return index, file_count, part_count, index_offset


def archive_paths(archive):
    """The paths of every file in the packed content file `archive`, in their ASCII lower-case form. The index is
    checked as ContentArchive::Open checks it, except for paths: archive_path_is_legal is looser than the engine's
    rule. A file that the engine refuses for another reason raises ReleaseError with the reason."""
    index, file_count, part_count, stored_end = read_archive_index(archive)
    part_bytes = []
    for number in range(part_count):
        offset, stored, decoded, storage = ARCHIVE_PART.unpack_from(index, number * ARCHIVE_PART.size)
        if offset < ARCHIVE_HEADER.size or offset > stored_end or stored > stored_end - offset:
            raise archive_refusal(archive, "is corrupt (a part lies outside the stored bytes)")
        if storage not in (ARCHIVE_STORED_AS_IS, ARCHIVE_STORED_AS_ZSTD_FRAME):
            raise archive_refusal(archive, f"stores a part in a way this tool cannot read (storage {storage})",
                                  ARCHIVE_OTHER_ENGINE)
        if storage == ARCHIVE_STORED_AS_IS and decoded != stored:
            raise archive_refusal(archive, f"is corrupt (a part stored as is has a decoded size of {decoded} bytes, "
                                           f"not its stored {stored})")
        # The tool decodes no frame; it checks a compressed part's sizes as ContentArchive::Open does.
        if storage == ARCHIVE_STORED_AS_ZSTD_FRAME and (not 0 < decoded <= ARCHIVE_PART_BYTES or
                                                        stored > ARCHIVE_PART_BYTES):
            why = (f"is stored in {stored}" if 0 < decoded <= ARCHIVE_PART_BYTES else f"decodes to {decoded}")
            limit = f" bytes, more than the part size of {ARCHIVE_PART_BYTES}" if decoded else " bytes"
            raise archive_refusal(archive, f"is corrupt (a compressed part {why}{limit})")
        part_bytes.append(decoded)
    position = part_count * ARCHIVE_PART.size
    keys = []
    for _ in range(file_count):
        try:
            (path_bytes,) = struct.unpack_from("<I", index, position)
            raw_path = index[position + 4:position + 4 + path_bytes]
            if len(raw_path) != path_bytes:
                raise struct.error("path")
            flags, file_bytes, count = ARCHIVE_FILE_FIELDS.unpack_from(index, position + 4 + path_bytes)
            position += 4 + path_bytes + ARCHIVE_FILE_FIELDS.size
            if count > len(index) // 4:
                raise struct.error("part count")
            numbers = struct.unpack_from(f"<{count}I", index, position)
            position += 4 * count
        except struct.error:
            raise archive_refusal(archive, "is corrupt (its index ends inside a file record)") from None
        # The engine takes a path that is not UTF-8, and orders the paths by their bytes.
        path = raw_path.decode("utf-8", "surrogateescape")
        if not archive_path_is_legal(path):
            raise archive_refusal(archive, "is corrupt (a file path is not legal)")
        if flags:
            raise archive_refusal(archive, f"sets file flags this tool does not read, on the file '{path}'",
                                  ARCHIVE_OTHER_ENGINE)
        if count > ARCHIVE_MAX_FILE_PARTS:
            raise archive_refusal(archive, f"is corrupt (the file '{path}' names {count} parts, more than the "
                                           f"{ARCHIVE_MAX_FILE_PARTS} a file may name)")
        if any(number >= part_count for number in numbers):
            raise archive_refusal(archive, f"is corrupt (the file '{path}' names a part it does not have)")
        decoded = sum(part_bytes[number] for number in numbers)
        if decoded > ARCHIVE_MAX_FILE_BYTES:
            raise archive_refusal(archive, f"is corrupt (the file '{path}' holds more than the "
                                           f"{ARCHIVE_MAX_FILE_BYTES} bytes a file may hold)")
        if decoded != file_bytes:
            raise archive_refusal(archive, f"is corrupt (the parts of the file '{path}' hold {decoded} bytes, but "
                                           f"its record says {file_bytes})")
        key = raw_path.translate(ASCII_LOWER_BYTES)
        if keys and keys[-1] >= key:
            raise archive_refusal(archive, f"is corrupt (the path '{path}' is not in order)")
        keys.append(key)
    if position != len(index):
        raise archive_refusal(archive, "is corrupt (its index is longer than its records)")
    return frozenset(key.decode("utf-8", "surrogateescape") for key in keys)


class ExportContent:
    """The files of an export's content folder: those in its packed content file, then those on the disk."""

    def __init__(self, folder):
        self.folder = folder
        archive = folder / CONTENT_ARCHIVE
        self.packed = archive_paths(archive) if archive.is_file() else frozenset()

    def has_file(self, path):
        """Whether the export holds the file `path`, relative to the content folder with '/' separators."""
        file = under(self.folder, path)
        return path.translate(ASCII_LOWER) in self.packed or file.is_file()

    def has_file_under(self, folder, extension):
        """Whether the export holds a file that ends in `extension` anywhere under `folder`."""
        prefix, suffix = folder.translate(ASCII_LOWER) + "/", extension.translate(ASCII_LOWER)
        if any(key.startswith(prefix) and key.endswith(suffix) for key in self.packed):
            return True
        return any(path.is_file() for path in (self.folder / folder).rglob("*" + extension))

    # The export's own records (game.config, the asset manifests, the package index and the native module records)
    # are read from the disk. When the export packs them, these two methods are the place that changes.
    def has_record(self, path):
        return under(self.folder, path).is_file()

    def record(self, path):
        return under(self.folder, path).read_bytes()


def steam_id(value, label):
    if isinstance(value, bool) or not re.fullmatch(r"[1-9][0-9]*", str(value)):
        raise ReleaseError(f"Set a positive {label} in the publishing configuration")
    return str(value)


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def tree_manifest(root):
    entries, folded = {}, {}
    for path in sorted(root.rglob("*")):
        name = path.relative_to(root).as_posix()
        # Windows and commonly macOS use case-insensitive filesystems.
        if name.casefold() in folded:
            raise ReleaseError(f"Case-colliding package paths: {name} and {folded[name.casefold()]}")
        folded[name.casefold()] = name
        if path.is_symlink():
            target = os.readlink(path)
            if os.path.isabs(target) or not path.resolve(strict=True).is_relative_to(root.resolve()):
                raise ReleaseError(f"Non-relocatable symlink: {name}")
            entries[name] = {"symlink": target}
        elif path.is_file():
            entries[name] = {"sha256": digest(path), "size": path.stat().st_size}
        elif not path.is_dir():
            raise ReleaseError(f"Unsupported package entry: {name}")
    return entries


def binary_target(path):
    with path.open("rb") as stream:
        data = stream.read(4096)
        if data[:4] == b"\x7fELF" and len(data) >= 20:
            endian = "<" if data[5] == 1 else ">"
            machine = struct.unpack_from(endian + "H", data, 18)[0]
            return "linux", {62: "x64", 183: "arm64"}.get(machine, "unknown")
        if data[:2] == b"MZ" and len(data) >= 64:
            stream.seek(struct.unpack_from("<I", data, 60)[0])
            pe = stream.read(6)
            if pe[:4] == b"PE\0\0":
                return "windows", {0x8664: "x64", 0xAA64: "arm64"}.get(
                    struct.unpack_from("<H", pe, 4)[0], "unknown")
        if data[:4] in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf") and len(data) >= 8:
            endian = "<" if data[0] == 0xcf else ">"
            cpu = struct.unpack_from(endian + "I", data, 4)[0]
            return "macos", {0x1000007: "x64", 0x100000c: "arm64"}.get(cpu, "unknown")
        if data[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
            return "macos", "universal"
    raise ReleaseError(f"Not a supported native Player executable: {path}")


def validate_payload(root, target):
    if not root.is_dir():
        raise ReleaseError(f"Build output does not exist: {root}")
    executable = under(root, target["executable"])
    actual = binary_target(executable)
    expected = (target["platform"], target["architecture"])
    if actual != expected:
        raise ReleaseError(f"Wrong Player binary in {root}: expected {expected}, found {actual}")
    config_path = under(root, target["gameConfig"])
    content = config_path.parent
    files = ExportContent(content)
    config = json.loads(files.record(config_path.name).decode("utf-8-sig"))
    for field in ("startupScene", "renderPipeline"):
        value = config.get(field)
        if not value or not files.has_file(f"Assets/{value}"):
            raise ReleaseError(f"Missing {field} asset in {config_path}: {value!r}")
    assembly = config.get("scriptAssemblyPath")
    if assembly:
        # Resolved against the content folder and constrained to the depot root.
        assembly_path = (content / assembly).resolve()
        if not assembly_path.is_relative_to(root.resolve()) or not assembly_path.is_file():
            raise ReleaseError(f"Missing or non-relocatable gameplay assembly: {assembly}")
    aot_name = {"windows": "GameEngine.Scripts.native.dll", "macos": "GameEngine.Scripts.native.dylib",
                "linux": "GameEngine.Scripts.native.so"}[target["platform"]]
    # NativeAOT gameplay is code, so it sits beside the executable; on macOS that is
    # Contents/MacOS, while game.config and Assets/ are in Contents/Resources.
    if files.has_file_under("Assets", ".cs") and not assembly and not (executable.parent / aot_name).is_file():
        raise ReleaseError("C# sources are present but no compiled gameplay was staged; rebuild through the native target pipeline")
    if not files.has_record("Assets/.assetmanifest"):
        raise ReleaseError(f"Missing .assetmanifest in {content}; export through the current build pipeline")
    if not files.has_file_under("Assets", ".shaderpkg"):
        raise ReleaseError(f"No compiled shader packages in {content / 'Assets'}")
    if files.has_record("Packages/packages.index"):
        packages = json.loads(files.record("Packages/packages.index").decode("utf-8-sig")).get("packages")
        if not isinstance(packages, list):
            raise ReleaseError("packages.index must contain a packages array")
        aliases = set()
        for package in packages:
            alias = identifier(package["alias"], "Package alias")
            if alias in aliases:
                raise ReleaseError(f"Duplicate package alias: {alias}")
            aliases.add(alias)
            package_root = content / "Packages" / alias
            if not files.has_record(f"Packages/{alias}/Assets/.assetmanifest"):
                raise ReleaseError(f"Incomplete staged package: {alias}")
            for module in package.get("nativeModules", []):
                identifier(module, "Native module")
                record = f"Packages/{alias}/NativeScripts/last_build.txt"
                if not files.has_record(record):
                    raise ReleaseError(f"Missing native package module record: {alias}/{module}")
                lines = files.record(record).decode("utf-8").splitlines()
                if len(lines) < 2 or not lines[1]:
                    raise ReleaseError(f"The native package module record names no module: {alias}/{module}")
                module_file = export_file(root, package_root, lines[1])
                if not module_file.is_file():
                    raise ReleaseError(f"Missing native package module: {alias}/{module} ({lines[1]}); export the game again")
                if binary_target(module_file) != expected:
                    raise ReleaseError(f"Wrong native package module architecture: {alias}/{module}")
    for item in target.get("requiredFiles", []):
        if not under(root, item).is_file():
            raise ReleaseError(f"Missing required build output: {item}")
    if target["platform"] == "linux":
        for library in root.rglob("*"):
            if library.is_file() and (library.name.endswith(".so") or ".so." in library.name):
                if binary_target(library) != expected:
                    raise ReleaseError(f"Wrong Linux runtime library architecture: {library}")
    if target.get("deviceProfile") == "steamdeck" and expected != ("linux", "x64"):
        raise ReleaseError("The native Steam Deck profile requires Linux x64")
    if os.name != "nt" and not executable.stat().st_mode & 0o111:
        raise ReleaseError(f"Player is not executable: {executable}")
    # Traverse before copying: reject dangling/outside symlinks and case collisions.
    tree_manifest(root)
    return config


def load_config(path):
    path = path.resolve()
    config = read_json(path)
    if config.get("schemaVersion") != 1 or not isinstance(config.get("targets"), dict):
        raise ReleaseError("Expected publishing schemaVersion 1 and a targets object")
    for name, target in config["targets"].items():
        identifier(name, "Target name")
        if target.get("platform") not in ("windows", "macos", "linux"):
            raise ReleaseError(f"Unsupported platform for {name}")
        if target.get("architecture") not in ("x64", "arm64", "universal"):
            raise ReleaseError(f"Unsupported architecture for {name}")
        for field in ("executable", "gameConfig"):
            relative(target[field])
    return path.parent, config


def selected_targets(config, selection):
    names = selection or list(config["targets"])
    if not names or len(set(names)) != len(names):
        raise ReleaseError("Select at least one target, without duplicates")
    if any(name not in config["targets"] for name in names):
        raise ReleaseError("Unknown target; use a name from the publishing configuration")
    return {name: config["targets"][name] for name in names}


def source_path(base, target):
    return (base / Path(target["source"]).expanduser()).resolve()


def host_platform():
    return "windows" if os.name == "nt" else "macos" if sys.platform == "darwin" else "linux"


def editor_call(method, params=None, port=None):
    repo = Path(__file__).resolve().parents[2]
    command = ["node", str(repo / "mcp/ge.mjs"), "--json"]
    if port:
        command += ["--port", str(port)]
    command += ["raw", method, json.dumps(params or {})]
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise ReleaseError(f"Editor request {method} failed: {result.stdout or result.stderr}")
    response = json.loads(result.stdout)
    data = response.get("data", {})
    if not response.get("ok") or data.get("error"):
        raise ReleaseError(f"Editor request {method}: {data.get('error', response)}")
    return data


def build_in_editor(base, target, port=None, timeout=3600):
    settings = editor_call("get_build_settings", port=port)
    if Path(settings["workspaceRoot"]).resolve() != base.resolve():
        raise ReleaseError("The connected editor has a different project open. Open this project or select --editor-port.")
    before = editor_call("get_build_status", port=port)
    if before["running"]:
        raise ReleaseError("The editor already has a build running")
    started = editor_call("trigger_build", {"platformName": target["editorPlatform"]}, port)
    generation = started.get("generation")
    if generation is None:
        raise ReleaseError("Rebuild the editor to enable game build completion receipts")
    deadline = time.monotonic() + timeout
    last_message = None
    while time.monotonic() < deadline:
        status = editor_call("get_build_status", port=port)
        if status["generation"] != generation:
            raise ReleaseError("Another build replaced this request; refusing to publish unrelated output")
        if status.get("message") != last_message:
            last_message = status.get("message")
            print(last_message or "Building…", flush=True)
        if not status["running"]:
            if not status["succeeded"] or status["cancelled"]:
                raise ReleaseError("Game build failed: " + "; ".join(status.get("errorLines") or [last_message or "see editor log"]))
            if Path(status["outputDirectory"]).resolve() != source_path(base, target):
                raise ReleaseError(f"Editor exported to {status['outputDirectory']}, which differs from this target's source. "
                                   "Update publishing.json to point to the completed export.")
            return
        time.sleep(2)
    raise ReleaseError("Timed out waiting for the game export; the editor may still be building. No release was prepared.")


def run_build(base, targets, port=None, timeout=3600):
    for name, target in targets.items():
        commands = target.get("buildCommands", {}).get(host_platform())
        if not commands and target.get("editorPlatform"):
            build_in_editor(base, target, port, timeout)
            validate_payload(source_path(base, target), target)
            continue
        if not commands:
            raise ReleaseError(f"No {host_platform()} build recipe for {name}. Export in the editor and use prepare, "
                               "or set buildCommands for this host to a command that waits for the completed game export.")
        for command in commands:
            if not isinstance(command, list) or not command or not all(isinstance(arg, str) for arg in command):
                raise ReleaseError("Each build command must be an argument array, not a shell string")
            print(f"Building {name}: {command[0]}", flush=True)
            subprocess.run(command, cwd=base, check=True)
        validate_payload(source_path(base, target), target)


def vdf_string(value):
    value = str(value)
    if any(ord(c) < 32 for c in value):
        raise ReleaseError("SteamPipe values cannot contain control characters")
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"') + '"'


def steam_scripts(release, metadata, *, preview, branch=""):
    app_id = steam_id(metadata["steam"].get("appId"), "Steam App ID")
    if branch.lower() in ("default", "public"):
        raise ReleaseError("Promote public releases in Steamworks; automatic SetLive is for beta branches")
    if branch:
        identifier(branch, "Beta branch")
    scripts = release / "steampipe"
    scripts.mkdir(exist_ok=True)
    depots, seen = [], set()
    for name, target in metadata["targets"].items():
        depot = steam_id(target.get("depotId"), f"depot ID for {name}")
        if depot in seen:
            raise ReleaseError("Selected targets need distinct depot IDs; use the Linux depot for Deck too")
        seen.add(depot)
        text = ('"DepotBuild"\n{\n'
                f'  "DepotID" "{depot}"\n'
                f'  "ContentRoot" {vdf_string((release / "content" / name).as_posix())}\n'
                '  "FileMapping"\n  {\n    "LocalPath" "*"\n    "DepotPath" "."\n    "recursive" "1"\n  }\n}\n')
        (scripts / f"depot_{depot}.vdf").write_text(text, encoding="utf-8")
        depots.append(f'    "{depot}" "depot_{depot}.vdf"')
    output = release.parent / ".steampipe-cache" / app_id
    output.mkdir(parents=True, exist_ok=True)
    app = ('"AppBuild"\n{\n'
           f'  "AppID" "{app_id}"\n  "Desc" {vdf_string(metadata["release"])}\n'
           f'  "BuildOutput" {vdf_string(output.as_posix())}\n'
           f'  "Preview" "{1 if preview else 0}"\n')
    if branch and not preview:
        app += f'  "SetLive" {vdf_string(branch)}\n'
    app += '  "Depots"\n  {\n' + "\n".join(depots) + '\n  }\n}\n'
    path = scripts / ("preview.vdf" if preview else "upload.vdf")
    path.write_text(app, encoding="utf-8")
    return path


def prepare(base, config, targets, output, version):
    identifier(version, "Release name")
    output = output.resolve()
    final = output / version
    if final.exists():
        raise ReleaseError(f"Release already exists: {final}; choose a new release name")
    for target in targets.values():
        source = source_path(base, target)
        if output.is_relative_to(source) or source.is_relative_to(output):
            raise ReleaseError("Release storage and build output must not overlap")
        validate_payload(source, target)
    output.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=".preparing-", dir=output))
    try:
        metadata = {"schemaVersion": 1, "release": version, "steam": config.get("steam", {}), "targets": {}}
        for name, target in targets.items():
            dest = staging / "content" / name
            shutil.copytree(source_path(base, target), dest, symlinks=True)
            # Never modify .app bundles after signing. Symbols and local Steam
            # overrides must be removed before signing/exporting a Mac app.
            for path in list(dest.rglob("*")):
                if path.name == "steam_appid.txt":
                    raise ReleaseError(f"Remove development steam_appid.txt before export: {path}")
                if path.is_file() and path.suffix.lower() in (".pdb", ".debug") and target["platform"] != "macos":
                    symbols = staging / "symbols" / name / path.relative_to(dest)
                    symbols.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(path, symbols)
            validate_payload(dest, target)
            entry = {k: target[k] for k in ("platform", "architecture", "executable", "gameConfig")}
            for key in ("depotId", "deviceProfile", "requiredFiles"):
                if key in target:
                    entry[key] = target[key]
            entry["files"] = tree_manifest(dest)
            metadata["targets"][name] = entry
        write_json(staging / "release.json", metadata)
        staging.rename(final)
    finally:
        if staging.exists():
            shutil.rmtree(staging)
    print(f"Prepared {final}")
    return final


def verify_release(release):
    metadata = read_json(release / "release.json")
    if metadata.get("schemaVersion") != 1 or not metadata.get("targets"):
        raise ReleaseError("Invalid release manifest")
    for name, target in metadata["targets"].items():
        identifier(name, "Target")
        root = release / "content" / name
        validate_payload(root, target)
        if tree_manifest(root) != target["files"]:
            raise ReleaseError(f"Release content changed after preparation: {name}. Prepare a new release.")
    return metadata


def steam_run(release, steamcmd, username, *, upload=False, branch=""):
    metadata = verify_release(release)
    script = steam_scripts(release, metadata, preview=not upload, branch=branch)
    if not steamcmd:
        if upload:
            raise ReleaseError("Upload requires --steamcmd (or STEAMCMD); upload.vdf has been prepared")
        print(f"Generated {script}; pass --steamcmd to run SteamCMD")
        return
    if not username:
        raise ReleaseError("Pass --username or set STEAM_BUILD_USER; SteamCMD handles login and Steam Guard")
    subprocess.run([steamcmd, "+login", username, "+run_app_build", str(script), "+quit"], check=True)


def ssh_command(host, key=None):
    if not re.fullmatch(r"(?:[A-Za-z0-9_.-]+@)?[A-Za-z0-9][A-Za-z0-9_.-]*", host):
        raise ReleaseError("SSH host must be a hostname or IPv4 address, optionally prefixed with user@")
    args = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if key:
        args += ["-i", str(Path(key).expanduser())]
    return args + [host]


REMOTE_INSTALL = r'''
import fcntl, hashlib, json, os, pathlib, sys, tarfile, uuid, shutil
root = pathlib.Path.home() / sys.argv[1]
version = sys.argv[2]
root.mkdir(parents=True, exist_ok=True)
lock = (root / '.deploy.lock').open('a')
fcntl.flock(lock, fcntl.LOCK_EX)
if not hasattr(tarfile, 'data_filter'):
    raise SystemExit('Deck deployment requires Python with tarfile.data_filter (Python 3.12+)')
releases = root / 'releases'
releases.mkdir(exist_ok=True)
final = releases / version
if final.exists():
    raise SystemExit('Release already installed; choose a new release name')
staging = releases / ('.incoming-' + uuid.uuid4().hex)
staging.mkdir()
try:
    with tarfile.open(fileobj=sys.stdin.buffer, mode='r|gz') as archive:
        for member in archive:
            path = pathlib.PurePosixPath(member.name)
            if path.is_absolute() or '..' in path.parts or not (member.isfile() or member.isdir() or member.issym()):
                raise ValueError('Unsafe archive entry: ' + member.name)
            dest = staging / member.name
            if not dest.resolve().is_relative_to(staging.resolve()):
                raise ValueError('Archive path escapes release')
            if member.issym():
                if pathlib.PurePosixPath(member.linkname).is_absolute() or not (dest.parent / member.linkname).resolve().is_relative_to(staging.resolve()):
                    raise ValueError('Unsafe archive symlink')
            archive.extract(member, staging, filter='data')
    manifest = json.loads((staging / '.deploy-manifest.json').read_text())
    for name, entry in manifest.items():
        path = staging / name
        if 'symlink' in entry:
            if not path.is_symlink() or os.readlink(path) != entry['symlink']:
                raise ValueError('Symlink mismatch: ' + name)
        else:
            checksum = hashlib.sha256()
            with path.open('rb') as stream:
                for block in iter(lambda: stream.read(1048576), b''):
                    checksum.update(block)
            if checksum.hexdigest() != entry['sha256']:
                raise ValueError('Checksum mismatch: ' + name)
    (staging / '.deploy-manifest.json').unlink()
    staging.rename(final)
    current = root / 'current'
    if current.exists() and not current.is_symlink():
        raise ValueError('current must be a release symlink')
    if current.is_symlink():
        previous = root / ('.previous-' + uuid.uuid4().hex)
        previous.symlink_to(os.readlink(current))
        os.replace(previous, root / 'previous')
    pending = root / ('.current-' + uuid.uuid4().hex)
    pending.symlink_to('releases/' + version)
    os.replace(pending, current)
    print('Installed and verified: ' + str(final))
    print('Steam shortcut should launch: ' + str(current / sys.argv[3]))
finally:
    if staging.exists():
        shutil.rmtree(staging)
'''


def deploy(release, target_name, host, remote_dir, key=None):
    relative(remote_dir)  # relative to the SSH user's home; never an arbitrary delete destination
    metadata = verify_release(release)
    target = metadata["targets"].get(target_name)
    if not target or (target["platform"], target["architecture"]) != ("linux", "x64"):
        raise ReleaseError("Select a Linux x64 target for Deck deployment")
    root = release / "content" / target_name
    version = identifier(metadata["release"] + "-" + target_name, "Deployment name")
    launcher = "launch.sh" if (root / "launch.sh").is_file() else target["executable"]
    with tempfile.TemporaryDirectory(prefix="ge-deploy-") as temp:
        temp = Path(temp)
        write_json(temp / ".deploy-manifest.json", target["files"])
        def permissions(member):
            # NTFS cannot carry Unix executable bits; explicitly restore the
            # Player and shell launchers when deploying from Windows.
            if member.name == target["executable"] or member.name == launcher or member.name.endswith(".sh"):
                member.mode |= 0o111
            return member
        with tarfile.open(temp / "payload.tar.gz", "w:gz", dereference=False) as archive:
            for child in sorted(root.iterdir()):
                archive.add(child, arcname=child.name, filter=permissions)
            archive.add(temp / ".deploy-manifest.json", arcname=".deploy-manifest.json")
        command = shlex.join(["python3", "-c", REMOTE_INSTALL, remote_dir, version, launcher])
        with (temp / "payload.tar.gz").open("rb") as stream:
            subprocess.run(ssh_command(host, key) + [command], stdin=stream, check=True)


REMOTE_ROLLBACK = r'''
import fcntl, os, pathlib, sys, uuid
root = pathlib.Path.home() / sys.argv[1]
lock = (root / '.deploy.lock').open('a')
fcntl.flock(lock, fcntl.LOCK_EX)
current, previous = root / 'current', root / 'previous'
if not current.is_symlink() or not previous.is_symlink() or not previous.resolve().is_dir():
    raise SystemExit('No previous deployed release is available')
old, restored = os.readlink(current), os.readlink(previous)
for name, value in (('current', restored), ('previous', old)):
    temp = root / ('.switch-' + uuid.uuid4().hex)
    temp.symlink_to(value)
    os.replace(temp, root / name)
print('Restored: ' + str(current.resolve()))
'''


def startup_failure(log, stopped_after=None):
    """The reason why a Player with the log text `log` did not show its startup scene, or None. `stopped_after` is the
    limit in seconds when the check stopped the Player. Each failed load counts, also one that the game repeats.
    The Deck runs a copy of this function (REMOTE_SMOKE), so it uses no other name of this module."""
    def reports(owner):
        return [line[line.index(owner):] for line in log.splitlines() if owner in line]
    loads, player = reports("SceneLoad: "), reports("Player: ")
    for report in loads + player:
        if report.startswith(("SceneLoad: cannot load ", "Player: cannot start")):
            return report
    limit = f" (the check stopped the Player after {stopped_after} s; --seconds takes up to 60)" if stopped_after else ""
    if not any(report.startswith("Player: Initialized successfully") for report in player):
        return "the Player did not report that it started" + limit
    if any("' revealed " in load for load in loads):
        return None
    if loads:
        return "no scene was shown; the last report was: " + loads[-1] + limit
    return next((report for report in player if report.startswith("Player: this run has no startup scene")),
                "no scene was shown; no scene load started")


REMOTE_SMOKE = inspect.getsource(startup_failure) + r'''
import os, pathlib, signal, subprocess, sys, tempfile, time
root = (pathlib.Path.home() / sys.argv[1] / 'current').resolve(strict=True)
launcher = root / sys.argv[2]
if not launcher.is_file() or not launcher.resolve().is_relative_to(root):
    raise SystemExit('Missing launcher in the current release')
seconds = int(sys.argv[3])
logdir = pathlib.Path.home() / '.local/state/GameEngine/publishing'
logdir.mkdir(parents=True, exist_ok=True)
log = logdir / ('smoke-' + str(time.time_ns()) + '.log')
env = dict(os.environ, GE_PACKAGED_PLAYER='1')
env['LD_LIBRARY_PATH'] = str(root) + (':' + env['LD_LIBRARY_PATH'] if env.get('LD_LIBRARY_PATH') else '')
dependencies = subprocess.run(['ldd', str(root / 'Player')], env=env, capture_output=True, text=True)
if dependencies.returncode or 'not found' in dependencies.stdout or 'not found' in dependencies.stderr:
    raise SystemExit('Runtime dependencies failed:\n' + dependencies.stdout + dependencies.stderr)
stopped_after = None
with log.open('w') as output:
    process = subprocess.Popen([str(launcher)], cwd=root, env=env, stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        process.wait(timeout=seconds)
    except subprocess.TimeoutExpired:
        pass
    finally:
        if process.poll() is None:
            stopped_after = seconds
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
text = log.read_text(errors='replace')
print('Log: ' + str(log))
print(text[-16000:])
failure = startup_failure(text, stopped_after)
if failure:
    raise SystemExit('Smoke failed: ' + failure)
if process.returncode not in (0, -signal.SIGTERM):
    raise SystemExit('Player exited unexpectedly: ' + str(process.returncode))
print('Startup smoke passed; controller, suspend/resume and frame pacing still require device testing')
'''


def remote_action(action, host, remote_dir, key=None, launcher="launch.sh", seconds=30):
    relative(remote_dir)
    relative(launcher)
    script = REMOTE_ROLLBACK if action == "rollback" else REMOTE_SMOKE
    command = shlex.join(["python3", "-c", script, remote_dir, launcher, str(seconds)])
    subprocess.run(ssh_command(host, key) + [command], check=True)


def init_config(path):
    if path.exists():
        raise ReleaseError(f"Configuration already exists: {path}")
    targets = {}
    for name, platform, arch, source, exe, config in (
        ("windows", "windows", "x64", "Build/Windows", "Player.exe", "game.config"),
        ("macos", "macos", "arm64", "Build/Mac", "My Game.app/Contents/MacOS/Player", "My Game.app/Contents/Resources/game.config"),
        ("linux", "linux", "x64", "Build/Linux", "Player", "game.config"),
    ):
        targets[name] = {"platform": platform, "architecture": arch, "source": source,
                         "executable": exe, "gameConfig": config, "depotId": None,
                         "editorPlatform": {"windows": "Windows", "macos": "Mac", "linux": "Linux"}[platform],
                         "requiredFiles": [{"windows": "Engine.dll", "linux": "libEngine.so",
                                            "macos": "My Game.app/Contents/Frameworks/libEngine.dylib"}[platform]],
                         "buildCommands": {}}
    path.parent.mkdir(parents=True, exist_ok=True)
    write_json(path, {"schemaVersion": 1, "steam": {"appId": None}, "targets": targets})
    print(f"Created {path}. Set output paths; add your Steam IDs when ready.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    init = sub.add_parser("init", help="Create a per-project publishing configuration")
    init.add_argument("path", type=Path, nargs="?", default=Path("publishing.json"))
    for name in ("check", "build", "prepare"):
        p = sub.add_parser(name)
        p.add_argument("--config", type=Path, default=Path("publishing.json"))
        p.add_argument("--target", action="append", help="Repeat for multiple targets; defaults to all configured targets")
        if name == "prepare":
            p.add_argument("--output", type=Path, default=Path("Releases"))
            p.add_argument("--release", required=True)
        if name == "build":
            p.add_argument("--editor-port", type=int)
            p.add_argument("--timeout", type=int, default=3600)
    for name in ("verify", "preview", "upload", "deploy"):
        p = sub.add_parser(name)
        p.add_argument("release", type=Path)
        if name in ("preview", "upload"):
            p.add_argument("--steamcmd", default=os.environ.get("STEAMCMD"))
            p.add_argument("--username", default=os.environ.get("STEAM_BUILD_USER"))
        if name == "upload":
            p.add_argument("--branch", default="", help="Optional beta branch; empty uploads without making live")
        if name == "deploy":
            p.add_argument("--target", default="linux")
            p.add_argument("--host", required=True)
            p.add_argument("--key")
            p.add_argument("--remote-dir", default="devkit-game/GameEngine", help="Release storage relative to the SSH user's home")
    for name in ("rollback", "smoke"):
        p = sub.add_parser(name)
        p.add_argument("--host", required=True)
        p.add_argument("--key")
        p.add_argument("--remote-dir", default="devkit-game/GameEngine")
        if name == "smoke":
            p.add_argument("--launcher", default="launch.sh")
            p.add_argument("--seconds", type=int, choices=range(5, 61), default=30, metavar="5..60")
    args = parser.parse_args(argv)
    try:
        if args.action == "init":
            init_config(args.path)
        elif args.action in ("check", "build", "prepare"):
            base, config = load_config(args.config)
            targets = selected_targets(config, args.target)
            if args.action == "build":
                run_build(base, targets, args.editor_port, args.timeout)
            elif args.action == "prepare":
                prepare(base, config, targets, args.output, args.release)
            else:
                for target in targets.values():
                    validate_payload(source_path(base, target), target)
                print("Build outputs validated")
        elif args.action == "verify":
            verify_release(args.release.resolve())
            print("Release checksums and package contents verified")
        elif args.action in ("preview", "upload"):
            steam_run(args.release.resolve(), args.steamcmd, args.username,
                      upload=args.action == "upload", branch=getattr(args, "branch", ""))
        elif args.action == "deploy":
            deploy(args.release.resolve(), args.target, args.host, args.remote_dir, args.key)
        else:
            remote_action(args.action, args.host, args.remote_dir, args.key,
                          getattr(args, "launcher", "launch.sh"), getattr(args, "seconds", 30))
        return 0
    except (ReleaseError, OSError, KeyError, json.JSONDecodeError, subprocess.CalledProcessError) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
