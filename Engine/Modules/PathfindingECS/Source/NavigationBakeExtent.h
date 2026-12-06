#pragma once

#include "Types/Types.h"

namespace GameEngine::PathfindingECS
{

// What a bake of a surface lays over its bounds: mesh tiles in Mesh mode, grid cells in Grid mode,
// along X and Z. Zero when the cell size is not positive. The one count the bake and
// Navigation::BakeUnitCount share.
struct NavigationBakeExtent
{
    uint32 X = 0;
    uint32 Z = 0;

    uint64 Count() const { return static_cast<uint64>(X) * Z; }
};

} // namespace GameEngine::PathfindingECS
