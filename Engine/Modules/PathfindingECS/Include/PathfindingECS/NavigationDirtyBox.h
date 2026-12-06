#pragma once

#include "ECS/ECS.h"
#include "Mathematics/WorldBounds.h"

namespace GameEngine::PathfindingECS
{

/// A box that Navigation::MarkDirty queued for the mesh surface on `Surface`, in world meters.
struct NavigationDirtyBox
{
    ECS::EntityHandle Surface;
    Mathematics::WorldBounds Box;
};

} // namespace GameEngine::PathfindingECS
