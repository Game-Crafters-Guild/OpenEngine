#pragma once

// Test-only seam onto private internals of GIWorldRadianceCache. Friended by GIWorldRadianceCache.

#include "Engine/Rendering/GIWorldRadianceCache.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Engine::Renderer
{

struct GIWorldRadianceCacheTestAccess
{
    static void SetTier(GIWorldRadianceCache& cache, GIWorldRadianceCache::Tier tier)
    {
        cache.SetTier(tier);
    }

    static GIWorldRadianceCache::Tier GetTier(const GIWorldRadianceCache& cache)
    {
        return cache.GetTier();
    }

    static GIWorldRadianceCache::TierConfig GetConfig(const GIWorldRadianceCache& cache)
    {
        return cache.GetConfig();
    }

    static GIWorldRadianceCache::Tier SelectTierForCapabilities(
        const Rendering::RenderingDeviceCapabilities& caps)
    {
        return GIWorldRadianceCache::SelectTierForCapabilities(caps);
    }

    static GIWorldRadianceCache::TierConfig ConfigForTier(GIWorldRadianceCache::Tier tier)
    {
        return GIWorldRadianceCache::ConfigForTier(tier);
    }

    static float ComputeBounceCap(float sunAngularSpeedDegPerSec)
    {
        return GIWorldRadianceCache::ComputeBounceCap(sunAngularSpeedDegPerSec);
    }

    static uint64_t GetCheckBytes(const GIWorldRadianceCache& cache)
    {
        return cache.GetCheckBytes();
    }

    static uint64_t GetPayloadBytes(const GIWorldRadianceCache& cache)
    {
        return cache.GetPayloadBytes();
    }

    static uint64_t GetRequestBufferBytes(const GIWorldRadianceCache& cache)
    {
        return cache.GetRequestBufferBytes();
    }

    static uint64_t GetWorklistBytes(const GIWorldRadianceCache& cache)
    {
        return cache.GetWorklistBytes();
    }

    static uint64_t GetPerWorldGpuBytes(const GIWorldRadianceCache& cache)
    {
        return cache.GetPerWorldGpuBytes();
    }

    static size_t GetWorldCount(const GIWorldRadianceCache& cache)
    {
        return cache.GetWorldCount();
    }

    static uint32_t GetFrameIndex(const GIWorldRadianceCache& cache, uint64_t worldId = 0u)
    {
        return cache.GetFrameIndex(worldId);
    }

    static Mathematics::Vector3Int GetOriginSector(const GIWorldRadianceCache& cache,
                                                   uint64_t worldId = 0u)
    {
        return cache.GetOriginSector(worldId);
    }

    static void SetCustomConfig(GIWorldRadianceCache& cache,
                                const GIWorldRadianceCache::TierConfig& cfg)
    {
        cache.m_Config = cfg;
        for (auto& entry : cache.m_Worlds)
        {
            if (!entry.second)
                continue;
            entry.second->HasOriginSector = false;
            entry.second->HasPrevAnchorSector = false;
            entry.second->LastTrackerFrame = 0u;
            entry.second->TrackerWorldFrame = 0u;
            entry.second->HasLastTrackerFrame = false;
            entry.second->ScanCursor = 0u;
            entry.second->LevelBias = 0u;
            entry.second->ContentEpoch = ++cache.m_NextContentEpoch;
            entry.second->Telemetry = {};
        }
    }

    static void SetFrameIndex(GIWorldRadianceCache& cache, uint64_t worldId, uint32_t frameIndex)
    {
        GIWorldRadianceCache::WorldState& world = cache.GetOrCreateWorld(worldId);
        world.FrameIndex = frameIndex;
        world.LastTrackerFrame = 0u;
        world.TrackerWorldFrame = 0u;
        world.HasLastTrackerFrame = false;
    }

    static void AdvanceGlobalTickAndPrune(GIWorldRadianceCache& cache, uint64_t ticks)
    {
        cache.m_GlobalTick += ticks;
        cache.PruneIdleWorlds();
    }

    static void PollTelemetry(GIWorldRadianceCache& cache, uint64_t worldId)
    {
        if (auto* world = const_cast<GIWorldRadianceCache::WorldState*>(cache.FindWorld(worldId)))
            cache.ReadbackTelemetry(*world);
    }
};

}  // namespace GameEngine::Engine::Renderer
