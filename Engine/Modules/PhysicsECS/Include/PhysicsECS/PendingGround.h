#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::PhysicsECS
{

/// An area whose ground is asked for and has no collider yet: a terrain page that loads, or a whole terrain whose
/// heights load. The physics step holds what falls towards it (GroundHold).
struct PendingGroundArea
{
    /// The middle of the area on AxisX and AxisZ, as high as its ground can be.
    Mathematics::WorldPosition Top;
    Mathematics::Vector3 AxisX{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 Up{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 AxisZ{0.0f, 0.0f, 1.0f};
    float32 HalfSizeX = 0.0f;
    float32 HalfSizeZ = 0.0f;
    /// How far under Top its ground can be, in meters.
    float32 Depth = 0.0f;

    bool Contains(const Mathematics::WorldPosition& place) const;
};

/// Replaces the pending ground of `world`. The terrain gives it once in each frame, before the steps, on the main thread.
void SetPendingGround(ECS::World& world, std::span<const PendingGroundArea> areas);

} // namespace GameEngine::PhysicsECS
