#pragma once

// The Ground script API: the exact height of the terrain under a place. Every marked declaration is generated
// into the C# class Ground; a native script calls the same functions. Positions and heights are in meters, +Y is
// up. Main thread.

#include "Mathematics/WorldPosition.h"

#include <cstdint>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::TerrainECS::Script
{

/// What TryGetHeight knows about the ground at a place.
// @ge-script
enum class GroundHeightState : std::uint8_t
{
    /// The height is on its way. Ask again on a later frame.
    Loading = 0,
    /// The height is there, and it is exact.
    Ready = 1,
    /// No terrain covers the place.
    NoGround = 2,
    /// The terrain has no exact height to give there. The engine log says why, or no heightmap is picked. A read that
    /// failed is tried again, so a later question can still get the height.
    Failed = 3,
};

/// The ground at a place.
// @ge-script
struct GroundHeight
{
    /// The place, moved onto the ground. Zero while State is not Ready.
    Mathematics::WorldPosition Point;
    /// On a flat terrain, the Y of Point. On a planet, the height above the planet's radius.
    float Height = 0.0f;
    /// Whether the height is there, and if not, whether to ask again.
    GroundHeightState State = GroundHeightState::Loading;
};

/// The exact height of the terrain at a place. It never waits; ask again while State is Loading. True when the
/// height is there. A call that finds no height makes the terrain load it, so a later call has it. It answers for the
/// terrain only, not for a mesh on it.
// @ge-script @ge-script-try @ge-context
bool TryGetHeight(ECS::World& world, Mathematics::WorldPosition place, GroundHeight& ground);

} // namespace GameEngine::TerrainECS::Script
