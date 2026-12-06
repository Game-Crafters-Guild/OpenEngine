"""Generates the handle frame bench: an editor project with one harbor scene that fills the per-frame
containers keyed by an entity handle.

The scene holds an ocean with buoyant crates (the buoyancy query map, the water interaction map, and
movers in the extraction's dirty feed), animated skinned foxes on a dock (the extraction's always-refresh set), particle
emitters (the particle caches and the emitter map), one reflection probe that holds the camera (the
probe source key), and static posts. README.md gives the counts and the reasons for them.

Run from anywhere: python generate_fixture.py
"""

from pathlib import Path

HERE = Path(__file__).resolve().parent
ASSETS = HERE / "Assets"

SCENE_PATH_IN_ASSETS = "Scenes/HandleFrame.scene"
FOX_PATH_IN_ASSETS = "Prefabs/Fox.prefab"
CRATE_PATH_IN_ASSETS = "Prefabs/Crate.prefab"
SMOKE_PATH_IN_ASSETS = "Prefabs/Smoke.prefab"
POST_PATH_IN_ASSETS = "Prefabs/Post.prefab"

# Skinned foxes stand on the dock in rows; the three clips of the model alternate.
FOX_COLUMNS, FOX_ROWS = 32, 8
FOX_ORIGIN_X, FOX_SPACING_X = -37.2, 2.4
FOX_ORIGIN_Z, FOX_SPACING_Z = -32.0, 3.4
FOX_CLIPS = ("Walk", "Run", "Survey")

# Crates float on the water in front of the dock.
CRATE_COLUMNS, CRATE_ROWS = 32, 32
CRATE_ORIGIN_X, CRATE_ORIGIN_Z, CRATE_SPACING = -46.5, 5.0, 3.0
CRATE_DROP_HEIGHT = 0.3

# Smoke emitters stand above the dock.
SMOKE_COLUMNS, SMOKE_ROWS = 16, 16
SMOKE_ORIGIN_X, SMOKE_SPACING_X = -37.5, 5.0
SMOKE_ORIGIN_Z, SMOKE_SPACING_Z = -33.0, 1.7
SMOKE_HEIGHT = 3.0

# Static posts line both sides of the water, two rows a side.
POSTS_PER_ROW = 64
POST_ROWS_X = (-52.0, -54.0, 52.0, 54.0)
POST_ORIGIN_Z, POST_SPACING_Z = 2.0, 1.6

# The dock: a box whose top face is at DOCK_TOP.
DOCK_TOP = 1.0
DOCK_CENTER_Z = -20.0
DOCK_SIZE = (80.0, 2.0, 30.0)


def fmt(value):
    text = f"{value:.4f}".rstrip("0").rstrip(".")
    return "0" if text in ("", "-0") else text


def vec(*values):
    return "(" + ", ".join(fmt(value) for value in values) + ")"


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="\n") as file:
        file.write(text)


def fox_prefab_text():
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Fox"',
        'MeshRenderer.meshAsset = [path="Models/Fox/Fox.glb"]',
        "MeshRenderer.renderLayers = [0]",
        "MeshRenderer.shadowCasting = On",
        "MeshRenderer.receiveShadows = true",
        "Animator.active = true",
        "Animator.loop = true",
        'Animator.source = "Clip"',
        'Animator.assignedAnimation = "Walk"',
        "Animator.autoPlayOnEnterPlayMode = true",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 1, 0, 0)",
        "Transform.scale = (0.025, 0.025, 0.025)",
        "",
    ])


def crate_prefab_text():
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Crate"',
        "MeshRenderer.meshPrimitive = Cube",
        'MeshRenderer.material = [path="Materials/Lookdev/studio_pedestal.material"]',
        "MeshRenderer.renderLayers = [0]",
        "MeshRenderer.shadowCasting = On",
        "MeshRenderer.receiveShadows = true",
        "PhysicsBody.enabled = true",
        "PhysicsBody.motionType = 2",
        "PhysicsBody.mass = 1",
        "PhysicsBody.allowSleep = false",
        "PhysicsBody.startAwake = true",
        "PhysicsCollider.enabled = true",
        "BoxColliderShape.enabled = true",
        "BoxColliderShape.halfExtentsX = 0.5",
        "BoxColliderShape.halfExtentsY = 0.5",
        "BoxColliderShape.halfExtentsZ = 0.5",
        "OceanBuoyancy.BuoyancyStrength = 20",
        "OceanBuoyancy.ProbeRadius = 0.5",
        "OceanBuoyancy.Draft = 0.5",
        "OceanWaterInteraction.Radius = 0.5",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (1, 1, 1)",
        "",
    ])


