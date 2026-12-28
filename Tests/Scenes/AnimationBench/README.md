# AnimationBench: the bench cells of the pose pipeline

Crowd scenes and unit costs that measure how characters get their poses: a plain clip on the body's own rig, a clip
retargeted from another rig, and an animation graph. Each later step of the pose pipeline reads the same cells before
and after its change, so its cost per frame is a difference between two builds on the same content.

## Staging

The content is generated into the build root, not committed:

```
cmake --build --preset <preset> --config <config> --target StageAnimationBench
cmake --build --preset <preset> --config <config> --target AnimationUnitCostBench
```

The project lands in `<build root>/Tests/Scenes/AnimationBench/Project`. `AnimationBenchGenerate` writes it, and
`AnimationBenchTests` checks what each scene holds.

## Content

- `Characters/Body.fbx`: the body. A skinned humanoid written by `Engine/Tests/FbxTestFiles.h`: the 22 humanoid bones
  and the leaf chains of a game rig (four bones for each finger, a twist bone in each limb, toes, jaw, tongue, eyes,
  lids and brows), 90 bones (92 after import, 270 channels in its clip). Centimeters, a T-pose, and its own clip `Walk`
  of 1 s that keys every bone about each axis in 31 keys.
- `Characters/SourceWalk.fbx`: a walk of another rig of 90 bones (other bone names, an A-pose, meters, a hip turned 90
  degrees), with no mesh. A body that plays it retargets it.
- `Clips/WalkA.fbx`, `Clips/WalkB.fbx`, `Clips/WalkC.fbx`: three walks of the body's rig, with no mesh. The keys of the
  three are equal; the cost of a sample does not depend on the key values.
- `Graphs/ThreeStates.animgraph`: a state machine of three states. The first state plays a blend space of the three
  clips; its parameter `Speed` stays at 0, between the first two samples, so it samples two clips and blends them. The
  other two states play one clip each. Each state moves to the next while the variable `Cycle` is true; here it is
  false, so the character stays in the first state.
- `Graphs/ThreeStatesCycling.animgraph`: the same graph with `Cycle` true: the character moves through the three states
  and is in a transition of 0.5 s in every frame.

Each scene has a sun, a sky, a ground plane and its own camera, at (0, 18, -24) and turned 26 degrees down, so play
mode draws through it. The camera sees every character in a view of 4:3 or wider (`AnimationBenchTests`).
The 500 characters stand on a grid of 25 columns 2 m apart, from 4 m to 42 m along +Z.
Each plays at its own speed, 0.8 to 1.2, so their clip times differ after the first frames.

| Scene | Characters |
|---|---|
| `Scenes/same_rig_clip_500.scene` | 500 bodies that play their own `Walk` |
| `Scenes/retarget_clip_500.scene` | 500 bodies that play the walk of `SourceWalk.fbx` |
| `Scenes/graph_500.scene` | 500 bodies on a graph: every third on the cycling graph, the others on the other. One entity of each clip model loads it, because a graph finds its clips only after their model loads |

## The cells

The metrics: **m1**, the CPU time in each frame of the system that makes the poses, from the CPU profiler's row of that
system (`get_cpu_profiler`, field `flat[].totalMs` of the row whose `name` is the system's registration name:
`Animation`, `HumanoidRetarget` or `AnimationGraph`); **m2**, the CPU frame time (`frameTimeMedianMs`,
`frameTimeWorstMs`); **m3**, the GPU time of the animation passes (`AnimSkinningCompute`, `RetargetFullCompute`).
m1 leaves out the palette upload: on the CPU arms it is a second m1 row, `SkinningUpload`; the GPU arms write their
palettes in the kernel. Extraction, culling and the draw are in m2 only.
Every editor cell is read in play mode in a Release build, over 600 frames after a warm-up of 120. The unit costs are
in microseconds for each operation: the median of 200 runs of 1,000 operations, so `median_ms` of a line is also the
cost of one operation in microseconds.

