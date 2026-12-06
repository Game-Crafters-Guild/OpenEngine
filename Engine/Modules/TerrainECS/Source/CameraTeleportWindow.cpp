#include "CameraTeleportWindow.h"

#include "Engine/Rendering/ViewRegistry.h"

#include <algorithm>
#include <cassert>
#include <cstddef>

namespace GameEngine::TerrainECS
{

CameraTeleportWindow::CameraTeleportWindow(float32 jumpThresholdMeters,
                                           std::chrono::duration<float32> holdDuration)
    : m_JumpThresholdMeters(std::max(0.0f, jumpThresholdMeters))
    , m_HoldDuration(holdDuration)
{
}

bool CameraTeleportWindow::Update(std::span<const Rendering::ViewId> viewIds,
                                  std::span<const Mathematics::WorldPosition> cameraEyes,
                                  const Engine::Renderer::ViewRegistry* views, float32 deltaSeconds)
{
    assert(viewIds.size() == cameraEyes.size() && "view ids and camera eyes must match in length");
    const std::size_t count = std::min(viewIds.size(), cameraEyes.size());
    const float64 thresholdMeters = static_cast<float64>(m_JumpThresholdMeters);
    const float64 thresholdSquared = thresholdMeters * thresholdMeters;

    bool jumped = false;
    std::size_t validCount = 0;
    for (std::size_t viewIndex = 0; viewIndex < count; ++viewIndex)
    {
        const Rendering::ViewId viewId = viewIds[viewIndex];
        if (viewId == 0u)
            continue;
        ++validCount;
        const Mathematics::WorldPosition& eye = cameraEyes[viewIndex];
        if (Mathematics::WorldPosition* previous = m_LastEyes.Find(viewId))
        {
            if (eye.ExactOffsetFrom(*previous).LengthSquared() > thresholdSquared)
                jumped = true;
            *previous = eye;
        }
        else
        {
            m_LastEyes.InsertOrAssign(viewId, eye);
        }
    }

    // Prune tracked views absent from the registry so m_LastEyes stays bounded when views are released.
    if (views != nullptr && m_LastEyes.Size() > validCount)
    {
        m_RetiredViews.clear();
        for (const auto& [trackedViewId, trackedEye] : m_LastEyes)
        {
            if (views->FindViewDesc(trackedViewId) == nullptr)
                m_RetiredViews.push_back(trackedViewId);
        }
        for (const Rendering::ViewId retiredViewId : m_RetiredViews)
            m_LastEyes.Erase(retiredViewId);
    }

    if (jumped)
        m_Hold.Restart(m_HoldDuration);
    else
        m_Hold.Advance(deltaSeconds);
    return m_Hold.IsActive();
}

} // namespace GameEngine::TerrainECS
