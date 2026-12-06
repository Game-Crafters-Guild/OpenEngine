"""Generates the tiled-stream terrain fixture: a Player project whose terrain streams planar tiles
while a camera flies a fixed path over it.

The terrain is 8192 m x 8192 m at 1 sample a meter: 8 x 8 tiles of 1024 m. Its base is Flat with a
Global Generated noise volume, so no height image is committed. A Global surface rules volume
carries the mark of the default rules and no row: the engine places the rows from the terrain's
height range. Every tile the camera path crosses holds one copy of the 32 modifier
volumes of ../TerrainMatlibScene/ComposedIsland-mintgate.scene, moved to the tile's centre.

The camera's Animator plays Assets/Timelines/TiledStreamPath.timeline (not looped): a hold at the
start, a straight leg along +X through tile row 2, and a diagonal leg to the north-west, at a fixed
ground speed. Terrain.streamingRadius and Camera.farZ make the streaming radius 2048 m
(TerrainExtractionSystem takes the larger of the two fields' radii).

Run from anywhere: python generate_fixture.py
"""

import json
import math
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE_SCENE = HERE.parent / "TerrainMatlibScene" / "ComposedIsland-mintgate.scene"
SCENE_OUT = HERE / "Assets" / "Scenes" / "TiledStream.scene"
TIMELINE_OUT = HERE / "Assets" / "Timelines" / "TiledStreamPath.timeline"

TERRAIN_SIZE = 8192.0
TILE_SIZE = 1024.0  # (kMaxTileResolution - 1) / samples per meter
TILES_PER_AXIS = 8
STREAMING_RADIUS = 2048.0
# A copy's Displace noise is this many times the island's Feature Size: its bumps cover the same share of
# a 1024 m tile as the island's cover of its own 512 m tile.
NOISE_FEATURE_SCALE = 2.0
CAMERA_FAR = 1000.0  # far clip + one tile stays below the streaming radius
CAMERA_HEIGHT = 300.0
CAMERA_PITCH_DEGREES = 20.0  # down from the horizon

GROUND_SPEED = 50.0  # meters a second
START_HOLD_SECONDS = 10.0  # the first tiles stream in before the camera moves
TURN_SECONDS = 2.0
PATH_ROW = 2  # leg 1 runs along this tile row
DIAGONAL_TILES = 5  # leg 2 crosses this many tiles after the corner tile

TIMELINE_PATH_IN_ASSETS = "Timelines/TiledStreamPath.timeline"


def tile_centre(index):
    return -TERRAIN_SIZE * 0.5 + (index + 0.5) * TILE_SIZE


def path_tiles():
    """The tiles the path crosses, in path order: the row, then the diagonal."""
    tiles = [(x, PATH_ROW) for x in range(TILES_PER_AXIS)]
    last = TILES_PER_AXIS - 1
    tiles += [(last - step, PATH_ROW + step) for step in range(1, DIAGONAL_TILES + 1)]
    return tiles


def read_blocks(path):
    """The scene's entity blocks by id, each a list of lines without the trailing blank lines."""
    blocks = {}
    order = []
    current = None
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.match(r'\[entity id="([^"]+)"', line)
        if match:
            current = match.group(1)
            blocks[current] = [line]
            order.append(current)
        elif current is not None and line.strip():
            blocks[current].append(line)
    return blocks, order


def replace_field(lines, key, value):
    prefix = key + " = "
    out = [prefix + value if line.startswith(prefix) else line for line in lines]
    if out == lines and not any(line.startswith(prefix) for line in lines):
        raise ValueError("no field " + key)
    return out


def drop_fields(lines, prefixes):
    return [line for line in lines if not any(line.startswith(p) for p in prefixes)]


def quaternion(yaw_degrees, pitch_degrees):
    """(x, y, z, w) of a yaw about +Y then a pitch about the local +X. Yaw 90 looks along +X."""
    yaw = math.radians(yaw_degrees) * 0.5
    pitch = math.radians(pitch_degrees) * 0.5
    qy = (0.0, math.sin(yaw), 0.0, math.cos(yaw))
    qx = (math.sin(pitch), 0.0, 0.0, math.cos(pitch))
    ax, ay, az, aw = qy
    bx, by, bz, bw = qx
    return (aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz)


