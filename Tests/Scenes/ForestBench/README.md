# ForestBench: generated forest benchmark scenes

Forests of masked-leaf trees for measuring the cost of level choice, culling and the masked path
before and after a change, with the same content and camera poses on every machine.

## Staging

The content is generated into the build root, not committed:

```
cmake --build --preset <preset> --config <config> --target StageForestBench
cmake --build --preset <preset> --config <config> --target StageForestBench400k   # optional, adds 74 MB
```

The project lands in `<build root>/Tests/Scenes/ForestBench/Project` (for example
`build/vs2026-x64-local/Tests/Scenes/ForestBench/Project`). The generator, `ForestBenchGenerate`, gives the
same bytes on every platform; `ForestBenchTests` pins the hash of every generated file.

## Opening

```
Editor --project <build root>/Tests/Scenes/ForestBench/Project
```

Then open one scene from `Assets/Scenes/`. The editor opens one scene per process for a measurement.

| Scene | Trees | Models |
|---|---|---|
| `forest_one_1000`, `forest_one_10000`, `forest_one_100000` | 1,000 to 100,000 | `tree_v0` only |
| `forest_mixed_1000`, `forest_mixed_10000`, `forest_mixed_100000` | 1,000 to 100,000 | all seven, picked per tree |
| `forest_sparse_1000`, `forest_sparse_10000` | 1,000 and 10,000 | `tree_v0` with the sparse leaf texture |
| `forest_swaying_10000` | 10,000 | `tree_v0` with swaying leaves, under one global Wind Volume at 8 m/s |
| `forest_one_400000` (StageForestBench400k) | 400,000 | `tree_v0` only |

Trees stand on a 6 m grid centered on the origin, each moved by up to 1.5 m, with a random turn and a
scale of 0.85 to 1.15. Every scene has one sun with four shadow cascades, a sky and a ground plane.

`forest_swaying_10000` holds the trees of `forest_one_10000` at the same places, and uses the poses of the
10,000 tree layout. It measures what moving leaves cost the sun's shadow cascades. A material that moves its
vertices makes its trees dynamic shadow casters, so a cascade that holds them draws again while the camera
stands still. Compare it with `forest_one_10000` at the same pose. The leaves move by the shader graph
`Materials/LeavesSwaying.glsl`: a **Wind Sway** node offsets each vertex by 0.01 x its height in the mesh
(about 0.2 m at the top of the crown) at 1.5 radians per second, along the tree's own X axis. The node does
not read the Wind Volume, so the leaves move with the volume's speed at 0 too. The bark does not move.

Two more scenes hold content for the size cull and for shadow casters in each cascade:

| Scene | Content |
|---|---|
| `props_size_cull` | Rows of small objects at the distances where they are 3, 2, 1.5, 1.2 and 1 px across (below) |
| `building_cascades` | One building with fine roof detail and rows of small casters on open ground, seen from a pose in each cascade and one on the boundary of cascades 0 and 1 |

The pixel sizes are the projected diameter of each object's bounding sphere, the measure the size cull
reads, in a view 1080 px tall with a vertical field of view of 60 degrees. A view of another height H
sees each size times H / 1080; `get_camera` reports the Scene View's height as `viewportHeightPx`.

## Content

- `tree_v0` to `tree_v5`: 18,744 triangles each (bark 3,144, leaf cards 15,600) at level 0.
  `tree_v0` holds the authored levels `Bark_LOD1` to `Bark_LOD3` and `Leaves_LOD1` to `Leaves_LOD3`,
  so its impostor's match check compares against the generator's coarsest level. The importer makes
  the coarser levels of `tree_v1` to `tree_v5`.
- `tree_authored`: another tree shape with the same authored levels.
- `Trees/bark.png` is opaque. `Trees/leaf_dense.png` covers about 60% of its pixels and
  `Trees/leaf_sparse.png` about 13%; `Materials/Leaves.material` and `Materials/LeavesSparse.material`
  use them with alpha mask and a cutoff of 0.5. `Materials/LeavesSwaying.material` draws the dense
  texture through the graph `Materials/LeavesSwaying.glsl`, with the same mask.
- Every prefab's root carries the far mark of its model, as a model dragged into a scene does, and
  `AssetDatabase.assetdb` sets **Impostor** on for the seven models, so every tree asks for its impostor.
- `tree_v0` with `Materials/Leaves.material`, the tree of the `forest_one_*` scenes: its coarsest level
  has 1,642 triangles, so its impostor's switch size is 91.4 px. The match check limits it to
  **54.4 px** at the Default preset (the brightness check fails at 64.7 px); the Loose preset matches
  at 91.4 px. So at Default the impostor of each tree of `forest_one_*` is used below 54.4 px, and its
  LODs draw above it. A size is the tree's diameter on screen in pixels, in a view of any height: in a
  taller view, a tree reaches the size farther away.
- `Props/crate.glb` (a 0.5 m box), `Props/pole.glb` (2.5 m tall, 0.12 m across) and `Props/lamp.glb`
  (a 0.3 m box) draw with `Materials/Prop.material` (dark grey) and `Materials/Lamp.material` (the same
  grey, emissive at 100,000 nits: a lamp is an emissive box, not a light). The importer makes their
  coarser levels.
