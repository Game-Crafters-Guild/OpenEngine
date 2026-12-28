"""Generates the six-way smoke sample: one smoke puff baked into a 2 x 2 flipbook of a color and opacity
sheet and its two six-way response maps in the default packing (SignedAxes), a Particle Sheet that names
the three textures, a particle stack that holds four puffs still, and a scene that draws them Lit with the
sheet under one directional light.

The puff is numbers only: a soft ball of density with a smaller lump on its right that grows from frame
to frame. For each signed axis, light reaches a voxel through the optical depth of the voxels before it
along that axis. The response is the light that the voxels scatter toward the camera (+Z), divided by the
opacity of the column. Map A holds the response to light from +X, +Y and +Z in R, G and B; map B holds -X,
-Y and -Z. The maps hold linear data: byte = round(response * 255), with no sRGB transfer.

Uses the Python standard library only. Run from anywhere: python generate_fixture.py
"""

import json
import math
import struct
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ASSETS = HERE / "Assets"

COLUMNS, ROWS = 2, 2
CELL = 64  # texels per cell side
GUTTER = 4  # empty texels around each cell, so mip levels do not bleed between cells
INNER = CELL - 2 * GUTTER
VOXELS = 24  # voxels per volume side
OPTICAL_DEPTH = 4.5  # optical depth through the densest column of a frame
SCATTER_FLOOR = 0.12  # multiple scattering lifts the shadowed side above black

SHEET = "Textures/smoke_sheet.png"
POSITIVE = "Textures/smoke_sixway_positive.png"
NEGATIVE = "Textures/smoke_sixway_negative.png"
STACK = "Particles/SixWaySmoke.particlestack"
PARTICLE_SHEET = "Particles/SixWaySmoke.particlesheet"
SCENE = "Scenes/SixWaySmoke.scene"


def smoothstep(edge0, edge1, x):
    t = min(max((x - edge0) / (edge1 - edge0), 0.0), 1.0)
    return t * t * (3.0 - 2.0 * t)


def coordinate(index):
    """The voxel center in [-1, 1]."""
    return (index + 0.5) / VOXELS * 2.0 - 1.0


def density_volume(frame):
    """Density indexed [z][y][x]: z index 0 is the back (the camera looks from +Z), y index 0 is the top."""
    t = frame / (COLUMNS * ROWS - 1)
    radius = 0.55 + 0.2 * t
    lump_center = (0.3 + 0.1 * t, 0.2, 0.1)
    lump_radius = 0.25 + 0.1 * t
    volume = []
    for zi in range(VOXELS):
        z = coordinate(zi)
        plane = []
        for yi in range(VOXELS):
            y = -coordinate(yi)
            row = []
            for xi in range(VOXELS):
                x = coordinate(xi)
                ball = 1.0 - smoothstep(0.5 * radius, radius, math.sqrt(x * x + y * y + z * z))
                dx, dy, dz = x - lump_center[0], y - lump_center[1], z - lump_center[2]
                lump = 0.8 * (1.0 - smoothstep(0.3 * lump_radius, lump_radius, math.sqrt(dx * dx + dy * dy + dz * dz)))
                row.append(max(ball, lump))
            plane.append(row)
        volume.append(plane)
    return volume


def exclusive_sums(values, reverse):
    """Each entry is the sum of the entries before it, or after it when `reverse`."""
    order = range(len(values) - 1, -1, -1) if reverse else range(len(values))
    sums = [0.0] * len(values)
    running = 0.0
    for index in order:
        sums[index] = running
        running += values[index]
    return sums


