#pragma once

// The tests' mirror of miniaudio's listener look-at (ma_spatializer_get_relative_position_and_direction):
// axisX = normalize(cross(look, up)), or world +X when look is parallel to up; a left-handed
// listener negates axisX.

#include "Mathematics/Vector3.h"

namespace AudioTestSupport
{

/// Listener-space X of a world-space offset: positive X is the right ear.
inline float ListenerSpaceX(const GameEngine::Mathematics::Vector3& look,
                            const GameEngine::Mathematics::Vector3& up,
                            const GameEngine::Mathematics::Vector3& offset,
                            bool leftHanded)
{
    using GameEngine::Mathematics::Vector3;
    Vector3 axisX = Vector3::Cross(look, up).NormalizeOr(Vector3(1.0f, 0.0f, 0.0f));
    if (leftHanded)
        axisX = axisX * -1.0f;
    return Vector3::Dot(axisX, offset);
}

} // namespace AudioTestSupport
