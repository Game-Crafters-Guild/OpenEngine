"""The wind of the scenes that an older engine wrote.

The sea, the grass, the trees and the scripts had a wind each, also in a scene without a line about it. This engine has one
wind, a global Wind Volume, so all of them stand still in such a scene. The report names it. With --add-wind it gets the wind
of its sea, else of its SceneWind, else of its grass, else of its trees.
"""

from __future__ import annotations

import itertools
import json
import math
import re
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import PurePosixPath

from project_conversion.fnv1a import fnv1a64
from project_conversion.project import Project
from project_conversion.project_files import ProjectFiles, as_text, join
from project_conversion.scene_text import Line, field_line, line_break, line_end, lines, part_change, section, sections

SCENE_EXTENSION = ".scene"
EDITOR_FOLDER = ".Editor"  # its scenes are backups, and the time of one says whether a save replaced it
OBJECTS = ("entity", "prefab", "subscene")
READ = {"oceansurface", "oceanrenderer", "oceanwavespectrum", "oceanpresetbinding", "scenewind", "terraingrass", "eztree",
        "windvolume"}
SEA, SCENE_WIND, GRASS, TREES = "sea", "SceneWind", "grass", "trees"
LOSER = {SEA: "its sea", SCENE_WIND: "its scripts", GRASS: "its grass", TREES: "its trees"}
NEW_READER = {SEA: "Its sea reads", SCENE_WIND: "Its scripts read"}  # the older engine gave them no wind of a Wind Volume
PAGE = "See docs/scripting/scene-wind.mdx."
NUMBER = re.compile(rb"[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")
LAYER_FIELDS = {"layercount": "layerCount", "height": "height", "blowstoward": "blowsToward", "speed": "speed"}

Values = dict[str, bytes]  # the value of each field that has a line, by its name in lower case
Parts = dict[bytes, dict[str, Values]]  # the components of READ that each part of a scene has


@dataclass(frozen=True)
class Gusts:
    gustiness: float = 0.35
    size: float = 70.0  # meters
    travel: float | None = None  # the speed of the pattern in meters per second; None for that of the wind
    seed: float = 3.0


@dataclass(frozen=True)
class Wind:
    whose: str
    speed: float  # meters per second
    toward: float  # degrees: 0 is +X, 90 is +Z
    gusts: Gusts | None = None
    layers: tuple[str, ...] = ()  # lines of a SceneWind that a Wind Volume has too

    def __str__(self) -> str:
        axes = " in the axes of each tree" if self.whose == TREES else ""
        return f"{self.speed:.3g} m/s toward {round(self.toward) % 360} degrees{axes}"


def convert(project: Project, adds_wind: bool) -> None:
    worlds = _Worlds(project)
    for path in worlds.main_scenes():
        parts = worlds.parts_of(path)
        # A component that is switched off gives no wind and needs none.
        on = {address: {name: values for name, values in components.items() if _flag(values, "enabled", True)}
              for address, components in parts.items()}
        winds = list(_older_winds(worlds, path, on))
        losers = [] if _has_wind(on) else list(dict.fromkeys(LOSER[wind.whose] for wind in winds if wind.speed > 0.0))
        if losers:
            what = f"{path} has no Wind Volume that sets its whole wind, so the wind of {_list(losers)} is gone."
            if winds[0].speed == 0.0:
                project.notes.append(f"{what} Its sea was calm, so the script adds no wind to the scene. Put a Wind Volume "
                                     f"with Global off and the speed 8 where the air moves: the sea does not read it. {PAGE}")
            elif adds_wind:
                project.notes.append(_add(project, worlds, path, winds, parts))
            else:
                project.notes.append(f"{what} Run the script with --add-wind, or add a Wind Volume by hand. {PAGE}")
        if winds:
            project.notes += _older_volumes(path, winds, on)


def _older_volumes(path: str, winds: list[Wind], parts: Parts) -> list[str]:
    """Names each Wind Volume whose speed an older engine wrote: it counted in parts of the usual bend, and for plants only."""
    first, has_plants = winds[0], any(wind.whose in (GRASS, TREES) for wind in winds)
    named, has_new_reader = [], False
    for address, components in parts.items():
        volume = components.get("windvolume")
        if volume is None or _is_of_this_engine(volume) or (speed := _number(volume, "speed", 1.0)) == first.speed:
            continue
        is_read_now = first.whose in NEW_READER and _flag(volume, "isglobal", False)
        if is_read_now or (has_plants and speed != 0.0):
            named.append(f'"{as_text(address)}" ({speed:g})')
            has_new_reader |= is_read_now
    if not named:
        return []
    before = f"had {first} before" if first.speed > 0.0 else "was calm before: switch Global off to keep it so"
    return [f"{path}: set the speed of its Wind Volume{'s' if len(named) > 1 else ''} {_list(named)} in the Inspector. An "
            f"older engine counted it in parts of the usual bend, and 1 is 8 m/s today."
            f"{f' {NEW_READER[first.whose]} a global volume now, and {before}.' if has_new_reader else ''} {PAGE}"]


