#pragma once

// Test-only seam onto the slots, the byte cap and the witness rate of a DepthDrawPlanCache. Friended by
// DepthDrawPlanCache.

#include "Engine/Rendering/DepthDrawPlanCache.h"

#include <cstddef>

namespace GameEngine::Engine::Renderer
{
struct DepthDrawPlanCacheTestAccess
{
    // Checks every reused plan against a fresh build (DebugFast only).
    static void SetWitnessEveryFrame(DepthDrawPlanCache& cache, bool everyFrame)
    {
        cache.m_WitnessEveryFrame = everyFrame;
    }
    // The plan bytes that the cache keeps at most, in place of kRetainedByteCap.
    static void SetRetainedByteCap(DepthDrawPlanCache& cache, size_t bytes) { cache.m_RetainedByteCap = bytes; }
    // Measured at the last BeginFrame: the live slots and the bytes of their plans.
    static size_t SlotCount(const DepthDrawPlanCache& cache) { return cache.m_Slots.Size(); }
    static size_t RetainedPlanBytes(const DepthDrawPlanCache& cache) { return cache.m_RetainedPlanBytes; }
    // The elements of DepthDrawPacket::Pipelines that draw mirrored heads and crossfade tails.
    static constexpr size_t kMirroredHeadPipeline = 1u;
    static constexpr size_t kTailPipeline = 2u;
    // The packets of the kept plans that hold element `pipeline` of their pipelines resolved.
    static size_t KeptPackets(const DepthDrawPlanCache& cache, size_t pipeline)
    {
        size_t packets = 0;
        for (const auto& [key, slot] : cache.m_Slots)
        {
            if (!slot->Kept)
                continue;
            for (const DepthDrawPacket& packet : slot->Plan.Packets)
            {
                if (packet.Pipelines[pipeline].Resolved)
                    ++packets;
            }
        }
        return packets;
    }
};
} // namespace GameEngine::Engine::Renderer
