#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// The lowest and the highest height over a region. A height function's range is in meters. A holder
/// whose name says Normalized holds normalized heights (meters divided by the terrain's height scale).
struct TerrainHeightRange
{
    float32 Min = 0.0f;
    float32 Max = 0.0f;
};

} // namespace GameEngine::TerrainECS