- `Props/building.glb`: a 12 m x 15 m x 12 m block with two ledges that shade the wall below them, 96
  fins 0.12 m thin along the roof edges and a lattice mast 8 m tall, 1,620 triangles. The authored
  levels `Building_LOD1` to `Building_LOD3` keep the block and the ledges and drop fine detail: half the
  fins and mast braces, then a quarter of the fins and no braces, then no fins and no mast (36
  triangles). `Materials/Building.material` is light grey.

## Camera poses

`Poses.json` holds, for each forest size, the still poses `inside`, `edge`, `overview` and `away` and
the flights `walk` and `over` (240 steps each). A pose is a `set_camera` argument: `position`,
`yawDeg` (90 looks along +Z) and `pitchDeg`. The file is
`{"layouts": {"<trees>": {"halfExtent": H, "poses": {"<name>": <pose>}, "flights": {"<name>":
{"from": <pose>, "to": <pose>, "steps": N}}}}}`. The scene benchmark driver reads them:

```
node Tools/Benchmarks/Rendering/perf-bench/bench.mjs --port <port> --skip-spawn --no-play \
    --poses <build root>/Tests/Scenes/ForestBench/Project/Poses.json --pose 10000/inside
```

`--flight 10000/walk` moves the camera one flight step per sample instead.

The layouts `props_size_cull` and `building_cascades` hold the poses of the two other scenes
(`--pose props_size_cull/sizes`).

`props_size_cull/sizes` stands at 1.7 m and looks along +Z. Each kind has five rows of three objects,
one column per row, 4 degrees apart, from left to right in the order below. Distances are along the
ground to the row's middle object:

| Kind | Bounding sphere radius | 3 px | 2 px | 1.5 px | 1.2 px | 1 px |
|---|---|---|---|---|---|---|
| Sapling: `tree_v0` at a scale of 0.12, sized by its leaves | 1.30 m | 813 m | 1,219 m | 1,626 m | 2,032 m | 2,439 m |
| Pole | 1.25 m | 781 m | 1,172 m | 1,562 m | 1,953 m | 2,344 m |
| Crate | 0.43 m | 270 m | 405 m | 540 m | 675 m | 810 m |
| Lamp | 0.26 m | 162 m | 243 m | 324 m | 405 m | 486 m |

A size cull of 1.5 px keeps the 3 and 2 px rows, meets the 1.5 px row on its edge and drops the 1.2
and 1 px rows. The flight `props_size_cull/retreat` moves the eye from `sizes` 400 m back along -Z in
240 steps: every row gets smaller, and at the last step the 1.5 px rows are 1.23 (sapling), 1.20
(pole), 0.86 (crate) and 0.69 px (lamp) across. Every object stays inside the Scene View's default far
clip of 3,000 m at every step; the farthest is 2,814 m away at the last. A full-size tree is 1.5 px
across only at about 13.6 km.

The `building_cascades` poses look at the building's middle along one bearing, from the side where
its shadow falls across the view onto open ground. Their cascade splits were read in a 16:9 view with
a vertical field of view of 60 degrees and the default shadow settings (2,048 texel cascades, shadows
to 200 m); a 1920 x 1080 view has the same frustum. The building's footprint reaches about 9 m
toward and away from the eye:

| Pose | Ground distance | Cascades end at | Building in | Texel of that cascade |
|---|---|---|---|---|
| `cascade0` | 20 m | 31 / 61 / 111 / 200 m | cascade 0, 2 m inside its end | 4.3 cm |
| `boundary01` | 34 m | 34 / 65 / 114 / 200 m | the end of cascade 0 crosses its middle | 4.3 and 7.8 cm |
| `cascade1` | 54 m | 39 / 70 / 119 / 200 m | cascade 1, 6 m from each end | 9.4 cm |
| `cascade2` | 106 m | 51 / 83 / 130 / 200 m | cascade 2, 13 m from each end | 15.6 cm |
| `cascade3` | 170 m | 65 / 97 / 140 / 200 m | cascade 3, 20 m from each end | 21.9 cm |

The fins (12 cm) are thinner than a texel from `cascade2` on, so a coarser caster level changes the
shadow's outline there first. Beside the building, on the side away from its shadow and at its depth
in every pose, stand three crates per cascade scaled so their bounding spheres are 0.5, 1 and 2
texels of that cascade across (the texel of the cascade's own pose, above): a caster cull of 1 texel
drops the first and keeps the last. A wider or narrower view moves the splits.

No test reads the splits from the renderer. After a change to the cascade fit, read them again at each
pose: `get_render_stats` gives each cascade's `split` and `orthoHalfExtent` under
`renderServices.cascadedShadows`, and a texel is 2 x `orthoHalfExtent` / 2,048, the `resolution` of the
pipeline's `ShadowMap` node. Move a pose, or `kCascadeTexelWidths` in `PropLayout.h`, to match.
