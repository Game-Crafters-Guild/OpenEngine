#pragma once

#include "ECS/Entity.h"
#include "Engine/Rendering/DDGIEligibleView.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;
struct DDGIVolumeDesc;

// Extracts the (0 or 1) active DDGIVolume component each frame and pushes the
// resolved world-space grid snapshot into DDGIProbeFeature — a sibling of
// AmbientLightSystem's shape (same Camera-phase extraction, same "first
// enabled wins, warn on multiple" v1 policy). Component-only authoring: with
// no DDGIVolume present, the pushed desc has Enabled=false and
// DDGIProbeFeature declares nothing that frame.
class DDGIVolumeSystem : public ECS::ISystem {
public:
    explicit DDGIVolumeSystem(RenderServices* renderServices)
        : m_RenderServices(renderServices)
    {
    }

    const char* GetName() const override { return "DDGIVolumeSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Pure extraction: resolves the world's DDGIVolume (of several, the one that
    // the Hierarchy lists first; component + WorldTransform position) into
    // the GPU-facing snapshot, stamped with world.GetWorldId() for
    // DDGIProbeFeature's NEE light lookup (RenderServices::GetWorldLights).
    // Returns a disabled default when none is present. Split out so it is
    // testable without a device.
    static DDGIVolumeDesc ResolveActiveVolume(ECS::World& world);

    // Placement of a followed grid, held across ticks, with the size and the
    // probe counts that its snap used.
    struct FollowPlacement
    {
        Mathematics::Vector3 CentreWS{};
        Mathematics::Vector3Int MinCell{};  // from the same snap index as CentreWS
        Mathematics::Vector3 GridSizeWS{};
        Mathematics::Vector3Int ProbeCount{};
        bool Valid = false;
    };

    // Snaps `placement` to `cameraWS` when it is not valid, when the size or the
    // probe counts differ from its snap's, or when the camera leaves the inner margin.
    static void UpdateFollowPlacement(FollowPlacement& placement, const Mathematics::Vector3& cameraWS,
                                      const Mathematics::Vector3& gridSizeWS, int32_t probesLongAxis);

private:
    // Re-centres `desc` on the camera when it asks for DDGIVolumeFit::FollowCamera.
    // Kept off ResolveActiveVolume deliberately: that stays a pure, device-free
    // extraction, while following needs the view registry and a centre that
    // persists across frames.
    void ApplyCameraFit(DDGIVolumeDesc& desc);

    RenderServices* m_RenderServices = nullptr;

    // Elects the camera a FollowCamera volume tracks — the most recently
    // moved eligible view, observed rather than host-declared.
    DDGIFollowCameraTracker m_FollowTracker;

    // A followed grid moves only when the camera leaves an inner margin,
    // because each move re-seeds the probes that enter the grid.
    FollowPlacement m_Follow;
};

} } // namespace GameEngine::Engine::Renderer
