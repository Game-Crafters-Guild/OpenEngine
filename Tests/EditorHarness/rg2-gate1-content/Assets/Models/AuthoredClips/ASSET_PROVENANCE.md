# Asset provenance

| Asset | Source | License | Public redistribution |
|---|---|---|---|
| `RigidNodeClips.gltf` | Authored for the engine's tests: four nodes with no skin (`Base` holds `Arm` and `Lid`, `Arm` holds `Claw`), one box mesh each, and two node clips. `Swing` (2 s, 9 keys) turns `Arm` about Z by 40° × sin(πt) and `Claw` about Y by 90° × sin²(πt/2). `Lift` (1 s, 5 keys) moves `Lid` to y = 0.15 + 0.3 × sin(πt). | The repository's license | Allowed |
| `MorphWeightClip.gltf` | Authored for the engine's tests: the node `Blob` draws one quad with the morph target `Bulge` (its two top vertices move 0.5 m along +Y) at weight 0. The clip `Pulse` (1 s) keys the target's weight 0, 1, 0. | The repository's license | Allowed |

Both files embed their buffers as base64 data URIs. A script outside the repository wrote the float buffers from the values in this table. `GltfImportTests` reads each file and checks its nodes, meshes, morph target and clips.
