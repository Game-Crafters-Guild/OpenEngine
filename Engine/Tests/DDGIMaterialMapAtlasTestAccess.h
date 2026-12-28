#pragma once

// Test-only seam onto private internals of DDGIMaterialMapAtlas. Friended by DDGIMaterialMapAtlas.

#include "Engine/Rendering/DDGIMaterialMapAtlas.h"

#include <cstdint>

namespace GameEngine::Engine::Renderer
{

struct DDGIMaterialMapAtlasTestAccess
{
    static void SetMaxLayers(DDGIMaterialMapAtlas& atlas, uint32_t maxLayers)
    {
        atlas.SetMaxLayers(maxLayers);
    }

    static uint32_t GetMaxLayers(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetMaxLayers();
    }

    static uint32_t GetOverflowMaterialCount(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetOverflowMaterialCount();
    }

    static uint32_t GetLayerCount(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetLayerCount();
    }

    static Rendering::TextureViewHandle GetMipView(const DDGIMaterialMapAtlas& atlas, uint32_t mip)
    {
        return atlas.GetMipView(mip);
    }

    static size_t GetPendingBlitCount(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetPendingBlits().size();
    }

    static size_t GetPendingMeanWritebackCount(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetPendingMeanWritebacks().size();
    }

    static size_t GetPendingOverflowCount(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetPendingOverflows().size();
    }

    static Rendering::BufferHandle GetMeanDiffuseBuffer(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetMeanDiffuseBuffer();
    }

    static uint64_t GetMeanDiffuseBytes(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetMeanDiffuseBytes();
    }

    static uint64_t GetAtlasTextureBytes(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetAtlasTextureBytes();
    }

    static uint64_t GetTotalGpuBytes(const DDGIMaterialMapAtlas& atlas)
    {
        return atlas.GetTotalGpuBytes();
    }

    static uint32_t PackUnorm4x8(const ColorLinear& color)
    {
        return DDGIMaterialMapAtlas::PackUnorm4x8(color);
    }
};

}  // namespace GameEngine::Engine::Renderer
