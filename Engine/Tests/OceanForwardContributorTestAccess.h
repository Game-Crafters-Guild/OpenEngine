#pragma once

// Test-only seam onto the surface gate, the per-view draw scratch and the fallback cascade of
// OceanForwardContributor.
// Friended by OceanForwardContributor.

#include "Ocean/OceanForwardContributor.h"

namespace GameEngine::Ocean
{
struct OceanForwardContributorTestAccess
{
    // Makes the view's draw scratch as a surface build does.
    static void MakeScratch(OceanForwardContributor& contributor, Rendering::ViewId view)
    {
        contributor.ScratchForView(view);
    }
    // True while the contributor keeps draw scratch for the view.
    static bool HasScratch(const OceanForwardContributor& contributor, Rendering::ViewId view)
    {
        return contributor.m_Scratch.Contains(view);
    }
    // True when the surface draws into the view: the gates of a surface build that hold without a frame.
    static bool DrawsSurfaceInto(const OceanForwardContributor& contributor, Rendering::ViewId view)
    {
        return contributor.DrawsSurfaceInto(view);
    }
    // Makes the fallback cascade pair as a surface build does and returns its texture; invalid on failure.
    static Rendering::TextureHandle MakeFallbackCascade(OceanForwardContributor& contributor, Rendering::IDevice& device)
    {
        return contributor.EnsureFallbackCascade(device) ? contributor.m_FallbackCascade : Rendering::TextureHandle{};
    }
    // Leaves the state that a failed sampler create leaves: the texture made, no sampler.
    static void DropFallbackSampler(OceanForwardContributor& contributor, Rendering::IDevice& device)
    {
        device.DestroySampler(contributor.m_FallbackCascadeSampler);
        contributor.m_FallbackCascadeSampler = {};
    }
};
} // namespace GameEngine::Ocean
