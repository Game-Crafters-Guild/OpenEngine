#pragma once

#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// What the normal remakes after a Height Scale edit did for one tiled terrain in its newest streaming update.
/// TileStreamingManager sets the counts at each update, so a terrain at rest reads all zeros.
struct TerrainNormalRemakeCounts
{
    /// Remake jobs started: each shares one tile's heights and makes its normal (a Coarse tile: its stand-in) on the
    /// job pool.
    uint32 JobsStarted = 0;
    /// Remade normals applied to their tiles, each marked for one whole upload.
    uint32 NormalsApplied = 0;
    /// Tiles whose normal waits for a remake at the end of this update.
    uint32 TilesWaiting = 0;
    /// Waiting tiles that this update's scan for jobs to start read. The scan runs only when a waiting tile can be free
    /// to start, and in each update while the edit upload of a waiting tile is due; else it reads none.
    uint32 TilesScanned = 0;
};

} // namespace GameEngine::TerrainECS
