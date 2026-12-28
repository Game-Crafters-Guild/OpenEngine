#pragma once

#include "Types/Types.h"

#include <chrono>

namespace GameEngine::TerrainECS
{

/// Configuration shared by TerrainExtractionSystem's CameraTeleportWindow and TileStreamingManager.
struct StreamingConfig
{
    float32 IntegrationBudgetMs = 1.0f;    // Max main-thread time per frame for tile integration
    float32 TeleportThreshold = 2000.0f;   // 3D camera jump in meters that starts teleport mode in CameraTeleportWindow
    // Unscaled time after a jump that CameraTeleportWindow holds teleport mode for tiles and pages.
    std::chrono::duration<float32> TeleportFullDetailWait = std::chrono::milliseconds(500);
    uint32 MaxConcurrentJobs = 8;          // Max simultaneous tile generation jobs
    float32 IntegrationBudgetMsTeleport = 4.0f; // Higher budget during teleport for fast coarse loading
    // Max finished tiles one Update takes into the set, at least 1. The extraction uploads the maps of each one whole in
    // that frame (three maps of up to 1025 x 1025 texels, 12.6 MB), so this bounds the uploads that streaming starts.
    uint32 TilesIntegratedPerFrame = 2;
    uint32 TilesIntegratedPerFrameTeleport = 4;
    uint32 CoarseResolution = 129;         // Coarse LOD heightfield resolution
    float32 UnloadHysteresis = 1.5f;       // Unload radius = streaming radius * this
    // After a height scale edit, the unscaled time the new scale holds before the normal remake jobs start, so a drag of
    // the field starts no job while it writes. Update counts it in its deltaTime.
    std::chrono::duration<float32> NormalRemakeQuietTime = std::chrono::milliseconds(100);
    uint32 NormalRemakesStartedPerFrame = 2; // Each start submits one job that shares the tile's heights
    uint32 NormalRemakesTakenPerFrame = 2;   // Each remade normal taken re-uploads one whole tile
};

} // namespace GameEngine::TerrainECS
