// The GPU level-selection constants, once, as include guards and #defines that C++ and GLSL both
// compile. GPUScene.h and MeshLODThresholds.h wrap them; a shader includes this file by a path
// relative to its source, before Includes/lod_select.glsl.
#ifndef GE_LOD_SELECT_CONSTANTS_H
#define GE_LOD_SELECT_CONSTANTS_H

// Levels per mesh row, LOD0 included.
#define GE_LOD_MAX_LEVELS 8u

// GPUMesh.lodFlags: bits 0..7 mark slot k's threshold as screen-space-error normalized; bit 8 marks the tight
// (skinned and character) class, which takes the tighter per-view factor; bit 9 marks the far quad row of a far
// form, which draws level 0 while the far decision holds and nothing otherwise. Bits 13..31 are not used here.
#define GE_LOD_SSE_SLOT_MASK 0xFFu
#define GE_LOD_TIGHT_CLASS_BIT 0x100u
#define GE_LOD_FAR_QUAD_BIT 0x200u
// GPUMesh.lodFlags bits 10..12: the count of the error-only levels at the end of the chain. The level scan applies the
// density need only to the levels before them, so an error-only level is reached by its error switch point only.
#define GE_LOD_ERROR_ONLY_SHIFT 10u
#define GE_LOD_ERROR_ONLY_MASK 0x7u

// The two selections of a row with far terms that draw nothing: a part of a far model while the
// model is far, and the far quad row while it is near. Both are above every level and fit the
// 4-bit level fields of the fade state.
#define GE_LOD_HISTORY_NEAR 0xDu
#define GE_LOD_HISTORY_FAR 0xEu

// The forced-level value that forces no level: each instance selects its own level by coverage.
#define GE_LOD_AUTO_SELECT 0xFFFFFFFFu

// The forced-level value that forces the far form: every row of a far model takes its far form in each slice that
// can show one, and every other row selects its level by coverage. Like a forced level, it turns off the fade and
// the dwell band.
#define GE_LOD_FORCE_FAR 0xFFFFFFFEu

// The highest coverage at which a screen-space-error slot may switch.
#define GE_LOD_THRESHOLD_CEIL 0.5

// A slot that is not below its predecessor is pulled to the predecessor times this factor.
#define GE_LOD_THRESHOLD_DESCEND_FACTOR 0.5

// The smallest clip w that level-of-detail coverage divides by, so an eye at a mesh's center
// gives a finite coverage.
#define GE_LOD_MIN_CLIP_W 1e-4

#endif
