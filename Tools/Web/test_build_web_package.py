#!/usr/bin/env python3
"""build_web_package.py over a stub engine module: the package's file list and manifest, the
size report, the refusal of a stub or incomplete module, the notices of the package and of a
game, and the version derivation.

    GE_CONTENT_ARCHIVE_TOOL=build/<preset>/bin/DebugFast/Tools/ContentArchiveTool \
        python Tools/Web/test_build_web_package.py

The package tests bundle the facade, so they need `npm ci` in Apps/WebLibrary/ts. The tests that
write or read an engine pack run the ContentArchiveTool GE_CONTENT_ARCHIVE_TOOL names (a desktop
build's bin/<config>/Tools/ContentArchiveTool); without it they fail with that fix.
"""

from __future__ import annotations

import argparse
import contextlib
import fnmatch
import io
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_web_package as package  # noqa: E402
import builtin_shader_cook  # noqa: E402
import engine_pack  # noqa: E402
import export_web_player  # noqa: E402
import content_archive  # noqa: E402

kSourceVersion = package.SourceVersion(package.kRepoRoot / "VERSION")
kHasBundler = (package.kFacadeDir / "node_modules" / "esbuild" / "bin" / "esbuild").is_file()
kImportMap = re.compile(r'<script type="importmap">(.*?)</script>', re.S)


def ArchiveTool() -> Path:
    tool = Path(os.environ.get("GE_CONTENT_ARCHIVE_TOOL", ""))
    if not tool.is_file():
        raise AssertionError("set GE_CONTENT_ARCHIVE_TOOL to a built ContentArchiveTool "
                             "(cmake --build <desktop build> --target ContentArchiveTool)")
    return tool


def WritePack(pack: Path, files: dict[str, bytes]) -> None:
    """Pack `files` (path: bytes) into `pack` through the tool."""
    with tempfile.TemporaryDirectory(prefix="test_pack_") as scratch:
        for path, data in files.items():
            (Path(scratch) / path).parent.mkdir(parents=True, exist_ok=True)
            (Path(scratch) / path).write_bytes(data)
        content_archive.Pack(ArchiveTool(), Path(scratch), list(files), pack)


def LongPathForm(path: Path) -> Path:
    """`path` in the form that this process opens past 260 characters: extended-length on Windows, else as given."""
    return Path("\\\\?\\" + str(path)) if os.name == "nt" else path

# Shader sources that hold third-party code, by the repository notice that covers them.
# Patterns are relative to the repository root.
# A new shader port adds its row here; the test checks only the ports this table names.
kShaderPortNotices = {
    "Engine/Modules/Ocean/NOTICE": ("Engine/Modules/Rendering/Shaders/Ocean/*",
                                    "Engine/Modules/Rendering/Shaders/Water/*"),
    "Engine/Modules/VolumetricClouds/ThirdParty/SebLague-Clouds/LICENSE": (
        "Engine/Modules/VolumetricClouds/Shaders/volumetric_clouds_*",),
    "Packages/fidelityfx-dof/LICENSE.txt": ("Packages/fidelityfx-dof/Assets/Shaders/ffx_dof_*.comp",),
    "ThirdParty/BendScreenSpaceShadows/LICENSE.txt": (
        "Engine/Modules/Rendering/Shaders/ScreenSpaceShadows/screen_space_shadow.comp",),
    "ThirdParty/FidelityFX-Denoiser/LICENSE.txt": (
        "Engine/Modules/Rendering/Shaders/ScreenSpaceReflections/sssr_prefilter.comp",
        "Engine/Modules/Rendering/Shaders/ScreenSpaceReflections/sssr_reproject.comp"),
    "ThirdParty/GTAO/LICENSE.txt": ("Engine/Modules/Rendering/Shaders/AmbientOcclusion/gtao.comp",
                                    "Engine/Modules/Rendering/Shaders/AmbientOcclusion/gtao_blur.comp",
                                    "Engine/Modules/Rendering/Shaders/AmbientOcclusion/gtao_upsample.comp"),
    "ThirdParty/KhronosPbrNeutral/LICENSE.txt": ("Engine/Modules/Rendering/Shaders/tonemap.frag",),
    "ThirdParty/KinoBloom/LICENSE.md": ("Engine/Modules/Rendering/Shaders/bloom_octave_gather.frag",
                                        "Engine/Modules/Rendering/Shaders/fog_glow_*.frag"),
    "ThirdParty/MinimalAgX/LICENSE.txt": ("Engine/Modules/Rendering/Shaders/tonemap.frag",),
    "ThirdParty/OCASMDepthVeil/LICENSE": ("Engine/Modules/Rendering/Shaders/bloom_threshold.comp",),
    "ThirdParty/OpenColorIO/LICENSE.txt": ("Engine/Modules/Rendering/Shaders/Includes/tonemap_aces2*.glsl",),
    "ThirdParty/PunikontaVhs/LICENSE.md": ("Engine/Modules/Rendering/Shaders/vhs.frag",),
    "ThirdParty/SENaturalBloomDirtyLens/LICENSE.txt": (
        "Engine/Modules/Rendering/Shaders/bloom_lens_dirt.frag",
        "Engine/Modules/Rendering/Shaders/bloom_lens_dirt_gather.frag"),
    "ThirdParty/SpeedballGi/LICENSE.md": ("Engine/Modules/Rendering/Shaders/Includes/ddgi_common.glsl",
                                          "Engine/Modules/Rendering/Shaders/ddgi_blend.comp",
                                          "Engine/Modules/Rendering/Shaders/ddgi_upload.comp"),
    "ThirdParty/Slug/LICENSE-MIT": ("Engine/Modules/Rendering/Shaders/UI/slug_functions.glsl",),
    "Packages/film-simulation/LICENSE.txt": ("Packages/film-simulation/Assets/Shaders/film_simulation_grain.frag",),
}


