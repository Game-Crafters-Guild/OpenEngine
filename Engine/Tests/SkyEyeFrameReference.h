#pragma once

#include "Mathematics/Vector3.h"

#include <cmath>

namespace GameEngine::Tests
{
/// The horizon frame of a sky-view eye: east, up and north as unit vectors. A CPU reference of
/// GE_SkyEyeFrame (Includes/sky_eye_frame.glsl), which IblShaderContract pins to the same rule.
struct SkyEyeFrame
{
    Mathematics::Vector3 East{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 Up{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 North{0.0f, 0.0f, 1.0f};
};

/// The frame of an eye whose local up is `eyeUp`: north toward +Z, or toward +X where the up is within
/// 0.98 of the Z axis; east is up x that axis.
inline SkyEyeFrame ResolveSkyEyeFrame(const Mathematics::Vector3& eyeUp)
{
    using Mathematics::Vector3;
    SkyEyeFrame frame;
    frame.Up = eyeUp.NormalizeOr(Vector3(0.0f, 1.0f, 0.0f));
    const Vector3 northReference = std::fabs(frame.Up.z) > 0.98f ? Vector3(1.0f, 0.0f, 0.0f) : Vector3(0.0f, 0.0f, 1.0f);
    frame.East = Vector3::Cross(frame.Up, northReference).NormalizeOr(Vector3(1.0f, 0.0f, 0.0f));
    frame.North = Vector3::Cross(frame.East, frame.Up);
    return frame;
}
} // namespace GameEngine::Tests
