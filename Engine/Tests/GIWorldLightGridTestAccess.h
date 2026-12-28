#pragma once

// Test-only seam onto private internals of GIWorldLightGrid. Friended by GIWorldLightGrid.

#include "Engine/Rendering/GIWorldLightGrid.h"

#include <cstdint>
#include <span>

namespace GameEngine::Engine::Renderer
{

struct GIWorldLightGridTestAccess
{
    static void SetTier(GIWorldLightGrid& grid, GIWorldLightGrid::Tier tier)
    {
        grid.SetTier(tier);
    }

    static GIWorldLightGrid::Tier GetTier(const GIWorldLightGrid& grid)
    {
        return grid.GetTier();
    }

    static GIWorldLightGrid::TierConfig GetConfig(const GIWorldLightGrid& grid)
    {
        return grid.GetConfig();
    }

    static GIWorldLightGrid::TierConfig ConfigForTier(GIWorldLightGrid::Tier tier)
    {
        return GIWorldLightGrid::ConfigForTier(tier);
    }

    static uint64_t GetCellIndicesBytes(const GIWorldLightGrid& grid)
    {
        return grid.GetCellIndicesBytes();
    }

    static uint64_t GetCellMetaBytes(const GIWorldLightGrid& grid)
    {
        return grid.GetCellMetaBytes();
    }

    static uint64_t GetPerWorldGpuBytes(const GIWorldLightGrid& grid)
    {
        return grid.GetPerWorldGpuBytes();
    }

    static uint64_t GetTotalGpuBytes(const GIWorldLightGrid& grid)
    {
        return grid.GetTotalGpuBytes();
    }

    static void UpdateLightHistory(GIWorldLightGrid& grid,
                                   std::span<const GIWorldLightGrid::LightInput> lights,
                                   uint64_t worldId = 0u)
    {
        grid.UpdateLightHistory(lights, worldId);
    }

    static const GIWorldLightGrid::LightHistoryState* FindLightHistory(const GIWorldLightGrid& grid,
                                                                       uint64_t stableKey,
                                                                       uint64_t worldId = 0u)
    {
        return grid.FindLightHistory(stableKey, worldId);
    }

    static size_t GetTrackedLightCount(const GIWorldLightGrid& grid, uint64_t worldId = 0u)
    {
        return grid.GetTrackedLightCount(worldId);
    }

    static size_t GetWorldCount(const GIWorldLightGrid& grid)
    {
        return grid.GetWorldCount();
    }

    static uint32_t GetFrameIndex(const GIWorldLightGrid& grid, uint64_t worldId = 0u)
    {
        return grid.GetFrameIndex(worldId);
    }

    static std::span<const GIWorldLightGrid::LightTemporalGPU> GetLastFrameTemporal(
        const GIWorldLightGrid& grid, uint64_t worldId = 0u)
    {
        return grid.GetLastFrameTemporal(worldId);
    }

    static std::span<const GIWorldLightGrid::LightCullRecordGPU> GetLastFrameCullRecords(
        const GIWorldLightGrid& grid, uint64_t worldId = 0u)
    {
        return grid.GetLastFrameCullRecords(worldId);
    }

    static std::span<const uint32_t> GetLastFrameDirectionalIndices(const GIWorldLightGrid& grid,
                                                                    uint64_t worldId = 0u)
    {
        return grid.GetLastFrameDirectionalIndices(worldId);
    }

    static uint32_t GetLastFrameDirectionalCount(const GIWorldLightGrid& grid, uint64_t worldId = 0u)
    {
        return grid.GetLastFrameDirectionalCount(worldId);
    }

    static Mathematics::Vector3Int ComputeCascadeOriginCell(const Mathematics::Vector3& anchorWS,
                                                            float cellSize)
    {
        return GIWorldLightGrid::ComputeCascadeOriginCell(anchorWS, cellSize);
    }

    static uint32_t ComputeToroidalCellIndex(uint32_t cascade, const Mathematics::Vector3Int& worldCell)
    {
        return GIWorldLightGrid::ComputeToroidalCellIndex(cascade, worldCell);
    }
};

}  // namespace GameEngine::Engine::Renderer
