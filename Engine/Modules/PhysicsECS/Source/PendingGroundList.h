#pragma once

#include "PhysicsECS/PendingGround.h"

namespace GameEngine::PhysicsECS
{

/// The pending ground of `world`, the same for each step of a frame. Empty when all ground is built, and for a world to
/// which no terrain gives a list.
std::span<const PendingGroundArea> GetPendingGround(const ECS::World& world);

/// The area whose ground is pending at `place`, or null when there is none.
const PendingGroundArea* FindPendingGround(const ECS::World& world, const Mathematics::WorldPosition& place);

} // namespace GameEngine::PhysicsECS
