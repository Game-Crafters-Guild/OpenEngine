#!/usr/bin/env python3
"""Tools/Scripts/convert_project.py on projects of an older engine."""
import filecmp
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "Tools/Scripts/convert_project.py"
BLUEPRINTS = ROOT / "Tests/PrefabMigration"


sys.path.insert(0, str(SCRIPT.parent))
from project_conversion.fnv1a import fnv1a64  # noqa: E402
from project_conversion.project import NEW_FILE, OLD_FILE, Project  # noqa: E402


def run(project: Path, *flags: str, **environment: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, "-I", "-B", str(SCRIPT), *flags, str(project)], capture_output=True, text=True,
                          encoding="utf-8", env=os.environ | environment)


def tree(folder: Path) -> dict[str, bytes]:
    return {p.relative_to(folder).as_posix(): p.read_bytes() for p in sorted(folder.rglob("*")) if p.is_file()}


class ProjectTests(unittest.TestCase):
    def setUp(self):
        self.temp = Path(tempfile.mkdtemp(prefix="ge_project_conversion_"))
        self.project = self.temp / "project"

    def tearDown(self):
        shutil.rmtree(self.temp, ignore_errors=True)

    def write(self, files: dict[str, bytes]) -> None:
        for path, text in files.items():
            (self.project / path).parent.mkdir(parents=True, exist_ok=True)
            (self.project / path).write_bytes(text)


class BlueprintTests(ProjectTests):
    """The fixture holds every scene blueprint form that the loader read."""

    def setUp(self):
        super().setUp()
        shutil.copytree(BLUEPRINTS / "input", self.project)

    def test_converts_the_project_to_the_expected_files_and_a_second_run_changes_nothing(self):
        result = run(self.project)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("changed: Scenes/Lakeside.scene", result.stdout)
        self.assertIn("renamed: Blueprints/bp.blueprint -> Blueprints/bp.prefab", result.stdout)
        self.assertEqual(tree(self.project), tree(BLUEPRINTS / "expected"))

        again = run(self.project)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn("0 prefab(s) renamed, 0 file(s) changed.", again.stdout)

    def test_a_dry_run_writes_nothing(self):
        result = run(self.project, "--dry-run")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("would rename: Blueprints/bp.blueprint -> Blueprints/bp.prefab", result.stdout)
        self.assertEqual(tree(self.project), tree(BLUEPRINTS / "input"))

    def test_a_prefab_with_the_new_name_stops_the_conversion_before_the_first_file(self):
        self.write({"Blueprints/bp.prefab": b'[prefab version=1]\n[entity id="root"]\n'})
        before = tree(self.project)
        result = run(self.project)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Blueprints/bp.prefab already exists", result.stderr)
        self.assertEqual(tree(self.project), before)

    @unittest.skipIf(shutil.which("git") is None, "git is not on PATH")
    def test_refuses_a_work_tree_with_uncommitted_changes(self):
        subprocess.run(["git", "init", "-q", str(self.project)], check=True)
        result = run(self.project)
        self.assertEqual(result.returncode, 2)
        self.assertIn("uncommitted change(s). Commit or stash them", result.stderr)
        self.assertTrue(filecmp.cmp(self.project / "Blueprints/bp.blueprint", BLUEPRINTS / "input/Blueprints/bp.blueprint",
                                    shallow=False))
        with open(self.project / "Blueprints/bp.blueprint", "ab") as file:
            file.write(b"; [blueprint] in a comment\n")
        listed = run(self.project, "--dry-run")
        self.assertEqual(listed.returncode, 0, listed.stderr)
        self.assertIn("would rename: Blueprints/bp.blueprint -> Blueprints/bp.prefab", listed.stdout)
        self.assertRegex(listed.stdout, r"These still mention .*\n(  .*\n)*  Blueprints/bp\.blueprint:\d+\n")


GATE = b"the_big_wooden_gate_of_the_northern_wall"
DOOR = b"left_door_with_the_iron_handle"
GATE_PREFAB = b"""[prefab version=1]
[entity id="root"]
[entity id="%s" parent="root"]
""" % DOOR
# The name of the older engine for the path GATE.DOOR.
SHORT_DOOR = b"edf2b70ae05ea37d~" + DOOR