def fmt(value):
    text = f"{value:.6f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def vec(values):
    return "(" + ", ".join(fmt(component) for component in values) + ")"


def path_keys():
    """The position and rotation keys of the path, and the time the path ends."""
    row_z = tile_centre(PATH_ROW)
    start = (tile_centre(0), CAMERA_HEIGHT, row_z)
    corner = (tile_centre(TILES_PER_AXIS - 1), CAMERA_HEIGHT, row_z)
    end_x = TILES_PER_AXIS - 1 - DIAGONAL_TILES
    end = (tile_centre(end_x), CAMERA_HEIGHT, tile_centre(PATH_ROW + DIAGONAL_TILES))

    leg1 = math.dist(start, corner)
    leg2 = math.dist(corner, end)
    t_move = START_HOLD_SECONDS
    t_corner = t_move + leg1 / GROUND_SPEED
    t_end = t_corner + leg2 / GROUND_SPEED

    positions = [(0.0, start), (t_move, start), (t_corner, corner), (t_end, end)]
    east = quaternion(90.0, CAMERA_PITCH_DEGREES)
    north_west = quaternion(-45.0, CAMERA_PITCH_DEGREES)
    rotations = [(0.0, east), (t_corner, east), (t_corner + TURN_SECONDS, north_west), (t_end, north_west)]
    return positions, rotations, t_end, leg1, leg2


def value_keys(samples):
    """Timeline value keys from (time, value) pairs."""
    return [{"time": round(time, 6), "value": [round(component, 6) for component in value],
             "componentCount": len(value)}
            for time, value in samples]


def write_timeline(positions, rotations):
    document = {
        "schemaVersion": 1,
        "assetType": "Timeline",
        "tracks": [
            {"type": "position3d", "name": "Camera Path", "propertyPath": "Transform.position",
             "interpolation": "linear", "valueKeys": value_keys(positions)},
            {"type": "rotation3d", "name": "Camera Heading", "propertyPath": "Transform.rotation",
             "interpolation": "linear", "valueKeys": value_keys(rotations)},
        ],
    }
    TIMELINE_OUT.parent.mkdir(parents=True, exist_ok=True)
    TIMELINE_OUT.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8", newline="\n")


def camera_block(source, positions, rotations):
    lines = replace_field(source, "Camera.farZ", fmt(CAMERA_FAR))
    lines = replace_field(lines, "Transform.position", vec(positions[0][1]))
    lines = replace_field(lines, "Transform.rotation", vec(rotations[0][1]))
    lines = replace_field(lines, "Transform.scale", "(1, 1, 1)")
    return lines + [
        "Animator.active = true",
        "Animator.autoPlayOnEnterPlayMode = true",
        'Animator.source = "Timeline"',
        f'Animator.timelineGuid = [path="{TIMELINE_PATH_IN_ASSETS}"]',
        "Animator.loop = false",
    ]


def terrain_block(source):
    lines = drop_fields(source, ["Terrain.materialLibrary", "Terrain.layerAlbedo", "Terrain.layerHex"])
    lines[0] = '[entity id="terrain"]'
    lines = replace_field(lines, "Name.value", '"Tiled Stream Terrain"')
    lines = replace_field(lines, "Terrain.sizeX", fmt(TERRAIN_SIZE))
    lines = replace_field(lines, "Terrain.sizeZ", fmt(TERRAIN_SIZE))
    lines = replace_field(lines, "Terrain.samplesPerMeter", "1")
    index = lines.index("Terrain.samplesPerMeter = 1") + 1
    return lines[:index] + [f"Terrain.streamingRadius = {fmt(STREAMING_RADIUS)}"] + lines[index:]


