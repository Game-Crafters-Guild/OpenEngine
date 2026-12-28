#pragma once

#include "Types/Types.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

/// A value that changes with the content that a scene save writes from a world: two equal marks have no recorded change
/// between them. It sees each entity and component write that the world records, and each edit of a spline's points. It
/// does not see a write through a pointer that was taken before the first mark, or a table of names beside the world.
struct SavedContentMark
{
    uint64 WorldId = 0;     // World::GetWorldId
    uint64 NewestWrite = 0; // the newest version of a column that a save reads (ECS/ChangeFilter.h)
    uint64 EntityCount = 0; // an entity that leaves the world changes no version
    uint64 SplineEdits = 0; // SplineECS::SplineService::GetEditEpoch

    bool operator==(const SavedContentMark&) const = default;
};

/// Reads one version for each chunk column of `world` and no entity. Main thread, outside a system update.
SavedContentMark ReadSavedContentMark(const ECS::World& world);

} // namespace GameEngine::Scene
