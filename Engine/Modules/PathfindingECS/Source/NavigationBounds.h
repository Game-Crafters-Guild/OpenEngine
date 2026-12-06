#pragma once

#include "Mathematics/WorldBounds.h"
#include "Mathematics/WorldPosition.h"

namespace GameEngine::PathfindingECS
{

// The axis-aligned box a surface covers, in world meters. Empty: it covers no ground (no X or Z extent,
// or nothing to fit to).
struct NavigationBounds
{
    Mathematics::WorldBounds Box;
    bool Empty = true;

    void Include(const Mathematics::WorldPosition& point);
};

} // namespace GameEngine::PathfindingECS
