#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
/// The state of a world that Play takes at entry and puts back at Stop: what World::SerializeWorld holds, and the
/// override records of the prefab instances, which the scene code keeps beside the world.
struct WorldSnapshot
{
    std::vector<std::uint8_t> Bytes; // empty: no capture
    FastHashMap<ECS::EntityHandle, std::vector<std::string>, ECS::EntityHandleHash> OverrideRecords; // line keys
};

/// Main thread.
WorldSnapshot CaptureWorldSnapshot(ECS::World& world);

/// Makes `world` the one that CaptureWorldSnapshot saw. The scene lines and the override records that it got since then
/// go: a script reload during Play keeps values of the running game in them. A kept line whose field is there now
/// applies (ResolveKeptComponents), and a value whose field is gone stays as a line (KeepStoredValues). A damaged
/// snapshot is refused with an error in the log, and `world` stays as it is. The points of its splines come back only
/// in a program that calls SplineService::KeepReleasedSplinesOf for `world`. Main thread.
void RestoreWorldSnapshot(ECS::World& world, const WorldSnapshot& snapshot);
} // namespace GameEngine::Scene
