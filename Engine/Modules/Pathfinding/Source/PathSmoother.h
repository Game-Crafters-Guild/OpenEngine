#pragma once

#include "Pathfinding/GridMap.h"
#include "Pathfinding/PathfindingTypes.h"

#include <vector>

namespace GameEngine::Pathfinding
{

// Simplifies a grid path by removing the points between two points that an agent of the path's radius passes
// straight between. A shortcut keeps the radius from blocked cells (IsSegmentClear) and from each cell that holds
// a standing body of an agent other than `excludeAgentId` live at `currentTime`, also a cell the solve did not read.
class PathSmoother
{
public:
    // Smooths the path in-place. Returns the new point count.
    // The input points are the world points of GridMap::FindPath; the segment tests read them as offsets
    // from the grid's origin.
    static uint32 Smooth(const GridMap::ReadView& grid, std::vector<Mathematics::WorldPosition>& points, float32 agentRadius,
                         uint32 excludeAgentId, float32 currentTime);
};

} // namespace GameEngine::Pathfinding
