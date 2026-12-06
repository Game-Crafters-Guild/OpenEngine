#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

// True when GE_TERRAIN_TILE_DEBUG is set. The variable is read once per process.
bool IsTileStreamDebugEnabled();

// The frame index the GE_TERRAIN_TILE_DEBUG lines print: Application::GetFrameCount, or 0 when no
// Application runs.
uint64 TileDebugFrameIndex();

} // namespace GameEngine::TerrainECS
