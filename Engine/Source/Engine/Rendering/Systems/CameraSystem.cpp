#include "ECSModules/Rendering/Systems/CameraSystem.h"

#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/CameraAspectRatio.h"
#include "Engine/Rendering/PlanetCameraFraming.h"
#include "Engine/Rendering/RenderServices.h"

#include <optional>

namespace GameEngine { namespace Engine::Renderer {
using namespace ::GameEngine::Rendering;

using GameEngine::Rendering::Matrix4x4;

void CameraSystem::Update(ECS::World& world, float32 /*deltaTime*/) {
    RenderServices* rs = m_RenderServices;
    if (!rs)
        return;

    std::optional<Camera> activeCamera = FindActiveCamera(world);
    if (!activeCamera) {
        return; // No ECS camera this frame; leave existing camera/view as-is.
    }

    // An enabled spherical (planet) terrain auto-extends the far plane to frame the globe,
    // never below the user's setting — the same never-shrink derivation the editor Scene
    // View applies, shared so the game / Player camera doesn't clip a planet from orbit.
    // Transient: reverts once the planet is disabled or deleted.
    activeCamera->params.FarZ = ExpandFarClipForSphericalTerrain(world, activeCamera->params.FarZ);

    uint32 viewportW = 0;
    uint32 viewportH = 0;
    if (auto* device = rs->GetDevice())
    {
        device->GetSwapchainSize(viewportW, viewportH);
    }

    if (m_CameraId == 0) {
        m_CameraId = rs->Views().AllocateCamera("Game Camera");
    }

    if (m_ViewId == 0) {
        // View targets (color/depth/resolve) are intentionally left for the
        // application/render-setup layer to configure via SetViewTargets or
        // SetViewTargetsFromRefs, since they depend on RenderGraph surfaces.
        // OnDemand and never armed: a view with no targets sleeps, so no extraction, culling or
        // pass reads it.
        m_ViewId = rs->Views().AllocateView("Game View", m_CameraId, Rendering::ViewPurpose::Game,
                                            Rendering::ViewParticipation::OnDemand);
        rs->Views().SetViewWorldId(m_ViewId, world.GetWorldId());
    } else {
        rs->Views().SetViewCamera(m_ViewId, m_CameraId);
    }

    ApplyActiveCameraAspect(*rs, m_ViewId, m_CameraId, *activeCamera, viewportW, viewportH);
    rs->Views().SetCameraVolumeLayers(m_CameraId, activeCamera->params.VolumeLayers);
}

} } // namespace GameEngine::Engine::Renderer
