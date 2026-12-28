#pragma once

// Shared attachment layer-count resolution and render-pass slice validation for Vulkan and Metal.

#include "Rendering/Core/Device.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <cassert>
#include <cstdint>

namespace GameEngine::Rendering
{

// Resolves how many 2D-array layers a render-pass attachment covers.
// Volume textures and empty layer counts resolve to 1; layerCount == 0 resolves to all remaining slices.
// Sets *outBaseLayerInRange (when non-null) to false when useView is true and viewDesc.baseLayer >= totalLayers.
inline uint32_t ResolveAttachmentLayerCount(uint32_t textureDepth, uint32_t textureArrayLayers,
                                            bool useView, const TextureViewDesc& viewDesc,
                                            bool* outBaseLayerInRange = nullptr)
{
    const uint32_t totalLayers = (textureDepth > 1u || textureArrayLayers == 0u) ? 1u : textureArrayLayers;
    if (!useView)
    {
        if (outBaseLayerInRange != nullptr)
        {
            *outBaseLayerInRange = true;
        }
        return totalLayers;
    }
    if (viewDesc.baseLayer >= totalLayers)
    {
        if (outBaseLayerInRange != nullptr)
        {
            *outBaseLayerInRange = false;
        }
        return 1u;
    }
    if (outBaseLayerInRange != nullptr)
    {
        *outBaseLayerInRange = true;
    }
    const uint32_t remainingLayers = totalLayers - viewDesc.baseLayer;
    if (viewDesc.layerCount == 0u)
    {
        return remainingLayers;
    }
    return std::min(viewDesc.layerCount, remainingLayers);
}

// Tracks a single slice count across all attachments in a render pass; clamps mismatches to the minimum.
inline void RecordPassLayerCount(uint32_t& passLayerCount, uint32_t attachmentLayers, const char* callerName)
{
    if (passLayerCount == 0u)
    {
        passLayerCount = attachmentLayers;
        return;
    }
    if (attachmentLayers != passLayerCount)
    {
        const uint32_t clamped = std::min(passLayerCount, attachmentLayers);
        Logger::Log::Error(
            "{}: mismatched attachment layer counts ({} vs {}); clamping to {}",
            callerName, passLayerCount, attachmentLayers, clamped);
        assert(false && "Render pass attachments must have matching layer counts");
        passLayerCount = clamped;
    }
}

// Clamps a render pass's effective layer count to the device's maxRenderTargetArrayLayers limit.
inline uint32_t ClampPassLayerCountToLimit(uint32_t passLayerCount, uint32_t maxRenderTargetArrayLayers,
                                           const char* callerName)
{
    const uint32_t effectiveLayers = passLayerCount > 0u ? passLayerCount : 1u;
    if (maxRenderTargetArrayLayers > 0u && effectiveLayers > maxRenderTargetArrayLayers)
    {
        Logger::Log::Error(
            "{}: render pass layer count {} exceeds maxRenderTargetArrayLayers ({}); clamping to {}",
            callerName, effectiveLayers, maxRenderTargetArrayLayers, maxRenderTargetArrayLayers);
        assert(false && "Render pass layer count exceeds device maxRenderTargetArrayLayers");
        return maxRenderTargetArrayLayers;
    }
    return effectiveLayers;
}

} // namespace GameEngine::Rendering
