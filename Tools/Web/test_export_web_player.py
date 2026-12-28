#!/usr/bin/env python3
"""export_web_player.py stages the project content the engine lists and nothing else: a
project's C# and C++ sources and its Editor/ folders sit beside its assets, and only the
files the engine's content list names (StageWebExportContent) reach the web build. The
player template's notices reach every game, and a template without them is refused. An
output folder that holds files is refused and kept: the export deletes nothing it did not write.
The shader pack holds the engine's whole runtime program set, without the SPIR-V that a browser
never reads.

    python Tools/Web/test_export_web_player.py
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import export_web_player  # noqa: E402


def WriteFile(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


class ProjectContentTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="ge_web_export_content_"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.project = self.root / "project"
        for relative, text in {
            "game.config": "{}",
            "Assets/Scenes/Main.scene": "[scene name=\"Main\"]",
            "Assets/Textures/Rock.png": "PNGDATA",
            "Assets/Scripts/Player.cs": "class Player {}",
            "Assets/Scripts/Native/AI.cpp": "int Think();",
            "Assets/Editor/MyTool.cs": "class MyTool {}",
        }.items():
            WriteFile(self.project / relative, text)
        self.staging = self.root / "staging"
        self.staging.mkdir()
        self.contentList = self.root / "content.json"

    def WriteContentList(self, paths: list[str]) -> None:
        files = [{"source": str(self.project / path), "path": path} for path in paths]
        self.contentList.write_text(json.dumps({"files": files}))

    def testOnlyTheListedContentIsStaged(self):
        self.WriteContentList(["Assets/Scenes/Main.scene", "Assets/Textures/Rock.png"])
        export_web_player.CopyProjectContent(self.project, self.contentList, self.staging)
        self.assertEqual(export_web_player.StagedRelativePaths(self.staging),
                         ["Assets/Scenes/Main.scene", "Assets/Textures/Rock.png", "game.config"])

    def testTheAssetDatabaseIsInTheContentPackAndCookedShadersAreInTheShaderPack(self):
        for path in (".workspace/AssetDatabase.assetdb", ".workspace/.Cache/Shaders/aa/program.shaderpkg",
                     "Assets/Scenes/Main.scene", "Assets/Shaders/Lit.shaderpkg"):
            WriteFile(self.staging / path, "data")
        self.assertEqual(export_web_player.SplitStagedFiles(self.staging),
                         ([".workspace/AssetDatabase.assetdb", "Assets/Scenes/Main.scene"],
                          [".workspace/.Cache/Shaders/aa/program.shaderpkg", "Assets/Shaders/Lit.shaderpkg"]))

    def testAPathOutsideTheBuildIsRefused(self):
        outside = self.root / "outside.txt"
        forms = ["../outside.txt", "Assets/../../outside.txt", "Assets/..", outside.as_posix()]
        if os.name == "nt":
            # The host's own path rules: backslashes, drives, UNC shares and the drive root.
            drive, rest = os.path.splitdrive(str(outside))
            forms += ["..\\outside.txt", "Assets\\..\\..\\outside.txt", str(outside),
                      f"\\\\localhost\\{drive[0]}${rest}", "\\outside.txt", f"{drive}outside.txt"]
        for form in forms:
            with self.subTest(path=form):
                self.contentList.write_text(json.dumps(
                    {"files": [{"source": str(self.project / "Assets/Textures/Rock.png"), "path": form}]}))
                with self.assertRaisesRegex(export_web_player.ExportError, "outside the build"):
                    export_web_player.CopyProjectContent(self.project, self.contentList, self.staging)
                self.assertFalse(outside.exists())


class TemplateTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="ge_web_export_template_"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.template = self.root / "template"
        for name in ("WebPlayer.html", "WebPlayer.js", "WebPlayer.wasm"):
            WriteFile(self.template / name, name)
        self.out = self.root / "dist"
        self.out.mkdir()

    def testTheExportCopiesTheTemplateNoticesBesideTheGame(self):
        WriteFile(self.template / "THIRD_PARTY_NOTICES.md", "# Third-party notices")
        export_web_player.CopyTemplate(self.template, self.out)
        self.assertEqual((self.out / "THIRD_PARTY_NOTICES.md").read_text(), "# Third-party notices")

    def testATemplateWithoutNoticesIsRefusedNamingTheBuild(self):
        with self.assertRaisesRegex(export_web_player.ExportError,
                                    "THIRD_PARTY_NOTICES.md missing. Build the WebPlayer target"):
            export_web_player.CopyTemplate(self.template, self.out)
        self.assertEqual(list(self.out.iterdir()), [])


class OutputFolderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="ge_web_export_out_"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)

    def testAnOutputFolderThatHoldsFilesIsRefusedAndKept(self):
        out = self.root / "dist"
        WriteFile(out / "notes.txt", "mine")
        args = argparse.Namespace(out=out, material_cook=self.root / "tools" / "cook")
        with self.assertRaisesRegex(export_web_player.ExportError, "is not empty"):
            export_web_player.Export(args)
        self.assertEqual((out / "notes.txt").read_text(), "mine")


class ShaderPackTests(unittest.TestCase):
    """The tools at the process boundary are stubs; the steps between them are the export's own."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="ge_web_export_shaders_"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.packed = {}
        self.stripped = []
        cook = export_web_player.builtin_shader_cook
        for owner, name, stub in (
                (export_web_player.content_archive, "FindToolBeside", lambda _: Path("tool")),
                (export_web_player, "CopyEngineRuntimeAssets", lambda *_: None),
                (export_web_player, "CookMaterialVariants", self.CookMaterials),
                (export_web_player, "WritePack", self.WritePack),
                (export_web_player, "CopyTemplate", lambda *_: None),
                (cook, "CookBuiltinPackages", self.CookPackages),
                (cook, "CookStageShaders", self.CookStages),
                (cook, "FindShaderReflect", lambda _: Path("reflector")),
                (cook, "StripShaderPkgSpirv", lambda _, paths: self.stripped.extend(paths))):
            patch = mock.patch.object(owner, name, stub)
            patch.start()
            self.addCleanup(patch.stop)

    @staticmethod
    def CookPackages(_packages, _sources, out, **_):
        for name in export_web_player.builtin_shader_cook.kPackages:
            WriteFile(out / f"{name}.shaderpkg", name)
        return []

    @staticmethod
    def CookStages(_sources, out, **_):
        for name in export_web_player.builtin_shader_cook.kStageShaders:
            WriteFile(out / f"{name}.wgsl", name)
        return []

    @staticmethod
    def CookMaterials(_tool, _project, _sources, _shadercook, staging, _imported):
        WriteFile(staging / export_web_player.kVariantCacheDir / "material.shaderpkg", "material")

    def WritePack(self, _tool, _staging, _out, name, role, paths):
        self.packed[role] = paths
        return {"role": role, "file": name, "bytes": 0, "entries": len(paths), "fnv1a64": "0x0"}

    def testTheShaderPackHoldsEveryRuntimeProgramWithoutItsSpirv(self):
        WriteFile(self.root / "project/game.config", "{}")
        WriteFile(self.root / "content.json", json.dumps({"files": []}))
        export_web_player.Export(argparse.Namespace(
            out=self.root / "dist", project=self.root / "project", content_list=self.root / "content.json",
            game_config=None, material_cook=Path("cook"), engine_shaders=Path("shaders"), font=Path("font"),
            shaderpkg_dir=Path("packages"), shadercook=Path("shadercook"), imported_materials=None,
            template=Path("template")))
        cook = export_web_player.builtin_shader_cook
        directory = export_web_player.kShaderAssetDir
        programs = {f"{directory}/{name}.shaderpkg" for name in cook.kPackages}
        programs |= {f"{directory}/{name}.wgsl" for name in cook.kStageShaders}
        self.assertEqual(programs - set(self.packed["shaders"]), set())
        self.assertIn("TerrainGrass/terrain_grass_place.comp", cook.kStageShaders)
        # The material cook writes packages too, so the strip runs after it.
        self.assertEqual({path.name for path in self.stripped},
                         {f"{name}.shaderpkg" for name in (*cook.kPackages, "material")})


class MaterialCookTests(unittest.TestCase):
    """The cook gets the editor's folder of imported material sets."""

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix="ge_web_export_cook_"))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.commands = []
        realRun = export_web_player.subprocess.run
        self.addCleanup(setattr, export_web_player.subprocess, "run", realRun)
        export_web_player.subprocess.run = self.Record

    def Record(self, command, **_):
        self.commands.append(command)
        return argparse.Namespace(returncode=0, stdout="", stderr="")

    def Cook(self, importedMaterials):
        export_web_player.CookMaterialVariants(
            self.root / "cook", self.root / "project", self.root / "shaders",
            self.root / "shadercook.py", self.root / "staging", importedMaterials)
        return self.commands[-1]

    def testTheImportedMaterialSetsReachTheCook(self):
        sets = self.root / "imported-materials"
        command = self.Cook(sets)
        index = command.index("--imported-materials")
        self.assertEqual(command[index + 1], str(sets.resolve()))

    def testWithoutSetsTheCookGetsNoFolder(self):
        self.assertNotIn("--imported-materials", self.Cook(None))


if __name__ == "__main__":
    unittest.main()
