#pragma once

#include "Mathematics/WorldPosition.h"

namespace GameEngine
{

/// The Scene View camera: its exact world position, its yaw and pitch in degrees (yaw 0 looks along +X,
/// yaw 90 along +Z), its orbit distance and its 2D mode.
struct SceneViewCameraPose
{
    Mathematics::WorldPosition Position;
    float YawDeg;
    float PitchDeg;
    float Distance;
    bool Is2D = false;
};

} // namespace GameEngine
