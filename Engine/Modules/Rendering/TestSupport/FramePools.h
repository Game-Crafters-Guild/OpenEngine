#pragma once

#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"

#include <cstdint>

namespace GameEngine::Rendering::RenderGraph::Test
{

// The three pools that an RGFrame on the test device reads from. The upload ring has one slot for each
// frame in flight. Each slot starts at the given size in bytes and grows between frames to the frame's need.
struct FramePools
{
    static constexpr uint32_t kDefaultRingSlots = 2;
    static constexpr uint64_t kDefaultRingSlotBytes = 4096;

    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Ring;

    explicit FramePools(IDevice* device, uint32_t ringSlots = kDefaultRingSlots, uint64_t ringSlotBytes = kDefaultRingSlotBytes)
        : Persistent(device), Transient(device), Ring(device, ringSlots, ringSlotBytes)
    {
    }
};

} // namespace GameEngine::Rendering::RenderGraph::Test