kInclude = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)


def WithIncludes(paths: list[Path]) -> set[Path]:
    """`paths` and every file that they include, directly or not."""
    found: set[Path] = set()
    pending = [path.resolve() for path in paths if path.is_file()]
    while pending:
        path = pending.pop()
        if path in found:
            continue
        found.add(path)
        roots = (path.parent, engine_pack.kEngineShaders, *builtin_shader_cook.kSharedShaderRoots)
        for name in kInclude.findall(path.read_text(encoding="utf-8", errors="replace")):
            included = next((root / name for root in roots if (root / name).is_file()), None)
            if included is not None:
                pending.append(included.resolve())
    return found


def EnginePackShaderSources() -> set[str]:
    """Every shader source the engine pack cooks, includes or carries, relative to the repository root."""
    sources = []
    for stages in builtin_shader_cook.kPackages.values():
        for stage in stages.values():
            sources.append(stage if isinstance(stage, str) else stage[0])
    sources += [source for source, _ in builtin_shader_cook.kStageShaders.values()]
    paths = [builtin_shader_cook.ResolveShaderSource(name, engine_pack.kEngineShaders) for name in sources]
    for directory in export_web_player.kEngineShaderDirs:
        paths += (engine_pack.kEngineShaders / directory).rglob("*")
    for root, _ in export_web_player.kPackageShaderMounts:
        paths += root.rglob("*")
    return {path.relative_to(package.kRepoRoot).as_posix() for path in WithIncludes(paths)}


class StubTree:
    """Two module trees with empty glue, a one-file engine pack and a components.d.ts."""

    def __init__(self, root: Path):
        self.root = root
        self.dirs = {}
        for build in package.kBuilds:
            directory = root / build
            directory.mkdir()
            for name in (*package.ModuleFiles(build), package.kBindingName):
                (directory / name).write_bytes(b"")
            self.dirs[build] = directory
        self.pack = root / "engine.gepak"
        WritePack(self.pack, {"Assets/stub.txt": b"stub"})
        self.dts = root / "components.d.ts"
        self.dts.write_text("export {};\n")
        self.share = root / "share"
        for port, text in (("jolt", "Jolt license"), ("gtest", "test only")):
            (self.share / port).mkdir(parents=True)
            (self.share / port / "copyright").write_text(text)

    def Args(self, **overrides) -> argparse.Namespace:
        args = argparse.Namespace(st_dir=self.dirs["st"], mt_dir=self.dirs["mt"],
                                  component_dts=self.dts, engine_pack=self.pack,
                                  pack_build_tree=None, seed_project=None,
                                  vcpkg_share=self.share, version=kSourceVersion, allow_stub=True)
        for key, value in overrides.items():
            setattr(args, key, value)
        return args


class PackageTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.tree = StubTree(Path(self.temp.name))
        self.out = Path(self.temp.name) / "package"

    @unittest.skipUnless(kHasBundler, "the facade's bundler is not installed: npm ci in Apps/WebLibrary/ts")
    def test_the_package_holds_every_file_and_a_loadable_manifest(self):
        package.Build(self.tree.Args(), self.out)
        files = sorted(path.relative_to(self.out).as_posix()
                       for path in self.out.rglob("*") if path.is_file())
        self.assertEqual([name for name in files if not name.startswith("examples/")],
                         package.PackageFiles())
        for page in ("model-viewer",):
            self.assertIn(f"examples/{page}/index.html", files)
            html = (self.out / "examples" / page / "index.html").read_text(encoding="utf-8")
            self.assertIn(package.kPackageImportTarget, html)
        notices = (self.out / package.kNoticesName).read_text(encoding="utf-8")
        self.assertIn("## jolt (vcpkg port, a dependency of the engine's wasm build)", notices)
        self.assertIn("Jolt license", notices)
        self.assertNotIn("test only", notices)
        self.assertIn("## coi-serviceworker", notices)

        manifest = json.loads((self.out / "package.json").read_text(encoding="utf-8"))
        self.assertEqual((manifest["name"], manifest["version"]), ("@game-crafters-guild/openengine-web", kSourceVersion))
        self.assertEqual(manifest["exports"]["."]["default"], "./opengine.mjs")
        self.assertIs(manifest["sideEffects"], False)
        self.assertEqual(sorted(manifest["files"]),
                         sorted([*(name for name in package.PackageFiles() if name != "package.json"),
                                 "examples/"]))
        self.assertIn(f'var kPackageVersion = "{kSourceVersion}";',
                      (self.out / "opengine.mjs").read_text(encoding="utf-8"))

    @unittest.skipUnless(kHasBundler, "the facade's bundler is not installed: npm ci in Apps/WebLibrary/ts")
    def test_the_facade_carries_each_build_wasm_size(self):
        header = b"\0asm\1\0\0\0"
        (self.tree.dirs["st"] / "opengine-core.st.wasm").write_bytes(header + bytes(3))
        (self.tree.dirs["mt"] / "opengine-core.mt.wasm").write_bytes(header + bytes(5))
        package.Build(self.tree.Args(), self.out)
        self.assertIn("var kCoreWasmBytes = { st: 11, mt: 13 };",
                      (self.out / "opengine.mjs").read_text(encoding="utf-8"))

    @unittest.skipUnless(kHasBundler, "the facade's bundler is not installed: npm ci in Apps/WebLibrary/ts")
    def test_check_reports_each_build_download(self):
        package.Build(self.tree.Args(), self.out)
        report = io.StringIO()
        with contextlib.redirect_stdout(report):
            self.assertEqual(package.Check(self.out, ArchiveTool(), allowStub=True, reportSizes=True), [])
        rows = {line[:32].strip(): [int(value.replace(",", "")) for value in line[32:].split()]
                for line in report.getvalue().splitlines()[1:-1]}
        pack = rows["opengine-core.gepak"]
        self.assertEqual(pack[0], (self.out / "opengine-core.gepak").stat().st_size)
        raw, gzipped, brotli = rows["opengine.mjs"]
        self.assertLess(brotli, gzipped)  # brotli beats gzip on script text
        self.assertLess(gzipped, raw)
        for build in package.kBuilds:
            shared = [rows[name] for name in ("opengine.mjs", package.kBindingName,
                                              "opengine-core.gepak", *package.ModuleFiles(build))]
            self.assertEqual(rows[f"page download at {build}"],
                             [sum(row[column] for row in shared) for column in range(3)])

    @unittest.skipUnless(kHasBundler, "the facade's bundler is not installed: npm ci in Apps/WebLibrary/ts")
    def test_a_split_pack_joins_back_and_checks(self):
        # Random bytes: the archive stores a file that does not compress as it is, so the pack spans many parts.
        noise = random.Random(0)
        WritePack(self.tree.pack, {f"Assets/{n}.bin": noise.randbytes(10240) for n in range(10)})
        package.Build(self.tree.Args(), self.out)
        whole = (self.out / package.kEnginePackName).read_bytes()
        parts = package.SplitPack(self.out, partBytes=4096)
        self.assertFalse((self.out / package.kEnginePackName).exists())
        self.assertEqual(len(parts), -(-len(whole) // 4096))
        self.assertTrue(all((self.out / name).stat().st_size <= 4096 for name in parts))
        self.assertEqual(package.JoinPack(self.out), whole)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(package.Check(self.out, ArchiveTool(), allowStub=True, reportSizes=False), [])
        (self.out / parts[1]).write_bytes(b"x" + (self.out / parts[1]).read_bytes()[1:])
        with self.assertRaises(package.PackageError):
            package.JoinPack(self.out)

    def test_the_site_holds_the_gallery_and_the_models_it_hosts(self):
        models = Path(self.temp.name) / "models"
        models.mkdir()
        (models / "Helmet.glb").write_bytes(b"glTF")
        site = Path(self.temp.name) / "site"
        self.assertEqual(package.WriteSite(site, models), site / "package")
        self.assertEqual((site / "models" / "Helmet.glb").read_bytes(), b"glTF")
        self.assertIn(package.kSiteExamplesLink, (site / "index.html").read_text(encoding="utf-8"))
        (models / "Helmet.glb").unlink()
        with self.assertRaises(package.PackageError):
            package.WriteSite(site, models)

    def test_the_site_pack_drops_the_particle_programs_only(self):
        self.out.mkdir()
        files = {".workspace/.Cache/Shaders/aa/program.shaderpkg": b"mesh program",
                 ".workspace/.Cache/Shaders/bb/program.shaderpkg": b"out vParticleBasis",
                 "Assets/Shaders/Adapters/adapter_vertex.glsl": b"out vParticleBasis"}
        pack = self.out / package.kEnginePackName
        WritePack(pack, files)
        self.assertEqual(package.StripParticlePrograms(self.out, ArchiveTool()), (1, 1))
        kept = content_archive.Paths(ArchiveTool(), pack)
        self.assertEqual(kept, [".workspace/.Cache/Shaders/aa/program.shaderpkg",
                                "Assets/Shaders/Adapters/adapter_vertex.glsl"])
        unpacked = Path(self.temp.name) / "unpacked"
        content_archive.Unpack(ArchiveTool(), pack, unpacked)
        self.assertEqual({path: (unpacked / path).read_bytes() for path in kept},
                         {path: files[path] for path in kept})

    def test_check_reports_a_pack_the_reader_refuses(self):
        self.out.mkdir()
        WritePack(self.out / package.kEnginePackName, {"Assets/a.txt": b"a"})
        image = bytearray((self.out / package.kEnginePackName).read_bytes())
        image[-1] ^= 0xFF  # the index's last byte: its hash no longer matches
        problems = package.PackProblems(bytes(image), ArchiveTool())
        self.assertEqual(len(problems), 1)
        self.assertIn("does not unpack", problems[0])
        self.assertIn("is corrupt", problems[0])

    def test_notices_carry_complete_toolchain_texts_and_example_credits(self):
        self.out.mkdir()
        package.WriteNotices(self.out, self.tree.share, "package")
        notices = (self.out / package.kNoticesName).read_text(encoding="utf-8")
        for relative in ("Tools/Web/licenses/toolchain-notices.md",
                         "Tools/Web/licenses/rust-dependency-notices.md",
                         "Tools/Web/licenses/CC-BY-4.0.txt",
                         "Tools/Web/licenses/CC0-1.0.txt",
                         "Apps/WebLibrary/examples/ASSET_PROVENANCE.md"):
            with self.subTest(source=relative):
                source = (package.kRepoRoot / relative).read_text(encoding="utf-8")
                self.assertIn(source, notices)
        self.assertIn("wgpu-native 29.0.1.1", notices)
        self.assertIn("Naga CLI 29.0.4", notices)
        self.assertIn("Tint / Dawn 36cf1fae0cd8", notices)
        self.assertIn("ABeautifulGame.glb", notices)

    def test_every_shader_port_the_engine_pack_carries_has_its_notice_in_every_game(self):
        sources = EnginePackShaderSources()
        listed = {notice.Path for notice in package.kRepoNotices if not notice.PackageOnly}
        for notice, patterns in kShaderPortNotices.items():
            for pattern in patterns:
                self.assertTrue(any(package.kRepoRoot.glob(pattern)), f"{pattern} matches no file")
            carried = sorted(source for source in sources
                             if any(fnmatch.fnmatchcase(source, pattern) for pattern in patterns))
            with self.subTest(notice=notice):
                self.assertNotEqual(carried, [], "the engine pack carries none of its files: remove the row")
                self.assertIn(notice, listed, f"the engine pack carries {carried}")

    def test_the_game_and_editor_notices_are_the_list_without_the_package_only_entries(self):
        for carrier in ("game", "editor"):
            out = self.out / carrier
            out.mkdir(parents=True)
            package.WriteNotices(out, self.tree.share, carrier)
            notices = (out / package.kNoticesName).read_text(encoding="utf-8")
            self.assertIn(package.kNoticeCarriers[carrier], notices)
            self.assertIn("## jolt (vcpkg port, a dependency of the engine's wasm build)", notices)
            for notice in package.kRepoNotices:
                with self.subTest(carrier=carrier, notice=notice.Name):
                    self.assertEqual(f"## {notice.Name}\n" in notices, not notice.PackageOnly)

    def test_only_the_service_worker_and_the_examples_are_package_only(self):
        # A game ships the player and the shaders, so it carries every other notice.
        packageOnly = {notice.Path for notice in package.kRepoNotices if notice.PackageOnly}
        self.assertEqual(packageOnly, {"Apps/WebLibrary/coi-serviceworker.LICENSE",
                                       "Apps/WebLibrary/examples/ASSET_PROVENANCE.md",
                                       "Tools/Web/licenses/CC-BY-4.0.txt",
                                       "Tools/Web/licenses/CC0-1.0.txt"})

    def test_a_stub_module_is_refused_by_name(self):
        with self.assertRaises(package.PackageError) as refusal:
            package.CopyModules(self.tree.dirs, self.out, allowStub=False)
        for build in package.kBuilds:
            for name in package.ModuleFiles(build):
                self.assertIn(f"{self.tree.dirs[build] / name} is empty (a stub module", str(refusal.exception))

    def test_missing_glue_is_refused_even_with_allow_stub(self):
        (self.tree.dirs["mt"] / "opengine-core.mt.js").unlink()
        with self.assertRaises(package.PackageError) as refusal:
            package.CopyModules(self.tree.dirs, self.out, allowStub=True)
        self.assertIn(f"{self.tree.dirs['mt'] / 'opengine-core.mt.js'} is missing", str(refusal.exception))

    def test_the_version_comes_from_the_version_file_and_the_release_tag(self):
        self.assertEqual(package.PackageVersion("v2026.10.0", "abc1234567", "2026.10.0"), "2026.10.0")
        self.assertEqual(package.PackageVersion("v2026.10.0-alpha.1", "abc1234567", "2026.10.0-alpha.1"),
                         "2026.10.0-alpha.1")
        self.assertEqual(package.PackageVersion(None, "abc1234567", "2026.10.0-alpha.4"),
                         "2026.10.0-alpha.4-dev.abc1234567")
        for tag in ("v12", "v2026.10.0-rc.1", "release-2026.10.0"):
            with self.assertRaises(package.PackageError):
                package.PackageVersion(tag, "abc1234567", "2026.10.0")

    def test_a_release_tag_that_differs_from_the_version_file_is_refused_naming_both(self):
        with self.assertRaises(package.PackageError) as refusal:
            package.PackageVersion("v2026.10.0-alpha.3", "abc1234567", "2026.10.0-alpha.4")
        self.assertIn("v2026.10.0-alpha.3", str(refusal.exception))
        self.assertIn("2026.10.0-alpha.4", str(refusal.exception))

    def test_a_version_argument_that_differs_from_the_version_file_is_refused_naming_both(self):
        with self.assertRaises(package.PackageError) as refusal:
            package.Build(self.tree.Args(version="2000.1.0-alpha.1"), self.out)
        self.assertIn("2000.1.0-alpha.1", str(refusal.exception))
        self.assertIn(kSourceVersion, str(refusal.exception))

    def test_the_repository_version_file_holds_a_release_version(self):
        self.assertTrue(package.kReleaseTag.match(f"v{package.SourceVersion(package.kRepoRoot / 'VERSION')}"))

    def test_a_prerelease_publishes_under_its_channel_never_latest(self):
        self.assertEqual(package.PrereleaseChannel("2026.10.0-alpha.1"), "alpha")
        self.assertEqual(package.PrereleaseChannel("2026.10.0-beta.2"), "beta")
        self.assertIsNone(package.PrereleaseChannel("2026.10.0"))
        self.out.mkdir()
        package.WritePackageJson(self.out, "2026.10.0-alpha.1")
        manifest = json.loads((self.out / "package.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["publishConfig"], {"tag": "alpha"})
        package.WritePackageJson(self.out, "2026.10.0")
        self.assertNotIn("publishConfig", json.loads((self.out / "package.json").read_text(encoding="utf-8")))

    def test_the_manifest_leads_to_the_site_the_source_and_the_issues(self):
        self.out.mkdir()
        package.WritePackageJson(self.out, "2026.10.0-alpha.1")
        manifest = json.loads((self.out / "package.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest.get("homepage"), "https://openengine.dev/")
        self.assertEqual(manifest.get("repository"),
                         {"type": "git", "url": "git+https://github.com/Game-Crafters-Guild/OpenEngine.git",
                          "directory": package.kLibraryDir.relative_to(package.kRepoRoot).as_posix()})
        self.assertEqual(manifest.get("bugs"), "https://github.com/Game-Crafters-Guild/OpenEngine/issues")
        self.assertIn("webgpu", manifest.get("keywords", []))


class DocumentLinkTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.out = Path(temp.name)
        for name in package.PackageFiles():
            (self.out / name).parent.mkdir(parents=True, exist_ok=True)
            (self.out / name).touch()
        for name in package.kDocuments:
            shutil.copy2(package.kLibraryDir / name, self.out / name)
        package.CopyExamples(self.out)

    def test_each_link_in_the_package_documents_opens_a_file_of_the_package(self):
        self.assertEqual(package.DocumentLinkProblems(self.out), [])

    def test_the_check_reports_a_link_to_a_file_outside_the_package_with_its_document(self):
        (self.out / "llms.txt").write_text("[guide](README.md)\n", encoding="utf-8")
        (self.out / "README.md").write_text(
            "[types](opengine.d.ts) [section](llms.txt#rules) [here](#rules) [site](https://openengine.dev/docs/) "
            "[examples](examples/) [source](ts/opengine.d.ts) [parent](../LICENSE)\n", encoding="utf-8")
        self.assertEqual(package.Check(self.out, Path(), allowStub=True, reportSizes=False),
                         ["README.md links ts/opengine.d.ts, which is not in the package",
                          "README.md links ../LICENSE, which is not in the package"])

    def test_each_package_document_maps_the_library_name_to_a_file_of_the_package(self):
        # A browser refuses the bare name that the examples import when the page has no import map for it.
        for name in package.kDocuments:
            with self.subTest(document=name):
                importMap = kImportMap.search((self.out / name).read_text(encoding="utf-8"))
                self.assertIsNotNone(importMap, f"{name} has no import map")
                target = json.loads(importMap[1])["imports"][package.kPackageName]
                self.assertTrue((self.out / target.rpartition("/")[2]).is_file(), target)


class PackPathTests(unittest.TestCase):
    # The archive refuses these paths (IsContainedRelativePath); the scripts get the refusal with its fix.
    def test_a_path_the_archive_refuses_fails_the_pack_with_the_fix(self):
        with tempfile.TemporaryDirectory() as scratch:
            for path in ("a/../b.txt", "a\\b.txt", "a/b:c.txt", "a/Con.txt", "a/file."):
                with self.subTest(path=path), self.assertRaisesRegex(content_archive.ContentArchiveError, "rename it"):
                    content_archive.Pack(ArchiveTool(), Path(scratch), [path], Path(scratch) / "pack.gepak")

    def test_a_contained_path_packs_and_lists(self):
        paths = ["Assets/a.txt", "a/b.c/d", "console.txt", "com10.bin", "LPT.txt", "a/.hidden", "coninx", "\u0130con"]
        with tempfile.TemporaryDirectory() as scratch:
            pack = Path(scratch) / "pack.gepak"
            WritePack(pack, {path: b"x" for path in paths})
            self.assertEqual(sorted(content_archive.Paths(ArchiveTool(), pack)), sorted(paths))

    def test_a_name_outside_ascii_lists_the_same_in_a_locale_that_is_not_utf8(self):
        # The tool prints UTF-8 whatever the locale; a child Python in a Latin-1 locale (macOS, Linux) or the ANSI code
        # page (Windows) reads its paths back. The names go back to this process as JSON escapes.
        paths = ["Café/名前.txt", "İcon"]
        with tempfile.TemporaryDirectory() as scratch:
            pack = Path(scratch) / "pack.gepak"
            WritePack(pack, {path: b"x" for path in paths})
            child = ("import json, sys; sys.path.insert(0, sys.argv[1]); import content_archive; "
                     "from pathlib import Path; print(json.dumps(content_archive.Paths(Path(sys.argv[2]), Path(sys.argv[3]))))")
            environment = {**os.environ, "LC_ALL": "en_US.ISO8859-1", "PYTHONUTF8": "0", "PYTHONCOERCECLOCALE": "0"}
            result = subprocess.run([sys.executable, "-c", child, str(Path(__file__).resolve().parent), str(ArchiveTool()),
                                     str(pack)], capture_output=True, text=True, env=environment)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(sorted(json.loads(result.stdout)), sorted(paths))

    def test_a_pack_into_the_folder_it_packs_leaves_out_its_own_archive(self):
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            (folder / "a.txt").write_bytes(b"a")
            (folder / "b").mkdir()
            (folder / "b" / "c.txt").write_bytes(b"c")
            pack = folder / "pack.gepak"
            for run in (1, 2):
                with self.subTest(run=run):
                    content_archive.Run(ArchiveTool(), "pack", folder, pack)
                    self.assertEqual(sorted(content_archive.Paths(ArchiveTool(), pack)), ["a.txt", "b/c.txt"])

    def test_a_pack_of_a_folder_past_the_path_limit_lists_its_files_and_leaves_out_its_own_archive(self):
        # The tool gets the plain paths; this process makes and removes the folder in the long-path form.
        with tempfile.TemporaryDirectory() as scratch:
            top = Path(scratch).resolve() / ("d" * 60)
            folder = top
            while len(str(folder)) <= 300:
                folder = folder / ("d" * 60)
            (LongPathForm(folder) / "b").mkdir(parents=True)
            (LongPathForm(folder) / "a.txt").write_bytes(b"a")
            (LongPathForm(folder) / "b" / "c.txt").write_bytes(b"c")
            pack = folder / "pack.gepak"
            try:
                for run in (1, 2):
                    with self.subTest(run=run):
                        content_archive.Run(ArchiveTool(), "pack", folder, pack)
                        self.assertEqual(sorted(content_archive.Paths(ArchiveTool(), pack)), ["a.txt", "b/c.txt"])
            finally:
                shutil.rmtree(LongPathForm(top))

    @unittest.skipUnless(sys.platform == "win32", "only Windows has an argument with no exact UTF-8 form "
                                                  "(an unpaired surrogate); elsewhere the tool takes the bytes as given")
    def test_an_argument_that_is_not_valid_utf16_is_refused_and_writes_nothing(self):
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            (folder / "a.txt").write_bytes(b"a")
            archive = folder / "pack\ud800.gepak"
            result = subprocess.run([str(ArchiveTool()), "pack", str(folder), str(archive)], capture_output=True,
                                    encoding="utf-8", errors="replace")
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn("argument 3 is not valid UTF-16 text", result.stderr)
            self.assertEqual(os.listdir(folder), ["a.txt"])


class EsbuildCommandTests(unittest.TestCase):
    # An install puts either the bundler's node script or its native program at node_modules/esbuild/bin/esbuild.
    def test_a_script_runs_through_node_and_a_native_program_runs_by_itself(self):
        with tempfile.TemporaryDirectory() as scratch:
            bundler = Path(scratch) / "esbuild"
            bundler.write_bytes(b"#!/usr/bin/env node\n")
            self.assertEqual(package.EsbuildCommand(bundler), ["node", str(bundler)])
            bundler.write_bytes(b"\xcf\xfa\xed\xfe\x0c\x00\x00\x01")
            self.assertEqual(package.EsbuildCommand(bundler), [str(bundler)])


if __name__ == "__main__":
    unittest.main()