class PartNameTests(ProjectTests):
    def convert(self, before: dict[str, bytes], after: dict[str, bytes]) -> str:
        """Converts a project with the files `before`. Those of `after` change to that text, the others stay."""
        self.write(before)
        result = run(self.project)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(tree(self.project), before | after)
        again = run(self.project)
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn("0 file(s) changed.", again.stdout)
        self.assertEqual(tree(self.project), before | after)
        return result.stdout

    def test_a_parent_and_a_field_get_the_path_and_every_other_byte_stays(self):
        scene = (b'\xef\xbb\xbf[scene name="Gate" version=1]\r\n; "' + SHORT_DOOR + b'" stays in a comment\r\n'
                 b'[resource id="g"  path="Prefabs/Gate.prefab"]\r\n[prefab id="' + GATE + b'" source="g"]\r\n'
                 b"  " + DOOR + b'/NavigationAgent.Surface   = "%s"\r\n'
                 b'\r\n[entity id="bell" parent=%s]\r\n\tNavigationAgent.Surface = "%s"\r\n'
                 b'PatrolProbe.Stops = ["bell", "%s"]')
        path = GATE + b"." + DOOR
        self.convert({"Assets/Prefabs/Gate.prefab": GATE_PREFAB,
                      "Assets/Scenes/Gate.scene": scene % (SHORT_DOOR, SHORT_DOOR, SHORT_DOOR, SHORT_DOOR)},
                     {"Assets/Scenes/Gate.scene": scene % (path, path, path, path)})

    def test_a_part_of_a_nested_prefab_and_of_a_variant_gets_its_path(self):
        wing = (b'[prefab version=1]\n[resource id="gate" path="Gate.prefab"]\n[entity id="root"]\n'
                b'[entity id="plank" parent="%s"]\n[prefab id="' + GATE + b'" source="gate" parent="root"]\n')
        scene = (b'[scene name="Yard" version=1]\n[resource id="w" path="Prefabs/OldWing.prefab" guid=""]\n'
                 b'[prefab id="west" source="w"]\n[entity id="nail" parent="%s"]\n')
        path = GATE + b"." + DOOR
        self.convert({"Assets/Prefabs/Gate.prefab": GATE_PREFAB,
                      "Assets/Prefabs/Wing.prefab": wing % SHORT_DOOR,
                      "Assets/Prefabs/OldWing.prefab": b'[prefab version=1]\n[resource id="b" path="Prefabs/Wing.prefab"]\n'
                                                       b'[prefab id="root" source="b"]\n',
                      "Assets/Yard.scene": scene % b"cb8430f74d0e30d4~plank"},
                     {"Assets/Prefabs/Wing.prefab": wing % path, "Assets/Yard.scene": scene % (b"west." + path + b".plank")})

    def test_an_object_of_a_subscene_gets_its_path_and_the_two_forms_are_counted(self):
        wall = b"w" * 57 + b"\xc3\xa4_wall"  # the older engine never cut a UTF-8 character
        scene = (b'[scene name="Main" version=1]\n[resource id="v" path="Scenes/Village.scene"]\n[entity id="guard"]\n'
                 b'NavigationAgent.Surface = "%s"\nPatrolProbe.Stops = ["%s"]\n[subscene id="town" source="v"]\n')
        output = self.convert(
            {"Assets/Prefabs/Gate.prefab": GATE_PREFAB,
             "Assets/Common.scene": b'[scene name="Common" version=1]\n[resource id="g" path="Prefabs/Gate.prefab"]\n',
             "Assets/Scenes/Village.scene": b'[scene name="Village" version=1]\n[include path="../Common.scene"]\n'
                                            b'[entity id="' + wall + b'"]\n[prefab id="' + GATE + b'" source="g"]\n',
             "Assets/Main.scene": scene % ((b"town." + wall)[:62], b"b0be36e9e34bcf21~" + DOOR)},
            {"Assets/Main.scene": scene % (b"town." + wall, b"town." + GATE + b"." + DOOR)})
        self.assertIn("1 hashed name(s) and 1 name(s) cut at 63 characters become paths.", output)

    def test_the_hash_of_an_instance_in_a_subscene_was_cut_too(self):
        lamp = b"instance_of_the_lamp_that_stands_beside_the_old_bridge_road"
        scene = b'[scene name="Main" version=1]\n[resource id="v" path="Village.scene"]\n[entity id="guard"]\n' \
                b'NavigationAgent.Surface = "%s"\n[subscene id="town" source="v"]\n'
        self.convert({"Gate.prefab": GATE_PREFAB, "Main.scene": scene % (b"8608c1ad9014f381~" + lamp[:46]),
                      "Village.scene": b'[scene name="Village" version=1]\n[resource id="g" path="Gate.prefab"]\n'
                                       b'[prefab id="' + lamp + b'" source="g"]\n'},
                     {"Main.scene": scene % (b"town." + lamp)})

    def test_the_prefab_beside_the_scene_does_not_hide_the_one_of_the_same_name(self):
        scene = b'[scene name="Gate" version=1]\n[resource id="g" path="Gate.prefab"]\n[prefab id="' + GATE + \
                b'" source="g"]\n[entity id="bell" parent="%s"]\n'
        self.convert({"Assets/Gate.prefab": GATE_PREFAB,
                      "Assets/Scenes/Gate.prefab": b'[prefab version=1]\n[entity id="root"]\n',
                      "Assets/Scenes/Main.scene": scene % SHORT_DOOR},
                     {"Assets/Scenes/Main.scene": scene % (GATE + b"." + DOOR)})

    def test_an_asset_folder_can_have_the_name_of_a_build_folder(self):
        scene = b'[scene name="Gate" version=1]\n[resource id="g" path="Gate.prefab"]\n[prefab id="' + GATE + \
                b'" source="g"]\n[entity id="bell" parent="%s"]\n'
        self.convert({"Assets/Gate.prefab": GATE_PREFAB, "Assets/build/Main.scene": scene % SHORT_DOOR,
                      "build/Main.scene": scene % SHORT_DOOR},
                     {"Assets/build/Main.scene": scene % (GATE + b"." + DOOR)})

    def test_a_part_of_the_prefab_of_a_package_gets_its_path_and_the_package_stays(self):
        scene = b'[scene name="Main" version=1]\n[resource id="w" path="Prefabs/Wing.prefab"]\n[prefab id="west" ' \
                b'source="w"]\n[entity id="guard"]\nNavigationAgent.Surface = "%s"\n'
        wing = b'[prefab version=1]\n[resource id="g" path="Packs/Gate.prefab"]\n[entity id="root"]\n[prefab id="' + \
               GATE + b'" source="g" parent="root"]\n'
        gate = {"Assets/Packs/Gate.prefab": GATE_PREFAB}
        project = {"Assets/Prefabs/Wing.prefab": wing, "Assets/Main.scene": scene % (b"7fe6236cf8d06d82~" + DOOR)}
        converted = project | {"Assets/Main.scene": scene % (b"west." + GATE + b"." + DOOR)}
        pin = b'{"packages": {"@walls/gates.pack": {"spec": "git+https://example.com/gates.git#v2", "version": "2.0.0", ' \
              b'"commit": "0123456789abcdef0123456789abcdef01234567"}}}'
        manifest = b'{"dependencies": {"@walls/gates.pack": "%s"}}'
        places = {
            "a folder": ("shared", b"file:../../shared", {}),
            "git": ("cache/walls-gates-pack@2.0.0-0123456789ab", b"git+https://example.com/gates.git#v2",
                    {"Packages/packages-lock.json": pin}),
        }
        for name, (folder, spec, more) in places.items():
            with self.subTest(package=name):
                shutil.rmtree(self.temp, ignore_errors=True)
                files = {f"../{folder}/{path}": text for path, text in gate.items()}
                declared = {"Packages/manifest.json": manifest % spec} | more
                self.write(project | declared | files)
                result = run(self.project, GE_PACKAGE_CACHE_DIR=str(self.temp / "cache"))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(tree(self.project), converted | declared)
                self.assertEqual(tree(self.temp / folder), gate)

        self.write(project | {"Packages/manifest.json": b"{}"})
        missing = run(self.project)
        self.assertEqual(missing.returncode, 1)
        self.assertIn(f'Assets/Main.scene:5: "7fe6236cf8d06d82~{DOOR.decode()}" names no part that the script found, and the '
                      "scene has a prefab outside this folder: Packs/Gate.prefab. Run the script with --packages",
                      missing.stderr)
        self.assertEqual(tree(self.project)["Assets/Main.scene"], project["Assets/Main.scene"])
        named = run(self.project, "--packages", str(self.temp / "cache"))
        self.assertEqual(named.returncode, 0, named.stderr)
        self.assertEqual(tree(self.project)["Assets/Main.scene"], converted["Assets/Main.scene"])

    def test_the_guid_finds_a_prefab_that_moved(self):
        scene = (b'[scene name="Gate" version=1]\n[resource id="g" path="Old/Gate.prefab" '
                 b'guid="954FD91D-6a21-4357-90e8-d95717bb1e72"]\n[prefab id="' + GATE + b'" source="g"]\n'
                 b'[entity id="bell" parent="%s"]\n')
        self.convert({"Assets/New/Portal.prefab": GATE_PREFAB, "Assets/Gate.scene": scene % SHORT_DOOR,
                      "AssetDatabase.assetdb": b'# comment\n{"format":"assetdb","version":2}\n{"guid":'
                                               b'"954fd91d-6a21-4357-90e8-d95717bb1e72","path":"new/portal.prefab"}\n'},
                     {"Assets/Gate.scene": scene % (GATE + b"." + DOOR)})

    def test_a_field_that_names_no_object_stays_and_is_listed(self):
        for name in (SHORT_DOOR, b"town." + SHORT_DOOR, SHORT_DOOR + b".lid"):
            with self.subTest(name=name):
                before = {"Main.scene": b'[scene name="Main" version=1]\n[entity id="guard"]\nNavigationAgent.Surface = "' +
                                        name + b'"\n'}
                self.assertIn(f'Main.scene:3: "{name.decode()}" names no object of this scene.', self.convert(before, {}))

    def test_a_scene_that_holds_itself_ends_the_conversion_of_no_other_one(self):
        self.convert({"Main.scene": b'[scene name="Main" version=1]\n[resource id="v" path="Main.scene"]\n[entity '
                                    b'id="guard"]\nNavigationAgent.Surface = "town.' + b"w" * 58 +
                                    b'"\n[subscene id="town" source="v"]\n'}, {})

    def test_a_parent_that_no_part_has_stops_the_conversion_before_the_first_file(self):
        scene = b'[scene name="Main" version=1]\n[resource id="g" path="Gate.prefab"]\n[prefab id="%s" source="g"]\n' \
                b'[entity id="bell" parent="%s"]\n'
        files = {"Gate.prefab": GATE_PREFAB, "Good.scene": scene % (GATE, SHORT_DOOR), "Lost.scene": scene % (b"g", SHORT_DOOR),
                 "NoPrefab.scene": scene.replace(b"Gate.prefab", b"Packed/Gate.prefab") % (GATE, SHORT_DOOR)}
        self.write(files)
        result = run(self.project)
        self.assertEqual(result.returncode, 1)
        self.assertIn(f'Lost.scene:4: the parent "{SHORT_DOOR.decode()}" of "bell" names no part: a prefab does not have it '
                      "any more. Write another parent.", result.stderr)
        self.assertRegex(result.stderr, r"NoPrefab\.scene:4: .* has a prefab outside this folder: Packed/Gate\.prefab\.")
        self.assertNotIn("Good.scene", result.stderr)
        self.assertEqual(tree(self.project), files)

    def test_a_name_of_two_parts_is_left_to_a_person(self):
        """The engine found these two paths with one hash (SceneIO.TwoPathsWithOneHashedTagAreRefused on the older engine)."""
        pad = b"p" * 40
        lamps = (b"1b1a48d118660cee", b"7c20ac7af06f69d5")
        self.write({"Lamp.prefab": b'[prefab version=1]\n[entity id="root"]\n[entity id="lamp" parent="root"]\n',
                    "Hall.prefab": b'[prefab version=1]\n[resource id="lamp" path="Lamp.prefab"]\n[entity id="root"]\n'
                                   b'[entity id="' + pad + b'" parent="root"]\n' +
                                   b"".join(b'[prefab id="%s" source="lamp" parent="%s"]\n' % (id, pad) for id in lamps),
                    "Main.scene": b'[scene name="Main" version=1]\n[resource id="h" path="Hall.prefab"]\n[prefab id="inst" '
                                  b'source="h"]\n[entity id="moth" parent="7565c327312824db~lamp"]\n'})
        result = run(self.project)
        self.assertEqual(result.returncode, 1)
        self.assertIn("is the short name of more than one object: " +
                      ", ".join(f'"inst.{pad.decode()}.{id.decode()}.lamp"' for id in lamps) + ". Write one of them.",
                      result.stderr)

    def test_a_start_of_two_objects_is_left_to_a_person(self):
        self.write({"Village.scene": b'[scene name="Village" version=1]\n[entity id="%s_a"]\n[entity id="%s_b"]\n' %
                                     (b"w" * 60, b"w" * 60),
                    "Main.scene": b'[scene name="Main" version=1]\n[resource id="v" path="Village.scene"]\n[entity '
                                  b'id="guard"]\nNavigationAgent.Surface = "town.' + b"w" * 58 +
                                  b'"\n[subscene id="town" source="v"]\n'})
        result = run(self.project)
        self.assertEqual(result.returncode, 1)
        self.assertRegex(result.stderr, r'Main\.scene:4: .* more than one object: "town\.w+_a", "town\.w+_b"\.')

    @unittest.skipIf(hasattr(os, "geteuid") and os.geteuid() == 0, "root writes a read-only file")
    def test_a_file_that_cannot_be_written_leaves_every_file_as_it_was(self):
        scene = b'[scene name="Main" version=1]\n[resource id="g" path="Gate.prefab"]\n[prefab id="' + GATE + \
                b'" source="g"]\n[entity id="bell" parent="' + SHORT_DOOR + b'"]\n'
        files = {"Gate.prefab": GATE_PREFAB, "A.scene": scene, "B.scene": scene}
        self.write(files)
        (self.project / "B.scene").chmod(stat.S_IREAD)
        try:
            result = run(self.project)
            self.assertEqual(result.returncode, 1)
            self.assertIn("B.scene cannot be written", result.stderr)
            self.assertEqual(tree(self.project), files)
        finally:
            (self.project / "B.scene").chmod(stat.S_IREAD | stat.S_IWRITE)