| Cell | Content | Arms | Read-out | Rule |
|---|---|---|---|---|
| U-s | `AnimationUnitCostBench`: the body's `Walk` sampled into local transforms | one | line `unit=U-s`, `median_ms` | P (an input) |
| U-r | `AnimationUnitCostBench`: the source walk's pose retargeted onto the body | one | line `unit=U-r`, `median_ms` | P (an input) |
| U-b | `AnimationUnitCostBench`: one `LayeredBlendNode` evaluation under an upper-body mask (Spine and below); its two inputs copy held poses | one | line `unit=U-b`, `median_ms` | P (an input) |
| U-c | `AnimationUnitCostBench`: the two held-pose copies of U-b alone, a cost of the bench; the blend costs U-b minus U-c | one | line `unit=U-c`, `median_ms` | P (an input) |
| P-500 | `same_rig_clip_500` | G: the GPU animation kernel (default). C: the CPU path, `GE_FORCE_CPU_ANIM=1` | m1 `Animation` (C: and `SkinningUpload`); m2; m3 `AnimSkinningCompute` | N |
| S-a | `retarget_clip_500` | G: the retarget kernel (default). C1: the CPU path on one thread, `GE_RETARGET_CPU=1` | m1 `HumanoidRetarget` (C1: and `SkinningUpload`); m2; m3 `RetargetFullCompute` | N, 4, 5 |
| S-d | `graph_500` | one (graphs evaluate on the CPU) | m1 `AnimationGraph` and `SkinningUpload`; m2 | G, N |

The cells that need a later step, declared now so that the step adds only content:

| Cell | Content | Needs | Read-out | Rule |
|---|---|---|---|---|
| L-1, L-4, L-16 | P-500 with 1, 4 and 16 layers of the body's rig on each character, each layer at weight 1 under one of the six built-in masks | step 1 (the layer stack) | m1 `Animation` with the layers at weight 1, and at weight 0; m2 | P, L, S (L-1) |
| S-b, arm A | S-a with one `UpperBody` layer at weight 1 on each character; the layer's clip is of the base's source rig | step 1 | m1 `HumanoidRetarget` at weight 1 and at weight 0; m2 | P, S |
| S-b, arm B | as arm A, with the layer's clip of another rig | step 1 | as arm A | P, S |
| S-c | 45 retargeted characters, 4 of them layered | step 1 | m1 `HumanoidRetarget`; m2 | N, 4 |
| R-4 | 500 retargeted characters with 4 layers: two clips of the base's source, two of another rig | step 1 | m1 `HumanoidRetarget` at weight 1 and at weight 0 | P |
| F-500 | 500 characters on their own rig in a two-clip fade | a writer of play requests that keeps each character fading | m1 `Animation`; m2; m3 | N |
| G-L | S-d with a stack of two layers over each graph character | step G1 (graph clips on the core) | m1 `AnimationGraph` at weight 1 and at weight 0 | P |
| S-e, S-e-L | S-d's graph on 500 retargeted bodies of one source; the same with two layers | step G3 (graphs on retargeted bodies) | m1 of the graph and retarget rows; m2 | P |

The rules: **N**, the frame time of a cell that a step does not serve does not rise by more than the 2 percent bar
over the base's, the control's spread stated first. **P**, the time that a layer adds for each character, (m1 at weight 1
minus m1 at weight 0) / 500, is at most 1.2 times its unit costs: U-s plus the blend (U-b minus U-c), plus U-r when its
clip is of another rig. **L**, m1(L-16) minus m1(L-4) is at most 4.4 times m1(L-4) minus m1(L-1). **S**, L-1 and S-b
at or under 4 ms of m1. **4** and **5**, the retarget kernel's fate and which side bounds the frame, read S-a's arms.
**G**, the graph program's m1 against the tree's on S-d.
