"""Generates the fixed step bench: a project with one scene of 50 walking characters and 300 dynamic
bodies that keep contacts, for measuring what the fixed simulation step costs in a frame.

The characters stand on the ground in rows. The bodies are boxes in a tray: four static walls around a
kinematic floor that slides under them, so they push each other and never come to rest. The scripts in
Assets/Scripts move the characters and the floor. README.md gives the counts and the two poses.

Run from anywhere: python generate_fixture.py
"""

import math
from pathlib import Path

HERE = Path(__file__).resolve().parent
ASSETS = HERE / "Assets"

SCENE_PATH_IN_ASSETS = "Scenes/Load.scene"
WALKER_PATH_IN_ASSETS = "Prefabs/Walker.prefab"
BOX_PATH_IN_ASSETS = "Prefabs/Box.prefab"
MATERIAL = 'MeshRenderer.material = [path="Materials/Default.material"]'

# Walkers stand in front of the tray; CrowdSystem.cs walks each one around a square of 3 m.
WALKER_COLUMNS, WALKER_ROWS = 10, 5
WALKER_SPACING = 3.5
WALKER_ORIGIN_X, WALKER_ORIGIN_Z = -17.25, -14.0
WALKER_RADIUS, WALKER_HEIGHT = 0.4, 1.8

# The tray. TrayFloorSystem.cs slides the floor by 1.5 m to each side, so it is 2 m wider than the walls on each side.
TRAY_Z = 14.0
TRAY_INNER_HALF = 6.0
FLOOR_HALF = 8.0
FLOOR_THICKNESS = 0.5
WALL_THICKNESS = 0.4
WALL_HEIGHT = 3.0

# Boxes start in columns of three above the floor and fall on it.
BOX_COLUMNS, BOX_ROWS, BOX_LAYERS = 10, 10, 3
BOX_SIZE = 0.8
BOX_SPACING = 1.1
BOX_LAYER_SPACING = 0.85

# Meters between the top of the floor and the parts above it, the walls and the lowest boxes, at the start.
FLOOR_CLEARANCE = 0.02

CAMERA_POSITION = (0.0, 24.0, -29.0)
CAMERA_PITCH_DEGREES = 32.0  # down from the horizon


def fmt(value):
    text = f"{value:.4f}".rstrip("0").rstrip(".")
    return "0" if text in ("", "-0") else text


def vec(*values):
    return "(" + ", ".join(fmt(value) for value in values) + ")"


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="\n") as file:
        file.write(text)


def walker_prefab_text():
    """The Transform of a character is at its feet, so the capsule that shows it is a child at half its height."""
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Walker"',
        f"CharacterController.height = {fmt(WALKER_HEIGHT)}",
        f"CharacterController.radius = {fmt(WALKER_RADIUS)}",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (1, 1, 1)",
        "",
        '[entity id="body" parent="root"]',
        'Name.value = "Body"',
        "MeshRenderer.meshPrimitive = Capsule",
        MATERIAL,
        f"Transform.position = {vec(0.0, WALKER_HEIGHT / 2.0, 0.0)}",
        "Transform.rotation = (0, 0, 0, 1)",
        f"Transform.scale = {vec(WALKER_RADIUS * 2.0, WALKER_HEIGHT / 2.0, WALKER_RADIUS * 2.0)}",
        "",
    ])


def box_prefab_text():
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Box"',
        "MeshRenderer.meshPrimitive = Cube",
        MATERIAL,
        "PhysicsBody.motionType = 2",
        "PhysicsBody.allowSleep = false",
        "PhysicsCollider.layer = 1",
        "BoxColliderShape.halfExtents = (0.5, 0.5, 0.5)",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        f"Transform.scale = {vec(BOX_SIZE, BOX_SIZE, BOX_SIZE)}",
        "",
    ])


def environment_lines():
    half_pitch = math.radians(CAMERA_PITCH_DEGREES) / 2.0
    return [
        '[entity id="sun"]',
        'Name.value = "Sun"',
        "Light.enabled = true",
        "Light.type = 0",
        "Light.intensity = 70000",
        "Light.intensityUnit = Lux",
        "Light.castsShadows = true",
        "Transform.rotation = (0.3037, 0.3576, -0.1242, 0.8744)",
        "",
        '[entity id="sky"]',
        'Name.value = "Sky"',
        "SkyEnvironment.Enabled = true",
        "SkyEnvironment.Mode = 1",
        "SkyEnvironment.GradientSkyIntensity = 32000",
        "SkyEnvironment.AnimateTimeOfDay = false",
        "SkyEnvironment.AutoSunMoon = false",
        "SkyEnvironment.TimeOfDayDrivesSunLight = false",
        'SkyEnvironment.SunLight = "sun"',
        "",
        '[entity id="camera"]',
        'Name.value = "Main Camera"',
        "Camera.enabled = true",
        "Camera.fovY = 60",
        "Camera.farZ = 1000",
        "Camera.exposureControl = 1",
        "Camera.manualExposureEV = 15.6",
        f"Transform.position = {vec(*CAMERA_POSITION)}",
        f"Transform.rotation = {vec(math.sin(half_pitch), 0.0, 0.0, math.cos(half_pitch))}",
        "",
        "[editor_camera]",
        f"pos_x = {fmt(CAMERA_POSITION[0])}",
        f"pos_y = {fmt(CAMERA_POSITION[1])}",
        f"pos_z = {fmt(CAMERA_POSITION[2])}",
        "yaw_deg = 90",
        f"pitch_deg = {fmt(-CAMERA_PITCH_DEGREES)}",
        "distance = 6",
        "is_2d = false",
        "",
    ]