ISLAND = b"""[scene name="Island" version=1]
[resource id="palm" path="Prefabs/Palm.prefab"]

[entity id="sea"]
OceanSurface.enabled = true
%s
[entity id="ground"]
TerrainGrass.bladeHeight = 0.4

[prefab id="palm_1" source="palm"]
Transform.position = (4, 0, 2)
"""
PALM = b'[prefab version=1]\n[entity id="palm"]\nEZTree.seed = 7\n'
VIEW = b"""
[editor_camera]
fov = 60
"""
WIND = b"""
[entity id="wind"]
Name.value = "Wind"
Transform.position = (0, 0, 0)
WindVolume.isGlobal = true
WindVolume.direction = (%s)
WindVolume.speed = %s
WindVolume.turbulence = %s
WindVolume.gustFrequency = %s
WindVolume.gustScale = %s
WindVolume.gustSeed = 3
"""
SCENE = b'[scene name="S" version=1]\n'
OF_SEA, OF_GRASS = b"0.8660254, 0, 0.5", b"-0.8011436, 0, -0.5984721"


class WindTests(ProjectTests):
    """The older engine gave the sea, the grass and the trees a wind each, without a line in the scene."""

    def convert(self, files: dict[str, bytes], *flags: str) -> list[str]:
        """The lines of the report about a wind."""
        self.write(files)
        result = run(self.project, *flags)
        self.assertEqual(result.returncode, 0, result.stderr)
        return [line for line in result.stdout.splitlines() if "wind" in line.lower()]

    def assert_added(self, files: dict[str, bytes], wind: bytes, *report: str) -> None:
        """The first of `files` gets the text `wind` in front of its view, the others stay, and a second run changes nothing."""
        path = next(iter(files))
        self.assertEqual(self.convert({**files, path: files[path] + VIEW}, "--add-wind"), list(report))
        self.assertEqual(tree(self.project), {**files, path: files[path] + wind + VIEW})
        self.assertEqual(self.convert({}, "--add-wind"), [])

    def test_a_scene_without_a_wind_is_listed_and_stays(self):
        files = {"Assets/Island.scene": ISLAND % b"", "Assets/Prefabs/Palm.prefab": PALM}
        self.assertEqual(self.convert(files), [
            "Assets/Island.scene has no Wind Volume that sets its whole wind, so the wind of its sea, its grass and its trees "
            "is gone. Run the script with --add-wind, or add a Wind Volume by hand. See docs/scripting/scene-wind.mdx."])
        self.assertEqual(tree(self.project), files)

    def test_the_scene_gets_the_wind_of_its_sea_and_the_gusts_of_its_grass(self):
        self.assert_added(
            {"Assets/Island.scene": ISLAND % b"", "Assets/Prefabs/Palm.prefab": PALM},
            WIND % (OF_SEA, b"8", b"0.359322", b"1.125", b"20"),
            'Assets/Island.scene gets the object "wind" with the wind of its sea: 8 m/s toward 30 degrees. Before, its grass '
            "had 8 m/s toward 217 degrees and its trees had 8 m/s toward 45 degrees in the axes of each tree.")

    def test_the_renderer_of_the_sea_comes_before_its_spectrum(self):
        sea = b"OceanRenderer.GlobalWindSpeed = 16\nOceanRenderer.GlobalWindDirection = 90\nOceanWaveSpectrum.WindSpeed = 3\n"
        self.write({"Assets/Prefabs/Palm.prefab": PALM})
        self.convert({"Assets/Island.scene": ISLAND % sea}, "--add-wind")
        text = tree(self.project)["Assets/Island.scene"]
        self.assertIn(b"WindVolume.speed = 16\n", text)
        self.assertIn(b"WindVolume.gustFrequency = 0.5625\n", text)  # the gusts of the grass still pass with 18 m/s

    def test_a_sea_without_a_renderer_has_the_wind_of_its_spectrum(self):
        scene = b'[scene name="S" version=1]\r\n[entity id="wind"]\r\nOceanSurface.enabled = true\r\n' \
                b"OceanWaveSpectrum.WindSpeed = 12\r\nOceanWaveSpectrum.WindDirectionDegrees = 180"
        self.convert({"S.scene": scene}, "--add-wind")
        wind = (WIND % (b"-1, 0, 0", b"12", b"0.35", b"0.5", b"70")).replace(b'"wind"', b'"wind_2"')
        self.assertEqual(tree(self.project), {"S.scene": scene + b"\r\n" + wind.rstrip(b"\n").replace(b"\n", b"\r\n")})

    def test_a_calm_sea_stays_calm_and_the_plants_beside_it_are_named(self):
        calm = b"OceanRenderer.GlobalWindSpeed = 0\n"
        files = {"Assets/Island.scene": ISLAND % calm, "Assets/Prefabs/Palm.prefab": PALM,
                 "Assets/Pond.scene": b'[scene name="P" version=1]\n[entity id="pond"]\nOceanSurface.enabled = true\n' + calm}
        self.assertEqual(self.convert(files, "--add-wind"), [
            "Assets/Island.scene has no Wind Volume that sets its whole wind, so the wind of its grass and its trees is gone. "
            "Its sea was calm, so the script adds no wind to the scene. Put a Wind Volume with Global off and the speed 8 where "
            "the air moves: the sea does not read it. See docs/scripting/scene-wind.mdx."])
        self.assertEqual(tree(self.project), files)

    def test_only_the_scene_that_holds_the_others_gets_the_wind(self):
        lawn = b'[scene name="Lawn" version=1]\n[entity id="ground"]\nTerrainGrass.windDirection = 0\n'
        self.assert_added(
            {"Main.scene": b'[scene name="M" version=1]\n[resource id="lawn" path="Lawn.scene"]\n'
                           b'[subscene id="lawn" source="lawn"]\n', "Lawn.scene": lawn,
             ".Editor/Backups/Lawn.scene": lawn},
            WIND % (b"1, 0, 0", b"8", b"0.359322", b"1.125", b"20"),
            'Main.scene gets the object "wind" with the wind of its grass: 8 m/s toward 0 degrees.')

    def test_a_scene_whose_wind_volume_sets_the_whole_wind_is_not_listed(self):
        volume = b"WindVolume.isGlobal = true\nWindVolume.gustSeed = 3\n%s"
        prefab = {"Assets/Prefabs/Palm.prefab": PALM}
        self.assertEqual(self.convert({"Assets/Island.scene": ISLAND % (volume % b""), **prefab}, "--add-wind"), [])
        self.convert({"Assets/Island.scene": ISLAND % (volume % b"WindVolume.weight = 0.5\nWindVolume.priority = -2\n")},
                     "--add-wind")
        self.assertIn(b"WindVolume.isGlobal = true\nWindVolume.priority = -3\n", tree(self.project)["Assets/Island.scene"])

    def test_a_scene_with_the_name_of_a_held_one_in_another_folder_is_listed(self):
        lawn = SCENE + b'[entity id="ground"]\nTerrainGrass.windDirection = 0\n'
        main = SCENE + b'[resource id="lawn" path="Scenes/Lawn.scene"]\n[subscene id="lawn" source="lawn"]\n'
        report = self.convert({"Assets/Main.scene": main, "Assets/Scenes/Lawn.scene": lawn,
                               "Assets/Samples/Bay/Scenes/Lawn.scene": lawn})
        self.assertEqual([line.split()[0] for line in report], ["Assets/Main.scene", "Assets/Samples/Bay/Scenes/Lawn.scene"])

    def test_a_wind_volume_of_the_older_engine_is_listed_with_its_speed(self):
        sea, grass = b"OceanSurface.enabled = true\n", b"TerrainGrass.windSeed = 3\n"
        whole = b"WindVolume.isGlobal = true\n"
        advice = "S.scene: set the speed of its Wind Volume{} in the Inspector. An older engine counted it in parts of the " \
                 "usual bend, and 1 is 8 m/s today.{} See docs/scripting/scene-wind.mdx."
        its_sea = " Its sea reads a global volume now, and had 8 m/s toward 30 degrees before."
        for lines, expected in (
                (sea + grass + whole, advice.format(' "air" (1)', its_sea)),
                (sea + whole + b"WindVolume.speed = 8\n", None),
                (sea + whole + b"WindVolume.gustSeed = 3\n", None),  # a line that only this engine writes
                (sea + b"WindVolume.speed = 2\n", None),  # a local volume moves no sea
                (grass + b"WindVolume.speed = 2\n", advice.format(' "air" (2)', "")),
                (sea + b"OceanRenderer.GlobalWindSpeed = 0\n" + whole, advice.format(
                    ' "air" (1)', " Its sea reads a global volume now, and was calm before: switch Global off to keep it so."))):
            with self.subTest(lines=lines):
                report = self.convert({"S.scene": SCENE + b'[entity id="air"]\n' + lines}, "--add-wind")
                self.assertEqual([line for line in report if "Inspector" in line], [expected] if expected else [])

    def test_a_component_that_is_switched_off_had_no_wind(self):
        off = b"OceanRenderer.GlobalWindSpeed = 20\nOceanRenderer.enabled = false\nOceanWaveSpectrum.WindSpeed = 3\n"
        self.write({"Assets/Prefabs/Palm.prefab": PALM})
        self.assertIn("the wind of its sea: 3 m/s", self.convert({"Assets/Island.scene": ISLAND % off}, "--add-wind")[0])
        for lines in (b"EZTree.enabled = false\n", b"SceneWind.Speed = 6\nSceneWind.enabled = false\n"):
            with self.subTest(lines=lines):
                self.assertEqual(self.convert({"Assets/Island.scene": SCENE + b'[entity id="a"]\n' + lines}), [])

    def test_a_negative_speed_is_a_calm_sea(self):
        sea = SCENE + b'[entity id="sea"]\nOceanSurface.enabled = true\nOceanRenderer.GlobalWindSpeed = -3\n'
        self.assertEqual(self.convert({"S.scene": sea}, "--add-wind"), [])

    def test_the_lines_of_an_instance_give_and_take_a_wind(self):
        scene = SCENE + b'[resource id="grove" path="Grove.prefab"]\n[prefab id="grove" source="grove"]\n'
        grove = b'[prefab version=1]\n[entity id="grove"]\nName.value = "Grove"\n' \
                b'[entity id="oak" parent="grove"]\nEZTree.seed = 7\n'
        for line, whose in ((b"", "the wind of its trees is gone"),
                            (b"+oak/TerrainGrass\n", "the wind of its grass and its trees is gone"),
                            (b"-oak/EZTree\n", None), (b"-entity oak\n", None), (b"oak/EZTree.wind.enabled = false\n", None)):
            with self.subTest(line=line):
                report = self.convert({"S.scene": scene + line, "Grove.prefab": grove})
                self.assertEqual(len(report), 1 if whose else 0)
                self.assertIn(whose or "", "".join(report))

    def test_a_scene_wind_keeps_its_layers(self):
        self.assert_added(
            {"Assets/Hill.scene": b'[scene name="Hill" version=1]\n[entity id="air"]\nSceneWind.Speed = 6\n'
                                  b"SceneWind.LayerCount = 1\nSceneWind.Layers0.BlowsToward = 60\n"},
            WIND % (OF_SEA, b"6", b"0.35", b"0.5", b"70") + b"WindVolume.layerCount = 1\nWindVolume.layers0.blowsToward = 60\n",
            'Assets/Hill.scene gets the object "wind" with the wind of its SceneWind: 6 m/s toward 30 degrees. Delete the '
            "lines of SceneWind: this engine does not know it.")

    def test_the_wind_of_an_ocean_preset_counts_where_the_scene_does_not_keep_its_own(self):
        kept = b"%d" % fnv1a64(b"Renderer.GlobalWindDirection")
        sea = b'OceanRenderer.GlobalWindDirection = 0\nOceanPresetBinding.Preset = [path="Ocean/Bay.oceanpreset" guid=""]\n' \
              b"OceanPresetBinding.Overrides0.FieldIdentifier = " + kept + b"\n"
        report = self.convert({
            "Assets/Island.scene": ISLAND % sea, "Assets/Prefabs/Palm.prefab": PALM,
            "Assets/Ocean/Bay.oceanpreset": b'{"FormatVersion": 1, "Values": {"Renderer.GlobalWindSpeed": 5.5, '
                                            b'"Renderer.GlobalWindDirection": 90}}'}, "--add-wind")
        self.assertIn("with the wind of its sea: 5.5 m/s toward 0 degrees.", report[0])

    def test_trees_alone_give_their_own_wind(self):
        tree_with = b'[scene name="T" version=1]\n[entity id="oak"]\nEZTree.wind.strength = (0, 0, 0.25)\n'
        self.assert_added({"T.scene": tree_with}, WIND % (b"0, 0, 1", b"2.8284271", b"0.35", b"0.5", b"70"),
                          'T.scene gets the object "wind" with the wind of its trees: 2.83 m/s toward 90 degrees in the axes of '
                          "each tree.")


