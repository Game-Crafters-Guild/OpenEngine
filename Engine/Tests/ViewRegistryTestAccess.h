#pragma once

// Test-only seam onto view identifiers and kept debug names. Friended by ViewRegistry.

#include "Engine/Rendering/ViewRegistry.h"

namespace GameEngine::Engine::Renderer
{
struct ViewRegistryTestAccess
{
    // Exercise long view suffixes without creating all preceding views.
    static void SetNextViewId(ViewRegistry& registry, Rendering::ViewId id)
    {
        registry.m_NextViewId = id;
    }

    // True when the registry keeps a debug name of `view`.
    static bool KeepsViewNameOf(const ViewRegistry& registry, Rendering::ViewId view)
    {
        return registry.m_ViewNames.Contains(view);
    }
    // True when the registry keeps a debug name of `camera`.
    static bool KeepsCameraNameOf(const ViewRegistry& registry, Rendering::CameraId camera)
    {
        return registry.m_CameraNames.Contains(camera);
    }
};
} // namespace GameEngine::Engine::Renderer
