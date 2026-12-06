#pragma once

// Test-only seam onto the kept debug names of ViewRegistry. Friended by ViewRegistry.

#include "Engine/Rendering/ViewRegistry.h"

namespace GameEngine::Engine::Renderer
{
struct ViewRegistryTestAccess
{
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
