#pragma once

#include "Rendering/Core/LodSelectConstants.h"

#include <algorithm>

namespace GameEngine::Rendering
{

/// The projection terms that level-of-detail coverage reads: coverage = radius * ScaleY / clip w, where clip w
/// is the distance in a perspective view and 1 in an orthographic view. Includes/lod_select.glsl
/// (ge_SliceCoverage) computes the same value on the GPU.
struct LodProjection
{
    float ScaleY = 0.0f;           ///< |proj[1][1]|. 0 selects LOD0 and turns the size cull off.
    float ClipWPerDistance = 1.0f; ///< |proj[2][3]|: 1 for a perspective view, 0 for an orthographic view.
    float ClipWConstant = 0.0f;    ///< |proj[3][3]|: 0 for a perspective view, 1 for an orthographic view.

    /// The coverage of a sphere of `worldRadius` meters at `distance` meters from the eye.
    float Coverage(float worldRadius, float distance) const
    {
        return worldRadius * ScaleY / std::max(distance * ClipWPerDistance + ClipWConstant,
                                              static_cast<float>(GE_LOD_MIN_CLIP_W));
    }
};

} // namespace GameEngine::Rendering
