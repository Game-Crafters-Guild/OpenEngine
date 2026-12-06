# HandleFrameBench: a harbor that fills the per-frame containers keyed by an entity

One editor project with one scene, `Assets/Scenes/HandleFrame.scene`, for measuring the cost of the
containers that the render extraction, the particles and the ocean look up by entity handle in every
frame. It is the frame pose of a timing check: the two builds that the check compares load the same
content and camera pose.

## Opening

```
Editor --project <a copy of this folder>
```

Open `Scenes/HandleFrame.scene`, set the camera to the pose below, and enter play mode. Work on a copy:
the editor writes its caches into the project folder.

## What the scene holds, and which container each part fills

| Part | Count | Container it fills | Lookups in one frame |
|---|---|---|---|
| Buoyant crates (`Prefabs/Crate.prefab`: a unit box with a dynamic body and `OceanBuoyancy`) | 1,024 | The buoyancy query map: one entry per crate | One find per crate, then one sweep of the map |
| The same crates with `OceanWaterInteraction` | 1,024 | The ocean's map of each interacting body's previous position: one entry per crate | One find and one write per crate |
| The same crates as movers | 1,024 | The dirty feed of the render extraction: the physics step moves each crate in every frame | One membership test in the always-refresh set per mover |
| Animated skinned foxes (`Prefabs/Fox.prefab`, the Khronos Fox with its Walk, Run and Survey clips) | 256 | The always-refresh set of the render extraction | The set is searched by the 1,024 movers above |
| Smoke emitters (`Prefabs/Smoke.prefab`, the default stack, about 8 live particles each) | 256 | The particle emitter map and the particle render caches | One find per emitter per view |
| Reflection probe, its volume holds the camera | 1 | The probe source key | One hash per frame |
| Static posts (`Prefabs/Post.prefab`) | 256 | None | None: they give the frame a static scene to extract and draw |
| Ocean, dock, sun, sky | 1 each | - | - |

The counts follow from the entries, not from a time:

- 1,024 crates make 1,024 entries in the buoyancy map and in the water interaction map, and 1,024
  movers in every frame.
- 256 foxes make a set of 256 carriers, and the 1,024 movers search it in every frame. 256 skinned
  characters is a busy town square, not a crowd.
- 256 emitters keep the particle work per emitter small: the default stack emits 8 particles a
  second that live one second each (about 2,048 live particles), so the per-emitter finds are a large
  share of the particle work.
- One probe is enough: the probe source key costs one hash per probe that holds the camera, and no
  count of probes makes that cost visible in a frame.

The scene leaves these per-frame paths unused, because no one component fills them in a steady frame:

- The morph system's map of runtime meshes: no model in the repository has morph targets.
- The order of wind volumes: only terrain grass and the tree package read the volumes.
- The order of water materials: a water body needs an ocean preset asset.
- The method callbacks of a timeline: they need a timeline asset with method tracks and a listener.
- The world's create, destroy and hook paths: a steady frame makes no structural change.

`SceneIO.HandleFrameBenchHoldsTheContentItsPoseReads` (`EngineSceneIOTests`) fails when a count in this
table drops or when the probe no longer holds the camera of the pose.

## Play mode

The crates get their physics bodies, and the foxes play their clips, only in play mode. In edit mode
the buoyancy map stays empty and no crate moves, so the always-refresh set is never searched. A
measurement of this scene reads frames in play mode. The render statistics show it:
`renderServices.extraction.feedPatchedCount` is 0 in edit mode and 1,024 in play mode.

In play mode the crates sink: they leave the camera's view within about 15 seconds and keep falling.
Start a reading after at least 30 seconds of play. From then on these stay constant: 1,024 movers in
the dirty feed, 1,024 entries in the buoyancy map and in the water interaction map, 256 carriers and
256 emitters. The crates then count as movers and map entries, not as draws. Until the sinking has
its own fix, the scene keeps the crates as they are; a fix that changes the scene regenerates it.

## Camera pose

`Poses.json` holds the pose `harbor/dock`: `position` (0, 8, -45), `yawDeg` 90 (looks along +Z) and
`pitchDeg` -12. The camera stands behind the dock, inside the probe's volume. In edit mode it looks
over the foxes and the smoke at the crates; in play mode, after the warm-up, it sees the foxes, the
smoke, the posts and the open water.

## The kind of game

The scene stands for an open-world or role-playing harbor or town: a few hundred animated characters,
about a thousand simulated props, and a few hundred effects near the player. Other kinds of game load
these containers differently and need scenes of their own:

- A strategy battle with thousands of units: thousands of animated carriers and as many movers, so
  the always-refresh set is large and is searched by every unit in every frame. Above 4,096 carriers
  the render extraction stops using the set and rebuilds every frame on its full pass.
- A flight or space scene: tens of moving bodies and effects, and a few animated characters, so every
  container is small and its cost is under the noise of a frame.

A first-person or third-person action game, and a close-up cutscene, load these containers about as
much as the flight case (a few animated characters near the camera), or as much as this scene in a
crowded town.

## Generating the scene

`generate_fixture.py` writes the scene, the four prefabs and `game.config`. The scene and the prefabs
name only content inside this project: the dock, crate and post materials and the ocean's foam and wave
normal textures are copies of the editor's examples in `Assets/Materials`, so a Player started on the
project finds them too. Edit the generator, not the scene, and run it again:

```
python generate_fixture.py
```
