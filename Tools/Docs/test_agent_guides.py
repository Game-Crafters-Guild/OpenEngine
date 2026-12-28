"""Tests the texts that tell an AI agent which engine system to use: the generated tables are up to date, and each name
that the table, the docs page, and the web package's guides write in a code span is in the code."""
import json
import re
import sys
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
kToolFolder = Path(__file__).resolve().parent
sys.path.insert(0, str(kToolFolder))

import generate_engine_systems as generator  # noqa: E402
from engine_names import EngineNames  # noqa: E402
from page_names import PageNames  # noqa: E402

kRoot = generator.kRoot
kGeneratedBlock = re.compile(rf"{re.escape(generator.kBlockBegin)}.*?{re.escape(generator.kBlockEnd)}", re.S)


def ReadText(name: str) -> str:
    return (kRoot / name).read_text(encoding="utf-8")


class AgentGuideTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.engine = EngineNames(kRoot)
        cls.page = PageNames(kRoot)

    def test_the_generated_texts_hold_the_table(self):
        self.assertEqual(generator.StaleTexts(kRoot), [], "run python Tools/Docs/generate_engine_systems.py")

    def test_the_table_is_the_first_section_of_llms_txt(self):
        self.assertNotIn("\n## ", ReadText("Apps/WebLibrary/llms.txt").partition(generator.kBlockBegin)[0])

    def test_each_name_in_the_table_is_in_the_code(self):
        table = json.loads(ReadText(generator.kTable))
        for row in (row for group in table["groups"] for row in group["rows"]):
            with self.subTest(need=row["need"]):
                self.assertEqual(self.engine.Unknown(f"{row['need']} {row['use']} {row['avoid']}"), [])
                self.assertEqual(self.page.Unknown(row["web"]["use"]), [])

    def test_each_name_in_the_docs_page_is_in_the_code(self):
        for line in ReadText(generator.kDocsPage).splitlines():
            self.assertEqual(self.engine.Unknown(line), [], line)

    def test_the_docs_page_names_each_component_that_a_script_cannot_add(self):
        # The page sends the reader to set_component for these, so that tool must know each of them.
        table = json.loads(ReadText(generator.kTable))
        named = {name for group in table["groups"] for row in group["rows"] for name in self.engine.ComponentsIn(row["use"])}
        unbound = named - self.engine.scriptTypes
        self.assertEqual(set(self.engine.ComponentsIn(self._Bullet("No C# type"))), unbound)
        self.assertEqual(unbound - self.engine.sceneSchemas, set())

    def test_a_new_scene_has_what_the_docs_page_says(self):
        scenes = sorted(kRoot.glob("Apps/Editor/ProjectTemplates/*/Assets/Scenes/*.scene"))
        self.assertTrue(scenes)
        components = self.engine.ComponentsIn(self._Bullet("New scenes"))
        self.assertTrue(components)
        for scene in scenes:
            text = scene.read_text(encoding="utf-8")
            self.assertEqual([name for name in components if f"\n{name}." not in text], [], scene.parts[-4])

    def _Bullet(self, title: str) -> str:
        bullets = [line for line in ReadText(generator.kDocsPage).splitlines() if line.startswith(f"- **{title}**")]
        self.assertEqual(len(bullets), 1, title)
        return bullets[0]

    def test_each_name_in_the_package_guides_is_in_the_declarations(self):
        for name in generator.kPackageTexts:
            with self.subTest(guide=name):
                self.assertEqual(self.page.Unknown(kGeneratedBlock.sub("", ReadText(name))), [])

    def test_an_engine_name_that_the_code_does_not_have_is_reported(self):
        for wrong in ("`Terrian`", "`Terrain` `HeigthScale`", "`Terrain.Foo`", "`TerrainNoiseEffect` `Rugged` `Craggy`",
                      "`PhysicsBody.weight`", "`Rugged`", "`Physics.RayCst`", "`create_terrian`", "`Spline::EvaluateAt`",
                      "`Materials/Water/Pond.material`"):
            with self.subTest(text=wrong):
                self.assertEqual(len(self.engine.Unknown(wrong)), 1)

    def test_a_page_name_that_the_declarations_do_not_have_is_reported(self):
        for wrong in ("`scene.dragons.create()`", "`scene.sky.timeofday`", "`model.bounds.min.w`", "`world.load`",
                      "`await world.load(url)`", "`dragonAt`", "`dragonAt(x, z)`", "`new DragonControls(camera)`",
                      "`Engine.create({ canvas, dragon: \"Red\" })`", "`scene.load(url, { dragon: true })`",
                      "`entity.set(Light, { timeOfDayHours: 1 })`", "`entity.set(Dragon, {})`", "`'dragon'`",
                      "`examples/none`"):
            with self.subTest(text=wrong):
                self.assertEqual(len(self.page.Unknown(wrong)), 1)
        self.assertEqual(self.page.Unknown("`new OrbitControls(camera)` `await scene.load(url, { onProgress })`"), [])


if __name__ == "__main__":
    unittest.main()