def smoke_prefab_text():
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Smoke"',
        "ParticleEmitter3D.enabled = true",
        "ParticleEmitter3D.Amount = 32",
        "ParticleEmitter3D.TicksPerSecond = 30",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (1, 1, 1)",
        "",
    ])


def post_prefab_text():
    return "\n".join([
        "[prefab version=1]",
        "",
        '[entity id="root"]',
        'Name.value = "Post"',
        "MeshRenderer.meshPrimitive = Cube",
        'MeshRenderer.material = [path="Materials/Ocean/rock.material"]',
        "MeshRenderer.renderLayers = [0]",
        "MeshRenderer.shadowCasting = On",
        "MeshRenderer.receiveShadows = true",
        "Transform.position = (0, 0, 0)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (0.4, 4, 0.4)",
        "",
    ])


def environment_lines():
    dock_y = DOCK_TOP - DOCK_SIZE[1] / 2.0
    return [
        '[entity id="sun"]',
        'Name.value = "Sun"',
        "Light.enabled = true",
        "Light.type = 0",
        "Light.color = (1, 0.97, 0.92)",
        "Light.intensity = 70000",
        "Light.intensityUnit = Lux",
        "Light.castsShadows = true",
        "Light.cascadeCount = 4",
        "Transform.rotation = (0.3037, 0.3576, -0.1242, 0.8744)",
        "",
        '[entity id="sky"]',
        'Name.value = "Daylight sky"',
        "SkyEnvironment.Enabled = true",
        "SkyEnvironment.Mode = 1",
        "SkyEnvironment.GradientSkyTopColor = (0.16, 0.29, 0.48)",
        "SkyEnvironment.GradientSkyHorizonColor = (0.48, 0.58, 0.66)",
        "SkyEnvironment.GradientSkyBottomColor = (0.1, 0.13, 0.15)",
        "SkyEnvironment.GradientSkyIntensity = 32000",
        "SkyEnvironment.AnimateTimeOfDay = false",
        "SkyEnvironment.AutoSunMoon = false",
        "SkyEnvironment.TimeOfDayDrivesSunLight = false",
        'SkyEnvironment.SunLight = "sun"',
        "SkyEnvironment.IblIntensity = 1",
        "SkyEnvironment.ShowSun = false",
        "",
        '[entity id="post_volume"]',
        'Name.value = "Post Process Volume"',
        "PostProcessVolume.enabled = true",
        "PostProcessVolume.weight = 1",
        "PostProcessVolume.isGlobal = true",
        "PostProcessVolume.look = Neutral",
        "",
        '[entity id="camera"]',
        'Name.value = "Main Camera"',
        "Camera.enabled = true",
        "Camera.perspective = true",
        "Camera.fovY = 60",
        "Camera.nearZ = 0.1",
        "Camera.farZ = 1000",
        "Camera.exposureControl = 1",
        "Camera.manualExposureEV = 14.6",
        "Transform.position = (0, 8, -45)",
        "Transform.rotation = (0.1045, 0, 0, 0.9945)",
        "",
        '[entity id="ocean"]',
        'Name.value = "Harbor water"',
        "Transform.position = (0, 0, 0)",
        "OceanSurface.Enabled = true",
        'OceanSurface.FoamTexture = [path="Materials/Ocean/crest_foam.png"]',
        'OceanSurface.NormalTexture = [path="Materials/Ocean/crest_wave_normals.png"]',
        "OceanSurface.Roughness = 0.12",
        "OceanSurface.Spray = false",
        "OceanSurface.Underwater = false",
        "OceanRenderer.Enabled = true",
        "OceanRenderer.GlobalWindSpeed = 9",
        "OceanRenderer.GlobalWindDirection = 25",
        "OceanWaveSpectrum.Multiplier = 0.8",
        "",
        '[entity id="dock"]',
        'Name.value = "Dock"',
        "MeshRenderer.meshPrimitive = Cube",
        'MeshRenderer.material = [path="Materials/Lookdev/studio_ground.material"]',
        "MeshRenderer.renderLayers = [0]",
        "MeshRenderer.shadowCasting = On",
        "MeshRenderer.receiveShadows = true",
        f"Transform.position = {vec(0.0, dock_y, DOCK_CENTER_Z)}",
        "Transform.rotation = (0, 0, 0, 1)",
        f"Transform.scale = {vec(*DOCK_SIZE)}",
        "",
        '[entity id="probe"]',
        'Name.value = "Harbor Reflection Probe"',
        "ReflectionProbe.Enabled = true",
        "ReflectionProbe.BoxProjection = false",
        "ReflectionProbe.BlendDistance = 2",
        "ReflectionProbe.Intensity = 1",
        "ReflectionProbe.CaptureResolution = 256",
        "ReflectionProbe.UpdateMode = Once",
        "ReflectionProbe.CapturedLayers = all",
        "Transform.position = (0, 5, 25)",
        "Transform.rotation = (0, 0, 0, 1)",
        "Transform.scale = (140, 40, 160)",
        "",
    ]


