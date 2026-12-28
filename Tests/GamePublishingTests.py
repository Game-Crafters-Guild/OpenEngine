#!/usr/bin/env python3
"""Device-free release contract tests; run identically on Windows, macOS and Linux."""
import copy
import io
import json
import os
import re
import shutil
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Tools/Scripts"))
import publish_game as pub
import build_deck
import deck_template


def binary(platform="linux", arch="x64"):
    data = bytearray(128)
    if platform == "linux":
        data[:6] = b"\x7fELF\x02\x01"
        struct.pack_into("<H", data, 18, 62 if arch == "x64" else 183)
    elif platform == "windows":
        data[:2] = b"MZ"
        struct.pack_into("<I", data, 60, 80)
        data[80:84] = b"PE\0\0"
        struct.pack_into("<H", data, 84, 0x8664 if arch == "x64" else 0xAA64)
    else:
        data[:4] = b"\xcf\xfa\xed\xfe"
        struct.pack_into("<I", data, 4, 0x1000007 if arch == "x64" else 0x100000c)
    return data


# The files that main's export moves into Content.gepak.
kPackedFiles = ("Assets/Scenes/Start.scene", "Assets/RenderPipelines/Game.rendergraph", "Assets/Shaders/main.shaderpkg")


def fnv1a64(data):
    value = 0xCBF29CE484222325
    for byte in data:
        value = ((value ^ byte) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return value


def content_archive(files, storage=0, decoded=None):
    """A Content.gepak that holds `files` ({path: bytes}), one part a file, in the layout of
    Engine/Modules/FileSystem/Source/ContentArchive/ContentArchiveFormat.h (version 3). Each part has the storage
    `storage` and decodes to `decoded` bytes, or to its stored bytes; the tool decodes nothing, so a compressed
    part's stored bytes need not be a zstd frame."""
    stored, parts, records = bytearray(), bytearray(), bytearray()
    for number, (path, data) in enumerate(sorted(files.items(), key=lambda item: item[0].lower())):
        size = len(data) if decoded is None else decoded
        parts += struct.pack("<3QB", 76 + len(stored), len(data), size, storage)
        name = path.encode("utf-8")
        records += struct.pack("<I", len(name)) + name + struct.pack("<IQII", 0, size, 1, number)
        stored += data
    index = bytes(parts + records)
    header = struct.pack("<8s3I3Q", b"GEPAK\0\0\0", pub.ARCHIVE_VERSION, len(files), len(files), 76 + len(stored), len(index),
                         fnv1a64(index)) + bytes(32)
    return header + bytes(stored) + index


def pack(content, *names):
    """Move the files `names` (relative to `content`) into `content`/Content.gepak, as the export does."""
    files = {name: (content / name).read_bytes() for name in names}
    for name in names:
        (content / name).unlink()
    (content / "Content.gepak").write_bytes(content_archive(files))


class PackedFormatTests(unittest.TestCase):
    def test_the_tool_reads_the_format_that_the_engine_writes(self):
        """The release tool keeps its own copy of the packed file's format: each number equals the engine's header."""
        header = (Path(__file__).resolve().parents[1] /
                  "Engine/Modules/FileSystem/Source/ContentArchive/ContentArchiveFormat.h").read_text(encoding="utf-8")
        engine = {}
        for name, text in re.findall(r"inline constexpr std::\w+ (k\w+) = ([^;]+);", header):
            expression = re.sub(r"std::\w+\{(\d+)\}", r"\1", text)
            self.assertRegex(expression, r"^[\d\s()<\-u]+$", name)
            engine[name] = eval(re.sub(r"(\d)u", r"\1", expression))
        tool = {"kVersion": pub.ARCHIVE_VERSION, "kHeaderBytes": pub.ARCHIVE_HEADER.size,
                "kPartRecordBytes": pub.ARCHIVE_PART.size, "kMinFileRecordBytes": pub.ARCHIVE_MIN_FILE_RECORD_BYTES,
                "kStoredAsIs": pub.ARCHIVE_STORED_AS_IS, "kStoredAsZstdFrame": pub.ARCHIVE_STORED_AS_ZSTD_FRAME,
                "kMaxFileBytes": pub.ARCHIVE_MAX_FILE_BYTES, "kMaxFileParts": pub.ARCHIVE_MAX_FILE_PARTS,
                "kPartBytes": pub.ARCHIVE_PART_BYTES, "kMaxIndexBytes": pub.ARCHIVE_MAX_INDEX_BYTES}
        for name in ("kVersion", "kHeaderBytes", "kPartRecordBytes", "kMinFileRecordBytes", "kStoredAsIs",
                     "kMaxFileBytes", "kMaxFileParts", "kMaxIndexBytes"):
            self.assertIn(name, engine)
        for name, value in engine.items():
            if name in tool:
                self.assertEqual(tool[name], value, name)
            self.assertFalse(name.startswith("kStoredAs") and name not in tool, f"{name}: a storage the tool refuses")


class PublishingTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="game publish ' test ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.source = self.root / "Build" / "Linux"
        self.source.mkdir(parents=True)
        (self.source / "Player").write_bytes(binary())
        (self.source / "Player").chmod(0o755)
        for name in ("Scenes/Start.scene", "RenderPipelines/Game.rendergraph", "Shaders/main.shaderpkg"):
            path = self.source / "Assets" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("fixture", encoding="utf-8")
        (self.source / "Assets/.assetmanifest").write_text("{}\n", encoding="utf-8")
        pub.write_json(self.source / "game.config", {"startupScene": "Scenes/Start.scene",
                       "renderPipeline": "RenderPipelines/Game.rendergraph", "scriptAssemblyPath": ""})
        self.target = {"platform": "linux", "architecture": "x64", "source": "Build/Linux",
                       "executable": "Player", "gameConfig": "game.config", "depotId": 123002}
        self.config = {"schemaVersion": 1, "steam": {"appId": 123000}, "targets": {"linux": self.target}}

    def prepare(self, version="test-1"):
        return pub.prepare(self.root, self.config, self.config["targets"], self.root / "Releases", version)

    def test_release_roundtrip_and_tamper_detection(self):
        release = self.prepare()
        pub.verify_release(release)
        (release / "content/linux/Assets/Scenes/Start.scene").write_text("different")
        with self.assertRaisesRegex(pub.ReleaseError, "changed after preparation"):
            pub.verify_release(release)

    def test_release_is_never_overwritten(self):
        release = self.prepare()
        manifest = (release / "release.json").read_bytes()
        with self.assertRaisesRegex(pub.ReleaseError, "already exists"):
            self.prepare()
        self.assertEqual(manifest, (release / "release.json").read_bytes())

    def test_failed_prepare_keeps_existing_release(self):
        release = self.prepare()
        (self.source / "game.config").unlink()
        with self.assertRaises(OSError):
            self.prepare("test-2")
        self.assertFalse((self.root / "Releases/test-2").exists())
        pub.verify_release(release)

    def test_missing_scene_shader_manifest_and_assembly(self):
        for name in ("Assets/Scenes/Start.scene", "Assets/Shaders/main.shaderpkg", "Assets/.assetmanifest"):
            with self.subTest(name=name):
                path = self.source / name
                data = path.read_bytes()
                path.unlink()
                with self.assertRaises(pub.ReleaseError):
                    pub.validate_payload(self.source, self.target)
                path.write_bytes(data)
        config = pub.read_json(self.source / "game.config")
        config["scriptAssemblyPath"] = "Managed/GameEngine.Scripts.dll"
        pub.write_json(self.source / "game.config", config)
        with self.assertRaisesRegex(pub.ReleaseError, "gameplay assembly"):
            pub.validate_payload(self.source, self.target)

    def test_gameplay_sources_cannot_silently_lose_scripts(self):
        (self.source / "Assets/Game.cs").write_text("class Game {}")
        with self.assertRaisesRegex(pub.ReleaseError, "no compiled gameplay"):
            pub.validate_payload(self.source, self.target)

    def test_binary_targets(self):
        path = self.source / "Player"
        for platform in ("windows", "linux", "macos"):
            for arch in ("x64", "arm64"):
                path.write_bytes(binary(platform, arch))
                self.assertEqual(pub.binary_target(path), (platform, arch))
        with self.assertRaisesRegex(pub.ReleaseError, "Wrong Player"):
            pub.validate_payload(self.source, self.target)

    def test_foreign_runtime_library_is_rejected(self):
        (self.source / "libplugin.so").write_bytes(binary("linux", "arm64"))
        with self.assertRaisesRegex(pub.ReleaseError, "runtime library architecture"):
            pub.validate_payload(self.source, self.target)

    def mac_bundle(self, app="Game.app"):
        # The exported layout: code in Contents/MacOS, everything else in Contents/Resources.
        root = self.root / "Mac"
        content = root / app / "Contents/Resources"
        shutil.copytree(self.source, content)
        (content / "Player").unlink()
        executable = root / app / "Contents/MacOS/Player"
        executable.parent.mkdir(parents=True)
        executable.write_bytes(binary("macos", "arm64"))
        executable.chmod(0o755)
        target = {**self.target, "platform": "macos", "architecture": "arm64",
                  "executable": f"{app}/Contents/MacOS/Player", "gameConfig": f"{app}/Contents/Resources/game.config"}
        return root, content, target

    def test_mac_managed_assemblies_in_bundle_resources(self):
        root, content, target = self.mac_bundle()
        assembly = content / "Managed/GameEngine.Scripts.dll"
        assembly.parent.mkdir(parents=True)
        assembly.write_bytes(b"managed fixture")
        config = pub.read_json(content / "game.config")
        config["scriptAssemblyPath"] = "Managed/GameEngine.Scripts.dll"
        pub.write_json(content / "game.config", config)
        pub.validate_payload(root, target)

    def test_init_mac_target_matches_the_exported_bundle(self):
        config_path = self.root / "Init" / "publishing.json"
        pub.init_config(config_path)
        mac = pub.read_json(config_path)["targets"]["macos"]
        root, _, _ = self.mac_bundle("My Game.app")
        pub.validate_payload(root, {**self.target, **{key: mac[key] for key in
                                                      ("platform", "architecture", "executable", "gameConfig")}})

    def test_mac_native_aot_gameplay_beside_the_executable(self):
        root, content, target = self.mac_bundle()
        (content / "Assets/Game.cs").write_text("class Game {}")
        with self.assertRaisesRegex(pub.ReleaseError, "no compiled gameplay"):
            pub.validate_payload(root, target)
        (root / "Game.app/Contents/MacOS/GameEngine.Scripts.native.dylib").write_bytes(binary("macos", "arm64"))
        pub.validate_payload(root, target)

    def test_path_escape(self):
        for name in ("../escape", "/absolute", "C:/Windows", "a\\b", "./Player"):
            with self.subTest(name=name), self.assertRaises(pub.ReleaseError):
                pub.relative(name)
        target = {**self.target, "executable": "../Player"}
        with self.assertRaises(pub.ReleaseError):
            pub.validate_payload(self.source, target)

    def test_outside_symlink_is_rejected(self):
        if os.name == "nt":
            self.skipTest("Windows symlink creation requires developer mode")
        (self.source / "outside").symlink_to(self.root)
        with self.assertRaises(pub.ReleaseError):
            self.prepare()

    def test_nested_source_and_release_rejected(self):
        with self.assertRaisesRegex(pub.ReleaseError, "overlap"):
            pub.prepare(self.root, self.config, self.config["targets"], self.source / "releases", "v1")

    def test_symbols_are_separate(self):
        (self.source / "Player.pdb").write_bytes(b"symbols")
        release = self.prepare()
        self.assertTrue((release / "symbols/linux/Player.pdb").is_file())
        self.assertFalse((release / "content/linux/Player.pdb").exists())
        self.assertTrue((self.source / "Player.pdb").is_file())

    def test_local_appid_rejected(self):
        (self.source / "steam_appid.txt").write_text("480")
        with self.assertRaisesRegex(pub.ReleaseError, "steam_appid"):
            self.prepare()

    def test_steam_preview_and_upload_are_distinct(self):
        release = self.prepare()
        manifest = pub.verify_release(release)
        preview = pub.steam_scripts(release, manifest, preview=True, branch="beta").read_text()
        upload = pub.steam_scripts(release, manifest, preview=False, branch="beta").read_text()
        self.assertIn('"Preview" "1"', preview)
        self.assertNotIn('"SetLive"', preview)
        self.assertIn('"Preview" "0"', upload)
        self.assertIn('"SetLive" "beta"', upload)
        self.assertNotIn("symbols", (release / "steampipe/depot_123002.vdf").read_text())
        with self.assertRaises(pub.ReleaseError):
            pub.steam_scripts(release, manifest, preview=False, branch="default")

    def test_ids_optional_until_steam_action(self):
        self.config["steam"]["appId"] = None
        release = self.prepare()
        with self.assertRaisesRegex(pub.ReleaseError, "App ID"):
            pub.steam_scripts(release, pub.verify_release(release), preview=True)

    def test_upload_requires_tool_and_no_password_argument(self):
        release = self.prepare()
        with self.assertRaises(pub.ReleaseError):
            pub.steam_run(release, None, "builder", upload=True)
        with mock.patch.object(pub.subprocess, "run") as run:
            pub.steam_run(release, "steamcmd", "builder", upload=True)
            args = run.call_args.args[0]
            self.assertEqual(args[:3], ["steamcmd", "+login", "builder"])
            self.assertEqual(args[3], "+run_app_build")

    def test_host_build_recipes_wait_and_validate(self):
        self.target["buildCommands"] = {"windows": [["builder.exe", "project with spaces"]]}
        with mock.patch.object(pub, "host_platform", return_value="windows"), mock.patch.object(pub.subprocess, "run") as run:
            pub.run_build(self.root, self.config["targets"])
            self.assertEqual(run.call_args.args[0], ["builder.exe", "project with spaces"])
            self.assertTrue(run.call_args.kwargs["check"])
        with mock.patch.object(pub, "host_platform", return_value="linux"), self.assertRaises(pub.ReleaseError):
            pub.run_build(self.root, self.config["targets"])

    def test_editor_build_waits_for_its_completion_receipt(self):
        self.target["editorPlatform"] = "Linux"
        replies = [{"workspaceRoot": str(self.root)}, {"running": False}, {"generation": 7},
                   {"generation": 7, "running": True, "message": "Compiling"},
                   {"generation": 7, "running": False, "succeeded": True, "cancelled": False,
                    "outputDirectory": str(self.source), "message": "Done"}]
        with mock.patch.object(pub, "editor_call", side_effect=replies), mock.patch.object(pub.time, "sleep") as sleep:
            pub.build_in_editor(self.root, self.target)
            sleep.assert_called_once_with(2)

    def test_editor_failure_and_superseded_build_never_publish(self):
        self.target["editorPlatform"] = "Linux"
        for status in ({"generation": 8}, {"generation": 7, "running": False, "succeeded": False,
                                            "cancelled": False, "errors": 1,
                                            "errorLines": ["script compile failed"]}):
            replies = [{"workspaceRoot": str(self.root)}, {"running": False}, {"generation": 7}, status]
            with mock.patch.object(pub, "editor_call", side_effect=replies), self.assertRaises(pub.ReleaseError):
                pub.build_in_editor(self.root, self.target)

    def test_wrong_editor_project_is_rejected_before_build(self):
        with mock.patch.object(pub, "editor_call", return_value={"workspaceRoot": str(self.root / "different")}) as call:
            with self.assertRaisesRegex(pub.ReleaseError, "different project"):
                pub.build_in_editor(self.root, {**self.target, "editorPlatform": "Linux"})
            self.assertEqual(call.call_count, 1)

    def test_incomplete_package_index_rejected(self):
        (self.source / "Packages").mkdir()
        pub.write_json(self.source / "Packages/packages.index", {"packages": [{"name": "water", "alias": "water"}]})
        with self.assertRaisesRegex(pub.ReleaseError, "Incomplete staged package"):
            pub.validate_payload(self.source, self.target)

    def native_package(self, content, recorded, module, data):
        """Stage the package 'eztree' in `content` with the native module 'Eztree', whose record names `recorded`, and
        write `data` to `module`."""
        package = content / "Packages/eztree"
        (package / "Assets").mkdir(parents=True)
        (package / "Assets/.assetmanifest").write_text("{}\n", encoding="utf-8")
        (package / "NativeScripts").mkdir()
        (package / "NativeScripts/last_build.txt").write_text(f"digest\n{recorded}\n", encoding="utf-8")
        pub.write_json(content / "Packages/packages.index",
                       {"packages": [{"name": "eztree", "alias": "eztree", "nativeModules": ["Eztree"]}]})
        module.parent.mkdir(parents=True, exist_ok=True)
        module.write_bytes(data)

    def test_mac_native_package_module_in_frameworks(self):
        # The export moves the module into Contents/Frameworks and records it from the package's folder.
        root, content, target = self.mac_bundle()
        self.native_package(content, "../../../Frameworks/Packages/eztree/Eztree.dylib",
                            root / "Game.app/Contents/Frameworks/Packages/eztree/Eztree.dylib", binary("macos", "arm64"))
        pub.validate_payload(root, target)

    def test_native_package_module_stays_inside_the_export(self):
        layouts = {"windows": (self.windows_export(), "Eztree.dll", binary("windows")),
                   "macos": (self.mac_bundle(), "Eztree.dylib", binary("macos", "arm64")),
                   "linux": ((self.source, self.source, self.target), "Eztree.so", binary())}
        for platform, ((root, content, target), name, data) in layouts.items():
            with self.subTest(platform=platform):
                package = content / "Packages/eztree"
                self.native_package(content, f"NativeScripts/{name}", package / "NativeScripts" / name, data)
                pub.validate_payload(root, target)
                outside = self.root / f"Outside-{platform}" / name
                outside.parent.mkdir()
                outside.write_bytes(data)
                for recorded, message in ((os.path.relpath(outside, package).replace(os.sep, "/"), "leaves the export"),
                                          ("NativeScripts/Missing" + name, "Missing native package module")):
                    (package / "NativeScripts/last_build.txt").write_text(f"digest\n{recorded}\n",
                                                                          encoding="utf-8")
                    with self.assertRaisesRegex(pub.ReleaseError, message):
                        pub.validate_payload(root, target)

    def test_native_package_module_through_an_outside_symlink_is_refused(self):
        outside = self.root / "Outside"
        outside.mkdir()
        (outside / "Eztree.so").write_bytes(binary())
        self.native_package(self.source, "NativeScripts/Link/Eztree.so", outside / "Eztree.so", binary())
        try:
            (self.source / "Packages/eztree/NativeScripts/Link").symlink_to(outside, target_is_directory=True)
        except OSError:
            self.skipTest("this host cannot create symbolic links")
        with self.assertRaisesRegex(pub.ReleaseError, "leaves the export"):
            pub.validate_payload(self.source, self.target)

    def windows_export(self):
        root = self.root / "Windows"
        shutil.copytree(self.source, root)
        (root / "Player").unlink()
        (root / "Player.exe").write_bytes(binary("windows"))
        (root / "Player.exe").chmod(0o755)
        return root, root, {**self.target, "platform": "windows", "executable": "Player.exe"}

    def test_packed_export_is_accepted_on_each_layout(self):
        layouts = {"windows": self.windows_export(), "macos": self.mac_bundle(),
                   "linux": (self.source, self.source, self.target)}
        for platform, (root, content, target) in layouts.items():
            with self.subTest(platform=platform):
                pack(content, *kPackedFiles)
                pub.validate_payload(root, target)

    def test_packed_lookup_ignores_ascii_letter_case(self):
        pack(self.source, *kPackedFiles)
        config = pub.read_json(self.source / "game.config")
        config["startupScene"] = "scenes/START.scene"
        pub.write_json(self.source / "game.config", config)
        pub.validate_payload(self.source, self.target)

    def test_packed_export_without_a_piece_is_refused(self):
        messages = {"Assets/Scenes/Start.scene": "Missing startupScene asset",
                    "Assets/RenderPipelines/Game.rendergraph": "Missing renderPipeline asset",
                    "Assets/Shaders/main.shaderpkg": "No compiled shader packages"}
        for missing, message in messages.items():
            with self.subTest(missing=missing):
                export = self.root / Path(missing).stem
                shutil.copytree(self.source, export)
                pack(export, *(name for name in kPackedFiles if name != missing))
                (export / missing).unlink()
                with self.assertRaisesRegex(pub.ReleaseError, message):
                    pub.validate_payload(export, self.target)

    def test_packed_gameplay_sources_cannot_silently_lose_scripts(self):
        (self.source / "Assets/Game.cs").write_text("class Game {}")
        pack(self.source, *kPackedFiles, "Assets/Game.cs")
        with self.assertRaisesRegex(pub.ReleaseError, "no compiled gameplay"):
            pub.validate_payload(self.source, self.target)

    def test_damaged_packed_content_is_refused_with_its_reason(self):
        # The loose files stay beside the packed file: a damaged packed file is refused, never read past.
        good = content_archive({name: (self.source / name).read_bytes() for name in kPackedFiles})
        newer, older = pub.ARCHIVE_VERSION + 1, pub.ARCHIVE_VERSION - 1
        reads_version = f", but this tool reads version {pub.ARCHIVE_VERSION}"
        cases = {"is shorter than its header": good[:40],
                 "is not a .gepak file": b"NOTAPAK\0" + good[8:],
                 f"has format version {newer}{reads_version}": good[:8] + struct.pack("<I", newer) + good[12:],
                 f"has format version {older}{reads_version}; prepare the release with the publish_game.py":
                     good[:8] + struct.pack("<I", older) + good[12:],
                 "is truncated": good[:-1],
                 r"its index does not match its hash": good[:-1] + bytes([good[-1] ^ 1])}
        for reason, data in cases.items():
            with self.subTest(reason=reason):
                (self.source / "Content.gepak").write_bytes(data)
                with self.assertRaisesRegex(pub.ReleaseError, reason):
                    pub.validate_payload(self.source, self.target)

    def test_compressed_packed_content_is_checked_by_its_sizes(self):
        # A part stored as one zstd frame (storage 1) decodes to 1 to 2^20 bytes from at most 2^20 stored bytes.
        files = {name: (self.source / name).read_bytes() for name in kPackedFiles}
        for name in kPackedFiles:
            (self.source / name).unlink()
        (self.source / "Content.gepak").write_bytes(content_archive(files, storage=1, decoded=1 << 20))
        pub.validate_payload(self.source, self.target)
        cases = {r"\(storage 2\)": content_archive(files, storage=2),
                 "compressed part decodes to 0 bytes": content_archive(files, storage=1, decoded=0),
                 "compressed part decodes to 1048577 bytes": content_archive(files, storage=1, decoded=(1 << 20) + 1),
                 "compressed part is stored in 1048577 bytes": content_archive(
                     {name: bytes((1 << 20) + 1) for name in files}, storage=1, decoded=1 << 20)}
        for reason, data in cases.items():
            with self.subTest(reason=reason):
                (self.source / "Content.gepak").write_bytes(data)
                with self.assertRaisesRegex(pub.ReleaseError, reason):
                    pub.validate_payload(self.source, self.target)

    def test_invalid_ssh_host_cannot_be_an_option(self):
        for host in ("-oProxyCommand=evil", "deck@host;echo evil", "deck@host\n"):
            with self.assertRaises(pub.ReleaseError):
                pub.ssh_command(host)

    def test_template_identity_tracks_dirty_sources_and_runtime(self):
        repo = self.root / "repo"
        (repo / "Engine").mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True)
        source = repo / "Engine/Test.cpp"
        source.write_text("version 1")
        (self.source / "libEngine.so").write_bytes(binary())
        identity = deck_template.fingerprint(repo)
        deck_template.seal(repo, self.source, identity)
        deck_template.verify(identity, self.source)
        source.write_text("version 2")
        with self.assertRaisesRegex(pub.ReleaseError, "stale"):
            deck_template.verify(deck_template.fingerprint(repo), self.source)
        with self.assertRaisesRegex(pub.ReleaseError, "changed during compilation"):
            deck_template.seal(repo, self.source, identity)
        with self.assertRaisesRegex(pub.ReleaseError, "no engine source identity"):
            deck_template.verify("", self.source)
        source.write_text("version 1")
        (self.source / "libEngine.so").write_bytes(b"different runtime")
        with self.assertRaisesRegex(pub.ReleaseError, "changed after compilation"):
            deck_template.verify(identity, self.source)

    def test_editor_stamp_matches_fingerprint_and_rewrites_only_on_change(self):
        repo = self.root / "repo"
        (repo / "Engine").mkdir(parents=True)
        subprocess.run(["git", "init", "-q", str(repo)], check=True)
        (repo / "Engine/Test.cpp").write_text("version 1")
        stamp_file = self.root / "editor/Tools/SteamDeck/engine-source.fingerprint"
        deck_template.stamp(repo, stamp_file)
        self.assertEqual(stamp_file.read_text(encoding="utf-8"), deck_template.fingerprint(repo))
        written = stamp_file.stat().st_mtime_ns
        os.utime(stamp_file, ns=(written - 10**9, written - 10**9))
        deck_template.stamp(repo, stamp_file)
        self.assertEqual(stamp_file.stat().st_mtime_ns, written - 10**9)

    def test_editor_stamp_without_checkout_is_empty(self):
        not_a_checkout = self.root / "sources"
        not_a_checkout.mkdir()
        stamp_file = self.root / "engine-source.fingerprint"
        deck_template.stamp(not_a_checkout, stamp_file)
        self.assertEqual(stamp_file.read_text(encoding="utf-8"), "")

    def test_promotion_failure_restores_both_old_outputs(self):
        candidate, output = self.root / "candidate", self.root / "output"
        for root, data in ((candidate, b"new"), (output, b"old")):
            (root / "steamdeck-player").mkdir(parents=True)
            (root / "steamdeck-player/Player").write_bytes(data)
            (root / "steamdeck-player.tar.gz").write_bytes(data)
        real_rename = Path.rename
        def fail_archive(path, target):
            if path == candidate / "steamdeck-player.tar.gz":
                raise OSError("simulated promotion failure")
            return real_rename(path, target)
        with mock.patch.object(Path, "rename", fail_archive), self.assertRaises(OSError):
            build_deck.promote(candidate, output)
        self.assertEqual((output / "steamdeck-player/Player").read_bytes(), b"old")
        self.assertEqual((output / "steamdeck-player.tar.gz").read_bytes(), b"old")

    @unittest.skipIf(os.name == "nt", "The Docker shell entry runs in WSL on Windows")
    def test_deck_preflight_preserves_last_build(self):
        bin_dir = self.root / "bin"
        bin_dir.mkdir()
        docker = bin_dir / "docker"
        docker.write_text("#!/bin/sh\nexit 0\n")
        docker.chmod(0o755)
        output = self.root / "last-deck-build"
        (output / "steamdeck-player").mkdir(parents=True)
        sentinel = output / "steamdeck-player/Player"
        sentinel.write_bytes(b"last successful game")
        script = Path(pub.__file__).parent / "build-steamdeck-docker.sh"
        if not script.is_file():
            self.skipTest("Source shell script is not part of this remote unit-test bundle")
        env = {**os.environ, "PATH": str(bin_dir) + os.pathsep + os.environ["PATH"],
               "GE_STEAMDECK_HOST_DIST_DIR": str(output), "GE_STEAMDECK_PROJECT_ROOT": str(self.root),
               "VCPKG_MAX_CONCURRENCY": "1", "JOBS": "1"}
        subprocess.run(["bash", str(script), "--check"], env=env, check=True, capture_output=True)
        self.assertEqual(sentinel.read_bytes(), b"last successful game")

    @unittest.skipIf(os.name == "nt", "Remote receiver runs on SteamOS")
    @unittest.skipUnless(hasattr(tarfile, "data_filter"), "Remote receiver requires modern tarfile extraction filters")
    def test_deck_receiver_verifies_then_switches_and_rolls_back(self):
        def install(version, corrupt=False):
            data = b"new build " + version.encode()
            buffer = io.BytesIO()
            checksum = pub.hashlib.sha256(data).hexdigest()
            manifest = json.dumps({"Player": {"sha256": "wrong" if corrupt else checksum}}).encode()
            with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
                for name, value in (("Player", data), (".deploy-manifest.json", manifest)):
                    entry = tarfile.TarInfo(name)
                    entry.size = len(value)
                    entry.mode = 0o755
                    archive.addfile(entry, io.BytesIO(value))
            return subprocess.run([sys.executable, "-c", pub.REMOTE_INSTALL, "deck", version, "Player"],
                                  input=buffer.getvalue(), env={**os.environ, "HOME": str(self.root)}, capture_output=True)
        self.assertEqual(install("v1").returncode, 0)
        self.assertNotEqual(install("broken", corrupt=True).returncode, 0)
        self.assertEqual(os.readlink(self.root / "deck/current"), "releases/v1")
        self.assertEqual(install("v2").returncode, 0)
        subprocess.run([sys.executable, "-c", pub.REMOTE_ROLLBACK, "deck"],
                       env={**os.environ, "HOME": str(self.root)}, capture_output=True, check=True)
        self.assertEqual(os.readlink(self.root / "deck/current"), "releases/v1")

    def engine_line(self, source, start, *values):
        """The line that the engine file `source` logs with a text that starts with `start`, for `values`. Only the levels
        that the Player logs count, and a text ends here at its first quotation mark."""
        code = (Path(__file__).resolve().parents[1] / source).read_text(encoding="utf-8")
        texts = {text for text in re.findall(r'Logger::Log::(?:Info|Warning|Error)\("([^"\\]*)', code) if text.startswith(start)}
        self.assertEqual(len(texts), 1, f"{source} must log one text that starts with {start!r}, as Info or above. "
                                        "When that text changes, change startup_failure in publish_game.py with it")
        return "[12:00:00.000] [INFO] " + texts.pop().format(*values).rstrip() + "\n"

    def player_logs(self):
        """Logs in the engine's own words of a Player that the check stops after 1 s, as (name, log, what the end of the
        failure must be or None for a good start)."""
        loader, player = "Engine/Source/Engine/Loading/SceneLoader.cpp", "Apps/Player/Source/PlayerApplication.cpp"
        scene, limit = "Assets/Scenes/Start.scene", " (the check stopped the Player after 1 s; --seconds takes up to 60)"
        started = self.engine_line(player, "Player: Initialized successfully", "Game")
        refused = self.engine_line(player, "Player: cannot start. ", "Export the game again")
        no_scene = self.engine_line(player, "Player: this run has no startup scene")
        loading = self.engine_line(loader, "SceneLoad: loading", scene)
        shown = self.engine_line(loader, "SceneLoad: '{}' revealed", scene, 1.25)
        failed = self.engine_line(loader, "SceneLoad: cannot load", scene, "the file is not a scene")
        replaced = self.engine_line(loader, "SceneLoad: '{}' cancelled", scene, "a newer load")
        stopped = self.engine_line(loader, "SceneLoad: '{}' cancelled", scene, "CancelAll()")
        return (("the scene is shown", started + loading + shown, None),
                ("a newer load replaces the first", started + loading + replaced + loading + shown, None),
                ("the scene does not load", started + loading + failed, f"SceneLoad: cannot load '{scene}': the file is not a scene"),
                ("a later scene does not load", started + loading + shown + loading + failed, "the file is not a scene"),
                ("the load is stopped", started + loading + stopped, "cancelled by CancelAll()" + limit),
                ("the load does not end", started + loading, f"SceneLoad: loading '{scene}'" + limit),
                ("no scene is asked for", started, "no scene load started"),
                ("the game names no scene", no_scene + started, no_scene.split("] ")[-1].rstrip()),
                ("the Player refuses to start", refused, "Player: cannot start. Export the game again"),
                ("the Player does not start", "Vulkan: no device\n", "did not report that it started" + limit))

    def test_deck_start_check_reads_the_lines_that_the_engine_writes(self):
        for name, log, reason in self.player_logs():
            with self.subTest(name):
                failure = pub.startup_failure(log, 1)
                if reason is None:
                    self.assertIsNone(failure)
                else:
                    self.assertTrue((failure or "").endswith(reason), failure)

    @unittest.skipIf(os.name == "nt", "The start check runs on SteamOS")
    def test_deck_start_check_runs_the_player_and_names_the_failure(self):
        release, tools = self.root / "deck/releases/v1", self.root / "tools"
        release.mkdir(parents=True)
        tools.mkdir()
        (self.root / "deck/current").symlink_to("releases/v1")
        for script, body in ((tools / "ldd", ""), (release / "launch.sh", "cat player.txt\nexec sleep 60\n")):
            script.write_text("#!/bin/sh\n" + body, encoding="utf-8")
            script.chmod(0o755)
        env = {**os.environ, "HOME": str(self.root), "PATH": str(tools) + os.pathsep + os.environ["PATH"]}
        for name, log, reason in self.player_logs():
            with self.subTest(name):
                (release / "player.txt").write_text(log, encoding="utf-8")
                result = subprocess.run([sys.executable, "-c", pub.REMOTE_SMOKE, "deck", "launch.sh", "1"],
                                        env=env, capture_output=True, text=True)
                if reason is None:
                    self.assertEqual(result.returncode, 0, result.stderr)
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertTrue(result.stderr.rstrip().endswith(reason), result.stderr)
        with self.subTest("the Player ends by itself, so more time does not help"):
            (release / "launch.sh").write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            result = subprocess.run([sys.executable, "-c", pub.REMOTE_SMOKE, "deck", "launch.sh", "10"],
                                    env=env, capture_output=True, text=True)
            self.assertTrue(result.stderr.rstrip().endswith("did not report that it started"), result.stderr)

    def install_on_stand_in_deck(self, *args, rsync_host="", launcher="Tower", write_launcher=True):
        """Runs deploy-steamdeck.sh with stand-in ssh and rsync. The stand-in ssh runs each remote
        command with bash in a temporary Deck home, as the Deck user's login shell does."""
        script = Path(pub.__file__).parent / "deploy-steamdeck.sh"
        if not script.is_file():
            self.skipTest("Source shell script is not part of this remote unit-test bundle")
        # The Deck side lives in a folder whose path the script accepts as an install folder.
        deck = Path(tempfile.mkdtemp(prefix="deck-install-")).resolve()
        self.addCleanup(shutil.rmtree, deck, True)
        (deck / "home/devkit-utils").mkdir(parents=True)
        stand_ins = {
            # A resolver takes no bracketed host: ssh keeps the brackets, so the stand-in refuses one.
            self.root / "deploy bin/ssh": 'printf "%s\\0" "$@" >> "$GE_DEPLOY_RECORD"; echo >> "$GE_DEPLOY_RECORD"\n'
                                          'if [[ "${@: -2:1}" == *"["* ]]; then\n'
                                          '  echo "ssh: Could not resolve hostname ${@: -2:1}" >&2; exit 255\n'
                                          'fi\n'
                                          'export HOME="$GE_DEPLOY_DECK_HOME"; cd "$HOME" && exec bash -c "${!#}"\n',
            # rsync splits its -e command at spaces and keeps quoted parts whole, with no backslash
            # escape; it then runs that command with the text before the target's first ':' as the
            # host, and its server command (here: true).
            self.root / "deploy bin/rsync": 'printf "%s\\0" "$@" >> "$GE_DEPLOY_RECORD"; echo >> "$GE_DEPLOY_RECORD"\n'
                                            'while [[ "$1" != -e ]]; do shift; done; remote_shell=$2\n'
                                            'source=${@: -2:1}; target=${!#}; host=${GE_DEPLOY_RSYNC_HOST:-${target%%:*}}\n'
                                            'target=${target#*:}; target=${target/#\\~\\//$GE_DEPLOY_DECK_HOME/}\n'
                                            'words=(); while IFS= read -r -d "" word; do words+=("$word"); done < <(\n'
                                            '  python3 -I -c "import shlex, sys; lex = shlex.shlex(sys.argv[1], posix=True)\n'
                                            'lex.whitespace_split = True; lex.escape = \\"\\"\n'
                                            'sys.stdout.write(\\"\\".join(word + chr(0) for word in lex))" "$remote_shell")\n'
                                            '"${words[@]}" "$host" true || exit 12\n'
                                            'mkdir -p "$target" && cp -R "$source." "$target"\n',
            deck / "home/devkit-utils/steam-client-create-shortcut": 'printf "%s\\0" "$@" > "$HOME/../shortcut"\n',
            deck / "home/devkit-utils/steam-client-launch": 'printf "%s\\0" "$@" > "$HOME/../launched"\n',
        }
        for path, body in stand_ins.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("#!/usr/bin/env bash\n" + body, encoding="utf-8")
            path.chmod(0o755)
        # The package's desktop entry names its launcher on the Exec= line, as the exporter writes it.
        package = self.root / "package 'x'"
        package.mkdir(exist_ok=True)
        for name in ("Player", "launch.sh", "icon.png") + ((launcher,) if write_launcher else ()):
            (package / name).write_text("#!/bin/sh\n", encoding="utf-8")
        (package / "gameengine-player.desktop").write_text(
            "[Desktop Entry]\nName=__APP_NAME__\nExec=\"__INSTALL_DIR__/" + launcher + "\"\n"
            "Path=__INSTALL_DIR__\nIcon=__INSTALL_DIR__/icon.png\n", encoding="utf-8")
        env = {key: value for key, value in os.environ.items() if not key.startswith("GE_STEAMDECK_")}
        env.update({"PATH": str(self.root / "deploy bin") + os.pathsep + os.environ["PATH"],
                    "HOME": str(self.root / "host home"), "GE_DEPLOY_RECORD": str(deck / "remote calls"),
                    "GE_DEPLOY_DECK_HOME": str(deck / "home"), "GE_DEPLOY_MARK": str(deck / "mark"),
                    "GE_DEPLOY_RSYNC_HOST": rsync_host})
        result = subprocess.run(["bash", str(script), "--source", str(package), "--host", "deck.local",
                                 "--remote-dir", str(deck / "game"), *args],
                                env=env, capture_output=True, text=True)
        return deck, result

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_quotes_every_word_it_sends_to_the_deck(self):
        hostile = "Tower $5 'a$(touch ${GE_DEPLOY_MARK})b' & x & %OS% \"q\" |&\\ `touch ${GE_DEPLOY_MARK}`"
        key = self.root / "keys/deck's key"
        key.parent.mkdir()
        key.write_text("stand-in key\n", encoding="utf-8")
        # The launcher's file name keeps what a file-safe game name can hold.
        hostile_file = "Tower $5 'a$(touch ${GE_DEPLOY_MARK})b' & x & %OS% `touch ${GE_DEPLOY_MARK}`"
        # Each name, its Name= value, the package's launcher and its Exec= argument as the Desktop Entry Specification
        # writes them.
        for name, name_value, launcher_name, exec_name in (
                ("Rogue's Tower", "Rogue's Tower", "Rogue's Tower", "Rogue's Tower"),
                (hostile, r"""Tower $5 'a$(touch ${GE_DEPLOY_MARK})b' & x & %OS% "q" |&\\ `touch ${GE_DEPLOY_MARK}`""",
                 hostile_file, r"""Tower \\$5 'a\\$(touch \\${GE_DEPLOY_MARK})b' & x & %%OS%% \\`touch \\${GE_DEPLOY_MARK}\\`"""),
                (" A\tB\rC\nD", r"\sA\tB\rC\nD", "A B", "A B"),
                ("Château Ω", "Château Ω", "Château Ω", "Château Ω")):
            with self.subTest(name=name):
                deck, result = self.install_on_stand_in_deck("--app-name", name, "--ssh-key", str(key), "--launch",
                                                             launcher=launcher_name)
                self.assertFalse((deck / "mark").exists(), "the name ran a command on the Deck")
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                calls = [call.split(b"\0") for call in (deck / "remote calls").read_bytes().split(b"\0\n") if call]
                ssh_calls = [call for call in calls if call[0] == b"-o"]
                self.assertIn(b"true", [call[-1] for call in ssh_calls], "rsync did not start ssh")
                for call in ssh_calls:
                    self.assertEqual(call[call.index(b"-i") + 1].decode(), str(key))
                self.assertEqual((deck / "launched").read_bytes().split(b"\0")[0].decode(), name)
                launcher = deck / "game" / launcher_name
                self.assertTrue(os.access(launcher, os.X_OK))
                entry = (deck / "home/.local/share/applications/gameengine-player.desktop").read_text(encoding="utf-8")
                self.assertIn("\nName=" + name_value + "\n", entry)
                self.assertIn('\nExec="' + str(deck / "game") + "/" + exec_name + '"\n', entry)
                shortcut = (deck / "shortcut").read_bytes().split(b"\0")
                self.assertEqual(shortcut[shortcut.index(b"--name") + 1].decode(), name)
                self.assertEqual(shortcut[shortcut.index(b"--command") + 1].decode(), str(launcher))

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_refuses_words_it_cannot_send_safely(self):
        for option, value, line in (("--user", "-oProxyCommand=touch ${GE_DEPLOY_MARK}", "SSH user"),
                                    ("--host", "-oProxyCommand=touch ${GE_DEPLOY_MARK}", "host"),
                                    ("--user", "-oProxyJump", "SSH user"),
                                    ("--host", "-oProxyJump", "host must be"),
                                    ("--remote-dir", "/x y", "install folder must not hold a space"),
                                    ("--remote-dir", "/x'y", "must hold only letters"),
                                    ("--host", "deck;x", "host must be"),
                                    ("--host", "[fe80::1", "host must be")):
            with self.subTest(option=option, value=value):
                deck, result = self.install_on_stand_in_deck(option, value)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn(line, result.stderr)
                self.assertFalse((deck / "remote calls").exists())
                self.assertFalse((deck / "mark").exists())

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_takes_every_host_form(self):
        # ssh takes an IPv6 address without brackets. rsync reads a host only up to its first ':',
        # so it gets a placeholder host and starts ssh for the real one.
        for host, ssh_host in (("fe80::1%en0", b"deck@fe80::1%en0"), ("[fe80::1%en0]", b"deck@fe80::1%en0"),
                               ("steamdeck", b"deck@steamdeck")):
            with self.subTest(host=host):
                deck, result = self.install_on_stand_in_deck("--host", host)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                calls = [call.split(b"\0") for call in (deck / "remote calls").read_bytes().split(b"\0\n") if call]
                ssh_calls = [call for call in calls if call[0] == b"-o"]
                self.assertIn(b"true", [call[-1] for call in ssh_calls], "rsync did not start ssh")
                self.assertEqual({call[-2] for call in ssh_calls}, {ssh_host})
                rsync_calls = [call for call in calls if call[0] == b"-az"]
                self.assertEqual([call[-1] for call in rsync_calls],
                                 [b"ge-steam-deck:" + str(deck / "game").encode() + b"/"])
                wrapper = Path(rsync_calls[0][rsync_calls[0].index(b"-e") + 1].decode())
                self.assertFalse(wrapper.parent.exists(), "the ssh wrapper's folder outlives the install")

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_stops_when_rsync_asks_for_another_host(self):
        deck, result = self.install_on_stand_in_deck(rsync_host="elsewhere")
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("ssh-for-rsync: rsync asked for host elsewhere", result.stderr)
        rsync_call = next(call.split(b"\0") for call in (deck / "remote calls").read_bytes().split(b"\0\n")
                          if call.startswith(b"-az"))
        self.assertFalse(Path(rsync_call[rsync_call.index(b"-e") + 1].decode()).parent.exists())

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_takes_a_folder_under_the_deck_users_home(self):
        deck, result = self.install_on_stand_in_deck("--remote-dir", "~/game")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(os.access(deck / "home/game/Tower", os.X_OK))
        entry = (deck / "home/.local/share/applications/gameengine-player.desktop").read_text(encoding="utf-8")
        self.assertIn("\nPath=" + str(deck / "home/game") + "\n", entry)

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_keeps_a_placeholder_word_inside_a_name_or_folder(self):
        for args, folder, name, launcher in (
                (("--app-name", "a__INSTALL_DIR__b"), "game", "a__INSTALL_DIR__b", "a__INSTALL_DIR__b"),
                (("--remote-dir", "~/g__APP_NAME__"), "home/g__APP_NAME__", "Open Engine Player", "Tower")):
            with self.subTest(args=args):
                deck, result = self.install_on_stand_in_deck(*args, launcher=launcher)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                entry = (deck / "home/.local/share/applications/gameengine-player.desktop").read_text(encoding="utf-8")
                self.assertIn("\nName=" + name + "\n", entry)
                self.assertIn('\nExec="' + str(deck / folder / launcher) + '"\n', entry)
                self.assertIn("\nPath=" + str(deck / folder) + "\nIcon=" + str(deck / folder / "icon.png") + "\n", entry)

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_runs_the_launcher_that_the_package_names(self):
        # A game named "Player" has the launcher "Player game": the menu entry and the shortcut must not run the
        # program without launch.sh.
        deck, result = self.install_on_stand_in_deck("--app-name", "Player", launcher="Player game")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        launcher = deck / "game/Player game"
        self.assertTrue(os.access(launcher, os.X_OK))
        entry = (deck / "home/.local/share/applications/gameengine-player.desktop").read_text(encoding="utf-8")
        self.assertIn("\nName=Player\n", entry)
        self.assertIn('\nExec="' + str(launcher) + '"\n', entry)
        shortcut = (deck / "shortcut").read_bytes().split(b"\0")
        self.assertEqual(shortcut[shortcut.index(b"--command") + 1].decode(), str(launcher))

    @unittest.skipIf(os.name == "nt", "The Deck install script runs from macOS and Linux hosts")
    def test_deck_install_stops_on_a_package_that_names_no_launcher(self):
        for launcher, write_launcher in (("__APP_NAME__", False), ("Tower", False), ("../Tower", True)):
            with self.subTest(launcher=launcher, write_launcher=write_launcher):
                deck, result = self.install_on_stand_in_deck(launcher=launcher, write_launcher=write_launcher)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("Export the game again", result.stderr)
                self.assertFalse((deck / "remote calls").exists())


if __name__ == "__main__":
    unittest.main()