def bake_frame(frame):
    """Opacity and the six responses of one frame, each indexed [y][x] over the voxel grid."""
    size = VOXELS
    density = density_volume(frame)
    deepest = max(sum(density[z][y][x] for z in range(size)) for y in range(size) for x in range(size))
    scale = OPTICAL_DEPTH / max(deepest, 1e-6)
    sigma = [[[density[z][y][x] * scale for x in range(size)] for y in range(size)] for z in range(size)]

    # Optical depth from a voxel to the light, for a light on each signed axis.
    light = {axis: [[[0.0] * size for _ in range(size)] for _ in range(size)] for axis in ("+x", "-x", "+y", "-y", "+z", "-z")}
    for z in range(size):
        for y in range(size):
            line = sigma[z][y]
            for axis, reverse in (("+x", True), ("-x", False)):
                light[axis][z][y] = exclusive_sums(line, reverse)
    for z in range(size):
        for x in range(size):
            line = [sigma[z][y][x] for y in range(size)]
            # y index 0 is the top: light from +Y crosses the voxels of smaller index first.
            for axis, reverse in (("+y", False), ("-y", True)):
                sums = exclusive_sums(line, reverse)
                for y in range(size):
                    light[axis][z][y][x] = sums[y]
    for y in range(size):
        for x in range(size):
            line = [sigma[z][y][x] for z in range(size)]
            for axis, reverse in (("+z", True), ("-z", False)):
                sums = exclusive_sums(line, reverse)
                for z in range(size):
                    light[axis][z][y][x] = sums[z]

    opacity = [[0.0] * size for _ in range(size)]
    responses = {axis: [[0.0] * size for _ in range(size)] for axis in light}
    for y in range(size):
        for x in range(size):
            column = [sigma[z][y][x] for z in range(size)]
            to_camera = exclusive_sums(column, True)
            alpha = 1.0 - math.exp(-sum(column))
            opacity[y][x] = alpha
            for axis in light:
                scattered = sum(column[z] * math.exp(-to_camera[z] - light[axis][z][y][x]) for z in range(size))
                response = scattered / alpha if alpha > 1e-4 else 1.0
                responses[axis][y][x] = SCATTER_FLOOR + (1.0 - SCATTER_FLOOR) * min(max(response, 0.0), 1.0)
    return opacity, responses


def bilinear(grid, u, v):
    """Samples a VOXELS x VOXELS grid at continuous voxel coordinates, clamped to its edge."""
    size = len(grid)
    u = min(max(u, 0.0), size - 1.0)
    v = min(max(v, 0.0), size - 1.0)
    x0, y0 = int(u), int(v)
    x1, y1 = min(x0 + 1, size - 1), min(y0 + 1, size - 1)
    fx, fy = u - x0, v - y0
    top = grid[y0][x0] * (1.0 - fx) + grid[y0][x1] * fx
    bottom = grid[y1][x0] * (1.0 - fx) + grid[y1][x1] * fx
    return top * (1.0 - fy) + bottom * fy


def to_byte(value):
    return int(round(min(max(value, 0.0), 1.0) * 255.0))


def bake_sheets():
    width, height = COLUMNS * CELL, ROWS * CELL
    sheet = [[(0, 0, 0, 0)] * width for _ in range(height)]
    positive = [[(0, 0, 0)] * width for _ in range(height)]
    negative = [[(0, 0, 0)] * width for _ in range(height)]
    for frame in range(COLUMNS * ROWS):
        opacity, responses = bake_frame(frame)
        row, column = divmod(frame, COLUMNS)
        for ty in range(INNER):
            v = (ty + 0.5) / INNER * VOXELS - 0.5
            for tx in range(INNER):
                u = (tx + 0.5) / INNER * VOXELS - 0.5
                alpha = to_byte(bilinear(opacity, u, v))
                px, py = column * CELL + GUTTER + tx, row * CELL + GUTTER + ty
                # RGB is black where the sheet is fully transparent, so a compressed copy cannot
                # show a bright quad around the puff.
                white = 255 if alpha > 0 else 0
                sheet[py][px] = (white, white, white, alpha)
                positive[py][px] = tuple(to_byte(bilinear(responses[axis], u, v)) for axis in ("+x", "+y", "+z"))
                negative[py][px] = tuple(to_byte(bilinear(responses[axis], u, v)) for axis in ("-x", "-y", "-z"))
    write_png(ASSETS / SHEET, sheet)
    write_png(ASSETS / POSITIVE, positive)
    write_png(ASSETS / NEGATIVE, negative)


def write_png(path, pixels):
    """Writes 8-bit RGB or RGBA rows as a PNG with no color-space chunk."""
    height, width, channels = len(pixels), len(pixels[0]), len(pixels[0][0])
    raw = b"".join(b"\x00" + bytes(value for texel in row for value in texel) for row in pixels)

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack(">IIBBBBB", width, height, 8, 6 if channels == 4 else 2, 0, 0, 0)
    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def constant(value):
    return {"mode": "constant", "value": value}


