#pragma once

// The Wind script API: what a game reads of the scene's wind. Every marked declaration is generated into
// the C# class Wind; a native script calls the same functions. Velocities are in meters per second in world
// axes. A game sets the wind on the scene's SceneWind component.

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::WindECS::Script
{

/// The steady wind at a point and how gusty the air is there.
// @ge-script
struct WindSample
{
    /// The steady wind, without the gust, in meters per second in world axes.
    Mathematics::Vector3 Velocity;
    /// From 0 to 1: the share of the speed that rises and falls there.
    float Gustiness = 0.0f;
};

/// The wind at a point now, in meters per second in world axes: the scene's wind at the point's height
/// with the gust of this moment. Use it for what the wind pushes: a sail, a flag, smoke, a thrown object.
// @ge-script @ge-context @ge-engine-thread
Mathematics::Vector3 SampleNow(ECS::World& world, Mathematics::WorldPosition point);

/// The steady wind at a point, without the gust, and how gusty the air is there. Use it for what follows
/// the wind slowly: the sound of the wind, a weather display, the sea.
// @ge-script @ge-context @ge-engine-thread
WindSample SampleMean(ECS::World& world, Mathematics::WorldPosition point);

} // namespace GameEngine::WindECS::Script
