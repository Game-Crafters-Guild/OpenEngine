#pragma once

// The frame grid of a far representation on the CPU: where the bake places each view. The shaders find
// frames with Shaders/Includes/octahedral_frames.glsl; these functions take the same steps, and
// OctahedralFramesTests pins the two to each other.

#include "Mathematics/Geometry.h"
#include "Mathematics/Types.h"

#include <cmath>
#include <cstdint>

namespace GameEngine::Engine::Renderer
{

/// Above this |Forward.y| a frame takes +Z, not +Y, as the reference for its up axis
/// (kFarFrameUpReferenceLimit in octahedral_frames.glsl).
inline constexpr float kFarFrameUpReferenceLimit = 0.999f;

/// The axes of a frame's view, left-handed: Forward points from the eye toward the model.
struct FarFrameAxes
{
    Mathematics::Vector3 Right;
    Mathematics::Vector3 Up;
    Mathematics::Vector3 Forward;
};

/// The direction from the model's center toward the eye of frame (column, row) of a frameCount x
/// frameCount grid, in the model's frame (GE_FarFrameDirection).
inline Mathematics::Vector3 FarFrameDirection(uint32_t column, uint32_t row, uint32_t frameCount)
{
    const float count = static_cast<float>(frameCount);
    return Mathematics::OctahedralDecode(Mathematics::Vector2((static_cast<float>(column) + 0.5f) / count,
                                                              (static_cast<float>(row) + 0.5f) / count));
}

/// The view axes of the frame whose eye lies along the unit `direction` (GE_FarFrameAxesFor).
inline FarFrameAxes FarFrameAxesFor(const Mathematics::Vector3& direction)
{
    FarFrameAxes axes;
    axes.Forward = direction * -1.0f;
    const Mathematics::Vector3 reference = std::fabs(axes.Forward.y) > kFarFrameUpReferenceLimit
                                               ? Mathematics::Vector3(0.0f, 0.0f, 1.0f)
                                               : Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    axes.Right = Mathematics::Vector3::Cross(reference, axes.Forward).Normalize();
    axes.Up = Mathematics::Vector3::Cross(axes.Forward, axes.Right);
    return axes;
}

} // namespace GameEngine::Engine::Renderer