def _is_of_this_engine(volume: Values) -> bool:
    """Whether a save of this engine wrote it: a save writes each field, and these are new."""
    return any(name == "gustseed" or name.startswith("layer") for name in volume)


def _add(project: Project, worlds: _Worlds, path: str, winds: list[Wind], parts: Parts) -> str:
    """Gives the scene the first of `winds`, and tells what each other one was."""
    wind, document, text = winds[0], worlds.files.document(path), project.texts[path]
    taken = {*document.entities, *(id for id, _ in document.prefabs + document.subscenes)}
    ids = itertools.chain([b"wind"], (b"wind_%d" % number for number in itertools.count(2)))
    id = next(id for id in ids if id not in taken)
    # It applies before each volume that the scene has, so these change it.
    priority = min([0, *(int(_number(volume, "priority", 0.0)) - 1 for volume in _all(parts, "windvolume"))])
    gusts = next((other.gusts for owner in (GRASS, SCENE_WIND) for other in winds if other.whose == owner), Gusts())
    radians = math.radians(wind.toward)
    new_lines = ["", f'[entity id="{as_text(id)}"]', 'Name.value = "Wind"', "Transform.position = (0, 0, 0)",
                 "WindVolume.isGlobal = true", *([f"WindVolume.priority = {priority}"] if priority else []),
                 f"WindVolume.direction = ({_text(math.cos(radians))}, 0, {_text(math.sin(radians))})",
                 f"WindVolume.speed = {_text(wind.speed)}",
                 f"WindVolume.turbulence = {_text(gusts.gustiness)}",
                 f"WindVolume.gustFrequency = {_text(0.5 * (gusts.travel or wind.speed) / wind.speed)}",
                 f"WindVolume.gustScale = {_text(gusts.size)}", f"WindVolume.gustSeed = {_text(gusts.seed)}", *wind.layers]
    at, end = _end_of_objects(text), line_break(text)
    project.texts[path] = text[:at] + b"".join(end + line.encode() for line in new_lines) + text[at:]
    before = dict.fromkeys(f"its {other.whose} had {other}" for other in winds if str(other) != str(wind))
    return f'{path} gets the object "{as_text(id)}" with the wind of its {wind.whose}: {wind}.' + \
        (f" Before, {' and '.join(before)}." if before else "") + \
        (" Delete the lines of SceneWind: this engine does not know it." if _all(parts, "scenewind") else "")


def _end_of_objects(text: bytes) -> int:
    """The place behind the last line of the last object, where a save puts the next one."""
    end, is_in_object = len(text.rstrip()), False
    for line in lines(text):
        if header := section(line):
            is_in_object = header.kind in OBJECTS
        if is_in_object:
            end = line_end(text, line.start)
    return end


def _has_wind(parts: Parts) -> bool:
    """Whether a Wind Volume sets the wind of the whole scene, so that one below it does not show."""
    return any(_flag(volume, "isglobal", False) and _number(volume, "weight", 1.0) >= 1.0
               and volume.get("blendmode", b"1").lower() in (b"1", b"override") for volume in _all(parts, "windvolume"))


def _older_winds(worlds: _Worlds, path: str, parts: Parts) -> Iterator[Wind]:
    """The winds that the older engine gave the scene. The first is the one to keep. Only the sea can have the speed 0."""
    if _all(parts, "oceansurface"):
        yield _wind_of_sea(worlds, path, parts)
    for values in _all(parts, "scenewind")[:1]:
        if (speed := _number(values, "speed", 8.0)) <= 0.0:
            continue
        layers = [f"WindVolume.{layer}{dot}{LAYER_FIELDS[field]} = {as_text(value)}" for name, value in values.items()
                  for layer, dot, field in (name.rpartition("."),) if name.startswith("layer") and field in LAYER_FIELDS]
        yield Wind(SCENE_WIND, speed, _number(values, "blowstoward", 30.0),
                   Gusts(_number(values, "gustiness", 0.35), _number(values, "gustsize", 70.0),
                         seed=_number(values, "gustseed", 3.0)), tuple(layers))
    for grass in _all(parts, "terraingrass"):
        if _number(grass, "windstrength", 1.0) > 0.0:
            # It had no speed: it bent as it does at 8 m/s today, with gusts that this gustiness gives back.
            size = 1.0 / max(_number(grass, "windgustscale", 0.05), 0.0001)
            yield Wind(GRASS, 8.0, math.degrees(_number(grass, "winddirection", -2.5)),
                       Gusts(0.359322, size, _number(grass, "windgustspeed", 0.9) * size, _number(grass, "windseed", 3.0)))
    for tree in _all(parts, "eztree"):
        x, _, z = _vector(tree.get("wind.strength", b""), (0.5, 0.0, 0.5))
        if _flag(tree, "wind.enabled", True) and math.hypot(x, z) > 0.0:
            # A tree with the strength (0.5, 0, 0.5) bent as it does at 8 m/s today.
            yield Wind(TREES, 8.0 * math.hypot(x, z) / math.hypot(0.5, 0.5), math.degrees(math.atan2(z, x)))


