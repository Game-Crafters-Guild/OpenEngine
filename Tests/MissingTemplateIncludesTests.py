#!/usr/bin/env python3
"""Tools/Scripts/find_missing_template_includes.py on a small build folder: an engine library, and one program for each way
in which an object gets a template. The macOS compiler makes the objects, so the test runs on macOS only."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "Tools/Scripts/find_missing_template_includes.py"

FILES = {
    "World.h": "namespace GameEngine { struct World { template <typename T> bool Has() const; bool IsEmpty() const; }; struct Name {}; }",
    "WorldTemplates.h": '#include "World.h"\ntemplate <typename T> bool GameEngine::World::Has() const { return sizeof(T) == 1u; }',
    "Engine.cpp": '#include "WorldTemplates.h"\nbool GameEngine::World::IsEmpty() const { return Has<Name>(); }',
    "Caller.cpp": '#include "World.h"\nbool Call(const GameEngine::World& world) { return world.Has<GameEngine::Name>() || world.IsEmpty(); }',
    "Includes.cpp": '#include "WorldTemplates.h"\nbool Ask(const GameEngine::World& world) { return world.Has<GameEngine::Name>(); }',
    "Explicit.cpp": '#include "WorldTemplates.h"\ntemplate bool GameEngine::World::Has<GameEngine::Name>() const;',
}
PROGRAMS = {
    "Alone": ["Caller"],
    "WithNeighbor": ["Caller", "Includes"],
    "WithInstantiation": ["Caller", "Explicit"],
    "Clean": ["Includes"],
    "NotBuilt": ["Caller", "Missing"],
    "WithLibrary": ["Includes"],
}


@unittest.skipUnless(sys.platform == "darwin", "the script reads the objects of a macOS build")
class MissingTemplateIncludesTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = tempfile.TemporaryDirectory(prefix="ge_template_includes_")
        cls.build = Path(cls.folder.name).resolve()
        for name, text in FILES.items():
            (cls.build / name).write_text(text + "\n", encoding="utf-8")
        units = [name for name in FILES if name.endswith(".cpp")]
        subprocess.run(["clang++", "-std=c++20", "-c", *units], cwd=cls.build, check=True)
        (cls.build / "lib").mkdir()
        subprocess.run(["clang++", "-dynamiclib", "Engine.o", "-o", "lib/libEngine.dylib"], cwd=cls.build, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.folder.cleanup()

    def run_on(self, *programs: str, more_outputs: str = "", libraries: str = "", rule: str = "CXX_EXECUTABLE_LINKER") -> subprocess.CompletedProcess:
        lines = [f"build {Path(name).stem}.o: CXX_COMPILER__Unit_DebugFast {self.build / name}" for name in FILES if name.endswith(".cpp")]
        lines.append("build lib/libCaller.a: CXX_STATIC_LIBRARY_LINKER__Caller_DebugFast Caller.o")
        for program in programs:
            parts = " ".join(f"{part}.o" for part in PROGRAMS[program])
            lines.append(f"build bin/{program}{more_outputs}: {rule}__{program}_DebugFast {parts} | {libraries} lib/libEngine.dylib || lib/libOther.a")
        (self.build / "build.ninja").write_text("\n".join(lines) + "\n", encoding="utf-8")
        return subprocess.run([sys.executable, "-I", str(SCRIPT), "--build", str(self.build)], capture_output=True, text=True)

    def test_a_template_that_only_the_engine_library_gives_fails(self):
        result = self.run_on("Alone", "Clean")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^FAILS .*Caller\.cpp: bool GameEngine::World::Has<GameEngine::Name>\(\) const \[Alone\]$")
        self.assertNotIn("IsEmpty", result.stdout)
        self.assertIn("Programs read: 2. Files that do not link on Windows: 1. Files that lean on another object: 0.", result.stdout)

    def test_a_program_with_a_step_after_the_link_is_read(self):
        result = self.run_on("Alone", more_outputs=" Tests/Alone_tests.cmake | ${cmake_ninja_workdir}Tests/Alone_tests.cmake")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("Programs read: 1.", result.stdout)

    def test_a_file_in_a_static_library_belongs_to_the_program(self):
        result = self.run_on("WithLibrary", libraries="lib/libCaller.a")
        self.assertRegex(result.stdout, r"(?m)^LEANS .*Caller\.cpp: .* \[WithLibrary\]$")

    def test_a_link_line_that_the_script_does_not_know_is_an_error(self):
        result = self.run_on("Alone", rule="CXX_BUNDLE_LINKER")
        self.assertEqual(result.returncode, 2)
        self.assertIn("build.ninja links bin/Alone in a way", result.stderr)

    def test_a_build_without_a_complete_program_is_no_success(self):
        result = self.run_on("NotBuilt")
        self.assertEqual(result.returncode, 2)
        self.assertIn("No program in", result.stderr)

    def test_a_template_that_a_neighbor_has_by_chance_leans(self):
        result = self.run_on("WithNeighbor")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stdout, r"(?m)^LEANS .*Caller\.cpp: .* \[WithNeighbor\]$")

    def test_an_explicit_instantiation_is_no_fault(self):
        result = self.run_on("WithInstantiation", "Clean")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotRegex(result.stdout, r"(?m)^(FAILS|LEANS)")

    def test_a_program_that_is_not_built_is_counted_and_not_judged(self):
        result = self.run_on("NotBuilt", "Clean")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Programs that are not built and were not read: 1.", result.stdout)

    def test_a_folder_without_a_build_is_refused(self):
        with tempfile.TemporaryDirectory(prefix="ge_no_build_") as empty:
            result = subprocess.run([sys.executable, "-I", str(SCRIPT), "--build", empty], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)
        self.assertIn("has no finished build", result.stderr)


if __name__ == "__main__":
    unittest.main()