GLOBAL_VOLUMES = """[entity id="terrain_noise"]
Name.value = "Terrain Noise"
Transform.position = (0, 0, 0)
TerrainModifierVolume.shape = 4
TerrainNoiseEffect.enabled = true
TerrainNoiseEffect.mode = 1
TerrainNoiseEffect.preset = 0

[entity id="terrain_surface_rules"]
Name.value = "Terrain Surface Rules"
Transform.position = (0, 0, 0)
TerrainModifierVolume.shape = 4
TerrainSurfaceRulesEffect.stackOrder = 0
TerrainSurfaceRulesEffect.enabled = true
TerrainSurfaceRulesEffect.respectClaims = false
TerrainSurfaceRulesEffect.provisionedDefaults = true"""


def modifier_copies(blocks, order):
    """One copy of every source modifier volume per path tile. The source volumes sit around the world
    origin, so each copy moves by the tile centre."""
    modifier_ids = [entity_id for entity_id in order
                    if any(line.startswith("TerrainModifierVolume.shape") for line in blocks[entity_id])]
    out = []
    for tile_x, tile_z in path_tiles():
        offset_x, offset_z = tile_centre(tile_x), tile_centre(tile_z)
        for entity_id in modifier_ids:
            lines = list(blocks[entity_id])
            lines[0] = f'[entity id="t{tile_x}_{tile_z}_{entity_id}"]'
            for index, line in enumerate(lines):
                if line.startswith("Name.value = "):
                    name = line[len("Name.value = "):].strip('"')
                    lines[index] = f'Name.value = "{name} {tile_x},{tile_z}"'
                elif line.startswith("Transform.position = "):
                    text = line[len("Transform.position = "):].strip("()")
                    x, y, z = (float(component) for component in text.split(","))
                    lines[index] = "Transform.position = " + vec((x + offset_x, y, z + offset_z))
                elif line.startswith("TerrainNoiseEffect.featureSize = "):
                    size = float(line[len("TerrainNoiseEffect.featureSize = "):])
                    lines[index] = "TerrainNoiseEffect.featureSize = " + fmt(size * NOISE_FEATURE_SCALE)
            # The source's SplineComponent blocks are stale: the Spline block carries the spline.
            out.append(drop_fields(lines, ["HierarchyOrder.order", "SplineComponent."]))
    return out, len(modifier_ids)


def main():
    blocks, order = read_blocks(SOURCE_SCENE)
    positions, rotations, t_end, leg1, leg2 = path_keys()
    write_timeline(positions, rotations)

    copies, per_tile = modifier_copies(blocks, order)
    tiles = path_tiles()
    header = [
        '[scene name="TiledStream" version=1]',
        "",
        "; Generated by ../../generate_fixture.py; edit the generator, not this file.",
        f"; 8192 m terrain at 1 sample a meter (8 x 8 tiles), streaming radius {fmt(STREAMING_RADIUS)} m.",
        f"; {per_tile} modifier volumes of ComposedIsland-mintgate.scene on each of the {len(tiles)} path tiles,",
        f"; {per_tile * len(tiles)} in all, plus the Global noise and surface rules volumes.",
        f"; Camera path: {fmt(leg1)} m along +X, then {fmt(leg2)} m to the north-west, at {fmt(GROUND_SPEED)} m/s;",
        f"; it starts after {fmt(START_HOLD_SECONDS)} s and ends at {fmt(t_end)} s.",
    ]
    sections = [header]
    for entity_id in ("physics_settings", "directional_light", "sky_environment"):
        sections.append(drop_fields(blocks[entity_id], ["HierarchyOrder.order"]))
    sections.append(drop_fields(camera_block(blocks["main_camera"], positions, rotations), ["HierarchyOrder.order"]))
    sections.append(drop_fields(terrain_block(blocks["island_terrain"]), ["HierarchyOrder.order"]))
    sections.append(GLOBAL_VOLUMES.splitlines())
    sections += copies

    SCENE_OUT.parent.mkdir(parents=True, exist_ok=True)
    SCENE_OUT.write_text("\n\n".join("\n".join(s) for s in sections) + "\n", encoding="utf-8", newline="\n")
    print(f"{SCENE_OUT.name}: {len(tiles)} path tiles x {per_tile} volumes = {per_tile * len(tiles)}; "
          f"path ends at {t_end:.2f} s")


if __name__ == "__main__":
    main()
