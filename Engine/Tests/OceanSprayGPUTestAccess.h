#pragma once

// Test-only seam onto the per-view spray history of OceanSprayGPU. Friended by OceanSprayGPU.

#include "Engine/Rendering/ViewRegistry.h"
#include "Ocean/OceanSprayGPU.h"

namespace GameEngine::Ocean
{
struct OceanSprayGPUTestAccess
{
    // Makes the view's history as a spray declare does, with its view-released registration.
    static void MakeHistory(OceanSprayGPU& spray, Engine::Renderer::ViewRegistry& views, Rendering::ViewId view)
    {
        spray.HistoryForView(views, view);
    }
    // True while the spray keeps a history for the view.
    static bool HasHistory(const OceanSprayGPU& spray, Rendering::ViewId view)
    {
        return spray.m_History.Contains(view);
    }
};
} // namespace GameEngine::Ocean
