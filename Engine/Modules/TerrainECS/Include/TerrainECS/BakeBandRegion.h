#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

// One inclusive sample rectangle [MinX, MaxX] x [MinZ, MaxZ] of a bake pass.
struct BakeBandRegion
{
    int32 MinX = 0;
    int32 MinZ = 0;
    int32 MaxX = 0;
    int32 MaxZ = 0;
};

} // namespace GameEngine::TerrainECS
