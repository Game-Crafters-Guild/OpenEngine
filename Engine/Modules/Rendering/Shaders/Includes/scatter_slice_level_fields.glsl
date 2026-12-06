// The level inputs of one scatter slice: the one field list of the block at binding 14 of
// draw_command_scatter.comp and of its C++ mirror (Rendering/Core/ScatterSliceLevel.h).
// Each includer defines GE_SLICE_LEVEL_FLOAT(name) and GE_SLICE_LEVEL_UINT(name) first; no include guard.
GE_SLICE_LEVEL_FLOAT(projScaleY)                  //  0 |proj[1][1]|; <= 0 selects LOD0 and turns the size cull off
GE_SLICE_LEVEL_FLOAT(lodBiasGlobal)               //  4 log2; positive keeps detail
GE_SLICE_LEVEL_UINT(forceLod)                     //  8 the level to force, or GE_LOD_AUTO_SELECT
GE_SLICE_LEVEL_FLOAT(smallCullCoverage)           // 12 size cull in coverage units; 0 is off (camera slices only)
GE_SLICE_LEVEL_FLOAT(sseThresholdToCoverage)      // 16 2 * budgetPx / viewportHeight; <= 0 keeps detail
GE_SLICE_LEVEL_FLOAT(sseThresholdToCoverageTight) // 20 the same for the tight (skinned and character) class
GE_SLICE_LEVEL_FLOAT(lodHysteresisBand)           // 24 dwell band fraction; 0 is off, and binding 10 is then not read
GE_SLICE_LEVEL_FLOAT(densityToCoverage)           // 28 coverage one sqrt(triangles / pi) needs, 2 / (H * sqrt(D)); 0 is off
GE_SLICE_LEVEL_FLOAT(densityToRadius)             // 32 biased radius in meters one sqrt(triangles / pi) needs, texel / sqrt(D); 0 is off
GE_SLICE_LEVEL_FLOAT(clipWPerDistance)            // 36 |proj[2][3]|: 1 perspective, 0 orthographic; coverage divides by distance * this + clipWConstant
GE_SLICE_LEVEL_FLOAT(clipWConstant)               // 40 |proj[3][3]|: 0 perspective, 1 orthographic
GE_SLICE_LEVEL_FLOAT(pixelsToCoverage)            // 44 coverage of a radius of 1 px, 2 / viewportHeight; 0 turns the far form off
GE_SLICE_LEVEL_FLOAT(farTexelWorldSize)           // 48 a directional cascade's texel in meters: far where radius <= match x this; 0 off