def stack_text():
    """Four puffs born at once that stay still and keep the first cell for the whole capture."""
    stack = {
        "version": 1,
        "entryPhase": 1,
        "lifetime": 600,
        "phases": [{
            "id": 1,
            "label": "Smoke",
            "processors": [
                {"type": "emitBurst", "id": 2, "label": "Four Puffs", "stage": "emission",
                 "parameters": {"time": 0, "count": 4, "repeatInterval": 0}},
                {"type": "shape", "id": 3, "label": "Emitter Disc", "stage": "birth",
                 "parameters": {"shape": "circle", "radius": 0.6}},
                {"type": "property", "id": 4, "label": "Puff Size", "stage": "birth",
                 "parameters": {"target": "size", "operation": "set", "value": [constant(1.6)]}},
            ],
        }],
    }
    return json.dumps(stack, indent=2) + "\n"


def particle_sheet_text():
    sheet = {
        "source": "Imported",
        "contrast": 1.0,
        "imported": {
            "color": SHEET,
            "lightMapA": POSITIVE,
            "lightMapB": NEGATIVE,
            "packing": "SignedAxes",
            "columns": COLUMNS,
            "rows": ROWS,
            "frameCount": 0,
        },
    }
    return json.dumps(sheet, indent=2) + "\n"


def quaternion_yaw_pitch(yaw_degrees, pitch_degrees):
    """Rotation by `pitch` around X, then by `yaw` around Y, as (x, y, z, w)."""
    hy, hp = math.radians(yaw_degrees) / 2.0, math.radians(pitch_degrees) / 2.0
    cy, sy, cp, sp = math.cos(hy), math.sin(hy), math.cos(hp), math.sin(hp)
    return (cy * sp, sy * cp, -sy * sp, cy * cp)


def fmt(value):
    text = f"{value:.4f}".rstrip("0").rstrip(".")
    return "0" if text in ("", "-0") else text


def vec(*values):
    return "(" + ", ".join(fmt(value) for value in values) + ")"


def scene_text():
    sun = quaternion_yaw_pitch(-90.0, 30.0)
    return "\n".join([
        '[scene name="SixWaySmoke" version=1]',
        "; Generated by ../../generate_fixture.py; edit the generator, not this file.",
        "; Four still puffs of six-way smoke lit from the right and above by one directional light.",
        "",
        '[entity id="sun"]',
        'Name.value = "Sun"',
        "Light.enabled = true",
        "Light.type = 0",
        "Light.color = (1, 0.97, 0.92)",
        "Light.intensity = 70000",
        "Light.intensityUnit = Lux",
        "Light.castsShadows = false",
        f"Transform.rotation = {vec(*sun)}",
        "",
        '[entity id="sky"]',
        'Name.value = "Sky"',
        "SkyEnvironment.Enabled = true",
        "SkyEnvironment.Mode = 1",
        "SkyEnvironment.GradientSkyTopColor = (0.16, 0.29, 0.48)",
        "SkyEnvironment.GradientSkyHorizonColor = (0.48, 0.58, 0.66)",
        "SkyEnvironment.GradientSkyBottomColor = (0.1, 0.13, 0.15)",
        "SkyEnvironment.GradientSkyIntensity = 32000",
        "SkyEnvironment.AnimateTimeOfDay = false",
        "SkyEnvironment.AutoSunMoon = false",
        "",
        '[entity id="smoke"]',
        'Name.value = "Six-way smoke"',
        "ParticleEmitter3D.enabled = true",
        f'ParticleEmitter3D.Stack = [path="{STACK}"]',
        "ParticleEmitter3D.Amount = 8",
        "ParticleEmitter3D.Seed = 7",
        "ParticleRenderer.Lighting = Lit",
        f'ParticleRenderer.Sheet = [path="{PARTICLE_SHEET}"]',
        "Transform.position = (0, 1.5, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (1, 1, 1)",
        "",
    ])


def main():
    bake_sheets()
    (ASSETS / STACK).parent.mkdir(parents=True, exist_ok=True)
    (ASSETS / STACK).write_text(stack_text(), encoding="utf-8", newline="\n")
    (ASSETS / PARTICLE_SHEET).write_text(particle_sheet_text(), encoding="utf-8", newline="\n")
    (ASSETS / SCENE).parent.mkdir(parents=True, exist_ok=True)
    (ASSETS / SCENE).write_text(scene_text(), encoding="utf-8", newline="\n")
    print("wrote", SHEET, POSITIVE, NEGATIVE, STACK, PARTICLE_SHEET, SCENE)


if __name__ == "__main__":
    main()