class WriteTests(ProjectTests):
    """The files change together, or each keeps its old text."""

    def setUp(self):
        super().setUp()
        self.old = {f"{letter}.scene": b"old " + letter.encode() for letter in "ABC"} | {"D.blueprint": b"old D"}
        self.write(self.old)
        self.converted = Project(self.project)
        for path in self.old:
            self.converted.texts[path] = b"new " + path.encode()
        self.converted.rename("D.blueprint", "D.prefab")

    def write_until(self, error: BaseException, also_fails: str = "") -> list[str]:
        """Writes the files. The step that puts the third new file in its place fails, and the undo of `also_fails`."""
        replace = os.replace

        def failing(source, target):
            if source.name == "C.scene" + NEW_FILE:
                raise error
            if source.name == also_fails + OLD_FILE:
                raise OSError(28, "No space left on device")
            replace(source, target)

        with mock.patch("os.replace", failing):
            return self.converted.write()

    def test_all_files_get_their_new_text_and_nothing_stays_beside_them(self):
        self.assertEqual(self.converted.write(), [])
        self.assertEqual(tree(self.project), {f"{letter}.scene": f"new {letter}.scene".encode() for letter in "ABC"} |
                         {"D.prefab": b"new D.blueprint"})

    def test_a_failure_or_a_stop_between_two_files_gives_each_its_old_text(self):
        for error, reason in ((OSError(28, "No space left on device"), "C.scene cannot be written: No space left on device"),
                              (KeyboardInterrupt(), "The script was stopped")):
            with self.subTest(reason=reason):
                self.assertEqual(self.write_until(error), [reason])
                self.assertEqual(tree(self.project), self.old)

    def test_a_file_that_does_not_get_its_old_text_back_is_named_with_the_copy_of_it(self):
        problems = self.write_until(KeyboardInterrupt(), also_fails="A.scene")
        self.assertEqual(problems[1:], ["A.scene did not get its old text back. It is in A.scene" + OLD_FILE])
        self.assertEqual(tree(self.project), self.old | {"A.scene": b"new A.scene", "A.scene" + OLD_FILE: b"old A"})

    def test_a_new_file_that_the_undo_cannot_delete_is_named_and_the_old_one_has_its_text(self):
        def in_use(function, name):
            def failing(path, *args, **kwargs):
                if Path(path).name == name:
                    raise PermissionError(13, "Permission denied")
                function(path, *args, **kwargs)
            return failing

        with mock.patch("os.remove", in_use(os.remove, "D.blueprint")), \
                mock.patch("os.unlink", in_use(os.unlink, "D.prefab")):
            problems = self.converted.write()
        self.assertEqual(problems, ["D.blueprint cannot be written: Permission denied",
                                    "D.prefab is new and cannot be deleted: Permission denied. Delete it: D.blueprint has "
                                    "its old text"])
        self.assertEqual(tree(self.project), self.old | {"D.prefab": b"new D.blueprint"})

    def test_a_process_that_dies_between_two_files_leaves_every_old_text_and_the_next_run_names_it(self):
        with self.assertRaises(SystemExit):
            self.write_until(SystemExit())
        files = tree(self.project)
        self.assertEqual({path: files[path + OLD_FILE] for path in self.old}, self.old)
        self.assertTrue(all(files.values()))
        for in_work_tree in (False, True):
            with self.subTest(in_work_tree=in_work_tree):
                if in_work_tree:
                    if shutil.which("git") is None:
                        self.skipTest("git is not on PATH")
                    subprocess.run(["git", "init", "-q", str(self.project)], check=True)
                result = run(self.project)
                self.assertEqual(result.returncode, 1)
                self.assertIn("A.scene" + OLD_FILE + " is the old text of a file from a run that did not end.",
                              result.stderr)

    def test_a_file_that_an_editor_saved_after_the_read_keeps_the_save(self):
        (self.project / "B.scene").write_bytes(b"saved")
        self.assertRegex(self.converted.write()[0], "B.scene cannot be written: another program changed it")
        self.assertEqual(tree(self.project), self.old | {"B.scene": b"saved"})


if __name__ == "__main__":
    unittest.main()
