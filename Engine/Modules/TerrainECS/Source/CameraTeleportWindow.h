#pragma once

#include "TeleportHold.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <chrono>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class ViewRegistry;
}

namespace GameEngine::TerrainECS
{

/// Tracks rendered views for 3D camera cuts past a configured jump threshold and holds teleport mode
/// active through a TeleportHold so tile streaming and page residency share one cut rule.
class CameraTeleportWindow
{
public:
    /// Configures the 3D jump distance in meters and the unscaled hold duration after a cut.
    CameraTeleportWindow(float32 jumpThresholdMeters, std::chrono::duration<float32> holdDuration);

    /// Checks each view in `viewIds` and `cameraEyes` for a 3D jump past the configured threshold,
    /// prunes tracked views absent from `views` when non-null to bound the map as views are released,
    /// and advances the hold. Entries with view id 0 (unset camera projection) are skipped. Returns
    /// whether teleport mode is active.
    bool Update(std::span<const Rendering::ViewId> viewIds, std::span<const Mathematics::WorldPosition> cameraEyes,
                const Engine::Renderer::ViewRegistry* views, float32 deltaSeconds);

    /// Number of tracked views currently held in the previous-eye map.
    std::size_t TrackedViewCount() const { return m_LastEyes.Size(); }

private:
    float32 m_JumpThresholdMeters = 0.0f;
    std::chrono::duration<float32> m_HoldDuration{0.0f};
    FlatMap<Rendering::ViewId, Mathematics::WorldPosition> m_LastEyes;
    std::vector<Rendering::ViewId> m_RetiredViews;
    TeleportHold m_Hold;
};

} // namespace GameEngine::TerrainECS