def solid_lines(entity_id, name, motion_type, layer, center, size):
    """A body in the shape of a box that no contact moves: 0 is static, 1 is kinematic."""
    return [
        f'[entity id="{entity_id}"]',
        f'Name.value = "{name}"',
        "MeshRenderer.meshPrimitive = Cube",
        MATERIAL,
        f"PhysicsBody.motionType = {motion_type}",
        f"PhysicsCollider.layer = {layer}",
        "BoxColliderShape.halfExtents = (0.5, 0.5, 0.5)",
        f"Transform.position = {vec(*center)}",
        "Transform.rotation = (0, 0, 0, 1)",
        f"Transform.scale = {vec(*size)}",
        "",
    ]


def tray_lines():
    wall_y = FLOOR_THICKNESS + FLOOR_CLEARANCE + WALL_HEIGHT / 2.0
    wall_offset = TRAY_INNER_HALF + WALL_THICKNESS / 2.0
    wall_length = 2.0 * (TRAY_INNER_HALF + WALL_THICKNESS)
    floor_size = (2.0 * FLOOR_HALF, FLOOR_THICKNESS, 2.0 * FLOOR_HALF)
    lines = solid_lines("ground", "Ground", 0, 0, (0.0, -0.5, 0.0), (80.0, 1.0, 80.0))
    lines += solid_lines("tray_floor", "Tray Floor", 1, 2, (0.0, FLOOR_THICKNESS / 2.0, TRAY_Z), floor_size)
    for side, sign in (("low", -1.0), ("high", 1.0)):
        lines += solid_lines(f"wall_x_{side}", f"Wall X {side}", 0, 0, (sign * wall_offset, wall_y, TRAY_Z),
                             (WALL_THICKNESS, WALL_HEIGHT, wall_length))
        lines += solid_lines(f"wall_z_{side}", f"Wall Z {side}", 0, 0, (0.0, wall_y, TRAY_Z + sign * wall_offset),
                             (wall_length, WALL_HEIGHT, WALL_THICKNESS))
    return lines


def instance_lines(prefab_id, resource, name, position):
    return [f'[prefab id="{prefab_id}" source="{resource}"]', f'Name.value = "{name}"',
            f"Transform.position = {vec(*position)}", ""]


def scene_text():
    walker_count = WALKER_COLUMNS * WALKER_ROWS
    box_count = BOX_COLUMNS * BOX_ROWS * BOX_LAYERS
    lines = [
        '[scene name="Load" version=1]',
        "; Generated by ../../generate_fixture.py; edit the generator, not this file.",
        f"; {walker_count} walking characters, and {box_count} boxes in a tray whose floor moves.",
        f'[resource id="walker" path="{WALKER_PATH_IN_ASSETS}"]',
        f'[resource id="box" path="{BOX_PATH_IN_ASSETS}"]',
        "",
    ]
    lines += environment_lines()
    lines += tray_lines()
    for index in range(walker_count):
        row, column = divmod(index, WALKER_COLUMNS)
        lines += instance_lines(f"walker_{index:03d}", "walker", f"Walker {index:03d}",
                                (WALKER_ORIGIN_X + column * WALKER_SPACING, 0.0, WALKER_ORIGIN_Z + row * WALKER_SPACING))
    for index in range(box_count):
        layer, place = divmod(index, BOX_COLUMNS * BOX_ROWS)
        row, column = divmod(place, BOX_COLUMNS)
        lines += instance_lines(f"box_{index:03d}", "box", f"Box {index:03d}",
                                ((column - (BOX_COLUMNS - 1) / 2.0) * BOX_SPACING,
                                 FLOOR_THICKNESS + BOX_SIZE / 2.0 + FLOOR_CLEARANCE + layer * BOX_LAYER_SPACING,
                                 TRAY_Z + (row - (BOX_ROWS - 1) / 2.0) * BOX_SPACING))
    return "\n".join(lines)


def main():
    write(ASSETS / WALKER_PATH_IN_ASSETS, walker_prefab_text())
    write(ASSETS / BOX_PATH_IN_ASSETS, box_prefab_text())
    write(ASSETS / SCENE_PATH_IN_ASSETS, scene_text())
    write(HERE / "game.config",
          "{\n"
          '    "gameName": "FixedStepBench",\n'
          f'    "startupScene": "{SCENE_PATH_IN_ASSETS}",\n'
          '    "scriptAssemblyPath": "",\n'
          '    "window": {\n'
          '        "width": 1280,\n'
          '        "height": 720,\n'
          '        "mode": "windowed"\n'
          "    }\n"
          "}\n")


if __name__ == "__main__":
    main()