def _wind_of_sea(worlds: _Worlds, path: str, parts: Parts) -> Wind:
    for components in parts.values():
        if (renderer := components.get("oceanrenderer")) is not None:
            values = renderer | _wind_of_preset(worlds, path, components.get("oceanpresetbinding", {}))
            return Wind(SEA, max(0.0, _number(values, "globalwindspeed", 8.0)), _number(values, "globalwinddirection", 30.0))
    spectrum = next(iter(_all(parts, "oceanwavespectrum")), {})
    return Wind(SEA, max(0.0, _number(spectrum, "windspeed", 8.0)), _number(spectrum, "winddirectiondegrees", 30.0))


def _wind_of_preset(worlds: _Worlds, path: str, binding: Values) -> Values:
    """The wind in the ocean preset of the sea, without the fields that the scene keeps for itself."""
    for file in worlds.files.linked(path, binding.get("preset", b""))[:1]:
        try:
            values = dict(json.loads(worlds.project.all_texts[file])["Values"])
        except (ValueError, KeyError, TypeError):
            break
        return {name.partition(".")[2].lower(): str(values[name]).encode()
                for name in ("Renderer.GlobalWindSpeed", "Renderer.GlobalWindDirection")
                if name in values and str(fnv1a64(name.encode())).encode() not in binding.values()}
    return {}


class _Worlds:
    """The parts of each scene with those of its prefabs and its subscenes, as the lines of their files describe them."""

    def __init__(self, project: Project):
        self.project = project
        self.files = ProjectFiles(project)
        self._parts: dict[str, Parts] = {}

    def main_scenes(self) -> list[str]:
        """The scenes that no other scene of the project holds."""
        scenes = [path for path in self.project.scene_texts() if PurePosixPath(path).suffix.lower() == SCENE_EXTENSION
                  and EDITOR_FOLDER not in PurePosixPath(path).parts]
        held = {scene for path in scenes for _, source in self.files.document(path).subscenes
                for scene in self.files.sources(path, source)[:1] if scene != path}
        return [path for path in scenes if path not in held]

    def parts_of(self, path: str) -> Parts:
        """The parts of a prefab file by their address under its root, those of a scene by the names in the scene."""
        if path in self._parts:
            return self._parts[path]
        parts = self._parts[path] = {}  # already here for a file that holds itself
        is_scene, document = PurePosixPath(path).suffix.lower() == SCENE_EXTENSION, self.files.document(path)
        for header, body in sections(self.project.all_texts[path]):
            id = header.value("id")
            if header.kind not in OBJECTS or id is None:
                continue
            own = id if is_scene else document.address(id)
            parts.setdefault(own, {})
            for file in self.files.sources(path, header.value("source") or b"")[:1] if header.kind != "entity" else []:
                for address, components in list(self.parts_of(file).items()):
                    parts[join(own, address)] = {name: dict(values) for name, values in components.items()}
            for line in body:
                self._read(path, parts, own, line)
        return parts

    def _read(self, path: str, parts: Parts, own: bytes, line: Line) -> None:
        change, assignment = part_change(line), field_line(line)
        if not change and not assignment:
            return
        address, component = (change or assignment).address, (change or assignment).component
        key = join(own, address)
        if component is None:
            for gone in [other for other in parts if other == key or other.startswith(key + b".")]:
                del parts[gone]
        elif component in READ and change and not change.is_added:
            parts.get(key, {}).pop(component, None)
        elif component in READ:
            values = parts.setdefault(key, {}).setdefault(component, {})
            if assignment:
                values[assignment.field_name] = self.files.whole_link(path, assignment.value)


def _all(parts: Parts, component: str) -> list[Values]:
    return [components[component] for components in parts.values() if component in components]


def _list(names: list[str]) -> str:
    return " and ".join(filter(None, (", ".join(names[:-1]), names[-1])))


def _text(number: float) -> str:
    return f"{round(number, 7) + 0.0:.8g}"  # the sum makes 0 of -0


def _number(values: Values, name: str, default: float) -> float:
    number = NUMBER.match(values.get(name, b"").strip(b'"'))
    return float(number.group()) if number else default


def _vector(text: bytes, default: tuple[float, float, float]) -> tuple[float, float, float]:
    numbers = [float(number) for number in NUMBER.findall(text)]
    return tuple(numbers) if len(numbers) == 3 else default


def _flag(values: Values, name: str, default: bool) -> bool:
    return values[name].lower() in (b"true", b"1") if name in values else default