def instance(lines, prefab_id, resource, name, position, extra=()):
    lines += [f'[prefab id="{prefab_id}" source="{resource}"]', f'Name.value = "{name}"',
              f"Transform.position = {vec(*position)}", *extra, ""]


def scene_text():
    fox_count = FOX_COLUMNS * FOX_ROWS
    crate_count = CRATE_COLUMNS * CRATE_ROWS
    smoke_count = SMOKE_COLUMNS * SMOKE_ROWS
    post_count = POSTS_PER_ROW * len(POST_ROWS_X)
    lines = [
        '[scene name="HandleFrame" version=1]',
        "; Generated by ../../generate_fixture.py; edit the generator, not this file.",
        f"; A harbor: {crate_count} buoyant crates, {fox_count} animated skinned foxes, {smoke_count} smoke emitters,",
        f"; {post_count} static posts, one ocean and one reflection probe that holds the camera.",
        f'[resource id="fox" path="{FOX_PATH_IN_ASSETS}"]',
        f'[resource id="crate" path="{CRATE_PATH_IN_ASSETS}"]',
        f'[resource id="smoke" path="{SMOKE_PATH_IN_ASSETS}"]',
        f'[resource id="post" path="{POST_PATH_IN_ASSETS}"]',
        "",
    ]
    lines += environment_lines()
    for row in range(FOX_ROWS):
        for column in range(FOX_COLUMNS):
            index = row * FOX_COLUMNS + column
            clip = FOX_CLIPS[index % len(FOX_CLIPS)]
            position = (FOX_ORIGIN_X + column * FOX_SPACING_X, DOCK_TOP, FOX_ORIGIN_Z + row * FOX_SPACING_Z)
            instance(lines, f"fox_{index:04d}", "fox", f"Fox {index:04d}", position,
                     [f'Animator.assignedAnimation = "{clip}"'])
    for row in range(CRATE_ROWS):
        for column in range(CRATE_COLUMNS):
            index = row * CRATE_COLUMNS + column
            position = (CRATE_ORIGIN_X + column * CRATE_SPACING, CRATE_DROP_HEIGHT,
                        CRATE_ORIGIN_Z + row * CRATE_SPACING)
            instance(lines, f"crate_{index:04d}", "crate", f"Crate {index:04d}", position)
    for row in range(SMOKE_ROWS):
        for column in range(SMOKE_COLUMNS):
            index = row * SMOKE_COLUMNS + column
            position = (SMOKE_ORIGIN_X + column * SMOKE_SPACING_X, DOCK_TOP + SMOKE_HEIGHT,
                        SMOKE_ORIGIN_Z + row * SMOKE_SPACING_Z)
            instance(lines, f"smoke_{index:04d}", "smoke", f"Smoke {index:04d}", position,
                     [f"ParticleEmitter3D.Seed = {index + 1}"])
    for side, x in enumerate(POST_ROWS_X):
        for step in range(POSTS_PER_ROW):
            index = side * POSTS_PER_ROW + step
            instance(lines, f"post_{index:04d}", "post", f"Post {index:04d}",
                     (x, 0.0, POST_ORIGIN_Z + step * POST_SPACING_Z))
    return "\n".join(lines)


def main():
    write(ASSETS / FOX_PATH_IN_ASSETS, fox_prefab_text())
    write(ASSETS / CRATE_PATH_IN_ASSETS, crate_prefab_text())
    write(ASSETS / SMOKE_PATH_IN_ASSETS, smoke_prefab_text())
    write(ASSETS / POST_PATH_IN_ASSETS, post_prefab_text())
    write(ASSETS / SCENE_PATH_IN_ASSETS, scene_text())
    write(HERE / "game.config",
          "{\n"
          '    "gameName": "HandleFrameBench",\n'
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
