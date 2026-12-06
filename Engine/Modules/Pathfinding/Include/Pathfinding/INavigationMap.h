#pragma once

#include "Pathfinding/PathfindingTypes.h"

namespace GameEngine::Pathfinding
{

class PathBuffer;

class INavigationMap
{
public:
    virtual ~INavigationMap() = default;

    virtual PathStatus FindPath(const PathRequest& request, PathBuffer& pathBuffer, PathHandle& outPath) const = 0;

    // Whether the map serves the point. What `radius` means depends on the map: on a navigation
    // mesh it is a search tolerance (a point up to `radius` from the mesh is navigable, so a larger
    // radius accepts more); on a grid it is a body's clearance (a disc of `radius` around the point
    // must keep clear of every blocked cell and the grid's edge, so a larger radius accepts less).
    // A radius of 0 asks only whether the point lies on the map's walkable area on either; on a
    // mesh it also bounds the height, so the point must sit at the mesh's own height.
    virtual bool IsPointNavigable(const Mathematics::WorldPosition& point, float32 radius) const = 0;

    virtual bool GetClosestNavigablePoint(const Mathematics::WorldPosition& point, float32 searchRadius,
                                          Mathematics::WorldPosition& outPoint) const = 0;

    virtual bool Raycast(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                         Mathematics::WorldPosition& outHit) const = 0;
};

} // namespace GameEngine::Pathfinding
