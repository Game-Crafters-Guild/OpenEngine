#!/usr/bin/env python3
"""Every built-in shader program ships in the web targets, or states why the web runs without it.

A package recipe of CMake is cooked for every web target (builtin_shader_cook.kPackages), is an
overlay that only the web editor cooks (kEditorPackages), or has its reason in kPackagesNotForWeb.
A probe of the native tests (kTestProbeSuffix) needs no row, and no code outside the tests loads one.
The same holds for each stage that C++ loads by its own name (kStageShaders, kEditorStageShaders,
kStagesNotForWeb). A new recipe without a decision fails here, at the gate, instead of as a pass
that draws nothing in a browser.

    python Tools/Web/test_builtin_shader_coverage.py
"""

from __future__ import annotations

import re
import subprocess
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import builtin_shader_cook as cook  # noqa: E402

kRecipeLists = ("*CMakeLists.txt", "*.cmake")
kPackageRecipe = re.compile(r"^[ \t]*_?ge_add_shaderpkg_\w+\(\s*(\w+)", re.MULTILINE)
# The folders whose code runs in every web target. The editor's own code is not one of them.
kRuntimeRoots = ("Engine", "Apps/Player", "Apps/WebLibrary", "Packages")
kCode = ("*.cpp", "*.h", "*.inl", "*.rendergraph")
kStageLiteral = r'"(Shaders/)?[A-Za-z0-9_]+\.(vert|frag|comp)\.spv"'
kGrassPrograms = cook.kRepoRoot / "Engine/Modules/TerrainGrass/Include/TerrainGrass/GrassComputePrograms.h"


def RecipesIn(text: str) -> set[str]:
    """The packages that the CMake text declares."""
    return set(kPackageRecipe.findall(text))


def PackageRecipes() -> set[str]:
    """Every package that CMake builds."""
    result = subprocess.run(["git", "-C", str(cook.kRepoRoot), "ls-files", "-z", "--", *kRecipeLists],
                            capture_output=True, text=True, encoding="utf-8", check=True)
    recipes: set[str] = set()
    for path in filter(None, result.stdout.split("\0")):
        recipes |= RecipesIn((cook.kRepoRoot / path).read_text(encoding="utf-8"))
    return recipes


def CodeLiterals(pattern: str, roots: tuple[str, ...]) -> set[str]:
    """The text of every match of an extended regular expression in tracked code outside tests."""
    paths = [f":(glob){root}/**/{name}" for root in roots for name in kCode]
    result = subprocess.run(
        ["git", "-C", str(cook.kRepoRoot), "grep", "-ohE", pattern, "--", *paths,
         ":(exclude,glob)**/Tests/**", ":(exclude,glob)**/*Tests.cpp"],
        capture_output=True, text=True, encoding="utf-8")
    if result.returncode not in (0, 1):
        raise subprocess.CalledProcessError(result.returncode, result.args, result.stdout, result.stderr)
    return set(result.stdout.splitlines())


def DecisionFailures(kind: str, programs: set[str], runtime: set[str], editor: set[str],
                     notForWeb: set[str]) -> list[str]:
    """One line for each program that has no decision or more than one, and for each decision about no program."""
    decided = runtime | editor | notForWeb
    failures = [f"{name}: a {kind} with no decision for the web: add it to a list in Tools/Web/builtin_shader_cook.py, "
                f"or to its not-for-web list with the reason the web runs without it"
                for name in sorted(programs - decided)]
    failures += [f"{name}: the web tables name a {kind} that does not exist" for name in sorted(decided - programs)]
    failures += [f"{name}: a {kind} in more than one web table"
                 for name in sorted((runtime & editor) | (runtime & notForWeb) | (editor & notForWeb))]
    return failures


class PackageCoverageTests(unittest.TestCase):
    def test_every_package_recipe_has_one_decision_for_the_web(self):
        recipes = {name for name in PackageRecipes() if not name.endswith(cook.kTestProbeSuffix)}
        failures = DecisionFailures("package recipe", recipes, set(cook.kPackages),
                                    set(cook.kEditorPackages), set(cook.kPackagesNotForWeb))
        self.assertEqual(failures, [], "\n" + "\n".join(failures))

    def test_a_recipe_is_read_and_a_comment_or_a_definition_is_not(self):
        text = ("function(_ge_add_shaderpkg_compute pkg_name cs_base)\n"
                "    # _ge_add_shaderpkg_compute(in_a_comment a.comp)\n"
                "    _ge_add_shaderpkg_compute(kernel kernel.comp)\n"
                "\t_ge_add_shaderpkg_graphics(\n        pass a.vert a.frag)\n")
        self.assertEqual(RecipesIn(text), {"kernel", "pass"})

    def test_each_broken_table_is_named(self):
        failures = DecisionFailures("package recipe", {"new", "kept"}, {"kept", "gone"}, {"kept"}, set())
        self.assertEqual([failure.split(":")[0] for failure in failures], ["new", "gone", "kept"])
        self.assertIn("no decision", failures[0])
        self.assertIn("does not exist", failures[1])
        self.assertIn("more than one", failures[2])

    def test_no_runtime_code_loads_a_package_of_the_editors_overlays(self):
        for name in cook.kEditorPackages:
            if name == "pixelperfect_upscale":
                continue  # an engine pass that only the editor's Game view creates
            with self.subTest(package=name):
                self.assertEqual(CodeLiterals(f'"Shaders/{name}\\.shaderpkg"', kRuntimeRoots), set())

    def test_only_tests_load_a_probe(self):
        probes = sorted(name for name in PackageRecipes() if name.endswith(cook.kTestProbeSuffix))
        self.assertNotEqual(probes, [])
        # The ocean and the terrain name a program without its folder and its ending.
        self.assertEqual(CodeLiterals(f'"(Shaders/)?({"|".join(probes)})(\\.shaderpkg)?"',
                                      (*kRuntimeRoots, "Apps/Editor")), set())

    def test_nothing_loads_a_package_whose_reason_is_that_nothing_loads_it(self):
        for name, reason in cook.kPackagesNotForWeb.items():
            if reason == cook.kNotLoaded:
                with self.subTest(package=name):
                    self.assertEqual(CodeLiterals(f'"Shaders/{name}\\.shaderpkg"', (*kRuntimeRoots, "Apps/Editor")),
                                     set())


class StageCoverageTests(unittest.TestCase):
    def test_every_stage_that_code_loads_by_name_has_one_decision_for_the_web(self):
        for roots, tables in ((kRuntimeRoots, (cook.kStageShaders, cook.kStagesNotForWeb)),
                              (("Apps/Editor",), (cook.kStageShaders, cook.kEditorStageShaders))):
            loaded = {literal.strip('"').removeprefix("Shaders/").removesuffix(".spv")
                      for literal in CodeLiterals(kStageLiteral, roots)}
            self.assertNotEqual(loaded, set(), roots)
            for name in sorted(loaded):
                with self.subTest(stage=name):
                    self.assertEqual(sum(name in table for table in tables), 1,
                                     "a stage that C++ loads needs one row in Tools/Web/builtin_shader_cook.py")

    def test_every_grass_program_ships(self):
        files = re.findall(r'"(\w+\.comp)"', kGrassPrograms.read_text(encoding="utf-8"))
        self.assertNotEqual(files, [])
        self.assertLessEqual({f"TerrainGrass/{name}" for name in files}, set(cook.kStageShaders))

    def test_every_terrain_kernel_ships(self):
        self.assertEqual({name for name in cook.kStageShaders if name.startswith("CBT/")},
                         {f"CBT/cbt_kernels_{index}.comp" for index in range(cook.CBTKernelCount())})


if __name__ == "__main__":
    unittest.main()
