#pragma once

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"
#include "Types/Types.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <vector>

namespace GameEngine { namespace Components { struct SkyEnvironment; } }
namespace GameEngine { namespace Rendering { struct SolarFrame; } }

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;

class SkyEnvironmentSystem : public ECS::ISystem {
public:
    explicit SkyEnvironmentSystem(RenderServices* renderServices)
        : m_RenderServices(renderServices)
    {
    }

    const char* GetName() const override { return "SkyEnvironmentSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    /// The editor's preview hour for the world `worldId`: while one is set, the sky renders that
    /// world at `hours` of local solar time in place of its Sky Environment's TimeOfDayHours, and
    /// AnimateTimeOfDay does not advance the hour. The component is never written, so a save, undo
    /// and the scene's unsaved mark do not see it. Safe from any thread; the frame reads it once.
    void SetPreviewHour(uint64 worldId, float32 hours);
    /// Ends the preview for `worldId`: the world renders its component's hour again.
    void ClearPreviewHour(uint64 worldId);
    /// The preview hour set for `worldId`, if any.
    std::optional<float32> GetPreviewHour(uint64 worldId) const;

    /// The hour that `sky`'s day keys read now, in hours of local solar time: the followed light's hour
    /// that the last update published for `world` (SkySettings::sunFollowsLight), else TimeOfDayHours.
    /// It scans no components.
    static float32 KeyHoursNow(ECS::World& world, const Components::SkyEnvironment& sky,
                               const RenderServices* renderServices);

private:
    // `followedLight` (SkySunIlluminance::FollowedSunLight: a linked light the sky does not drive, else
    // the scene's brightest directional light) is the authoritative sun: this reads its world direction
    // (parent-composition-aware) and adopts it as a manual sun override on the local `comp`, never
    // writing the light. Invalid: the sky keeps its own sun. The driving mode (TimeOfDayDrivesSunLight)
    // is WriteLinkedSunDirection's, which requires an unparented light. The hour shown for the light's
    // direction is read on the sky's own solar path.
    void SyncSunLight(ECS::World& world, Components::SkyEnvironment& comp, ECS::EntityHandle followedLight,
                      const Rendering::SolarFrame& solarFrame);

    // Tracks the light and the fields (FieldsSkyDrives) that the sky drives, frame to frame. A field whose drive ends
    // is handed back while the light holds the sky's value; the curve's start records the author's Intensity. A new
    // world or reset drops the tracking. Returns the fields that start this frame: all on a new light, world or reset.
    uint8 TrackDrive(ECS::World& world, ECS::EntityHandle candidate, ECS::EntityHandle drivenThisFrame,
                     uint8 fieldsThisFrame);

    void ReleaseEndedFields(ECS::World& world, ECS::EntityHandle light, uint8 endedFields);

    RenderServices* m_RenderServices = nullptr;
    float32 m_AccumulatedSkyTime = 0.0f;
    // The skybox HDRI the sky pass samples. A switched-to HDRI loads (and cooks) asynchronously;
    // this one stays resident and bound until the new one is on the GPU, and is evicted then.
    GUID m_BoundSkyboxHdriGuid{};

    // The light the sky drove last frame, the fields it drove (SkySunIlluminance::kDrives*), and the
    // last target, basis, colour and Intensity it wrote there.
    ECS::EntityHandle m_DrivenLight{};
    uint8 m_DrivenFields = 0;
    Mathematics::Vector3 m_DrivenLightTowardSun{0.0f, 0.0f, 0.0f};
    Mathematics::Matrix3x3 m_DrivenLightBasis{};
    ColorLinear m_DrivenLightColor{0.0f, 0.0f, 0.0f};
    float32 m_DrivenLightIntensity = 0.0f;
    // The sky's noon reference while the curve drove, in lux: the Intensity a light is handed back
    // when no authored value was recorded.
    float32 m_DrivenNoonReferenceLux = 0.0f;
    // The light the rendered sky's link named on the previous update (drivable, drive on or off), and
    // whether a previous update ran at all.
    ECS::EntityHandle m_PreviousCandidate{};
    bool m_HasPreviousUpdate = false;
    // The author's Intensity, in lux, recorded when the curve started writing `m_AuthoredIntensityLight`.
    ECS::EntityHandle m_AuthoredIntensityLight{};
    float32 m_AuthoredIntensityLux = 0.0f;
    // The world the tracking above belongs to, and its lifecycle reset generation.
    uint64 m_TrackedWorld = ~uint64{0};
    uint64 m_TrackedReset = ~uint64{0};

    // One warning per episode while the sky's sun — the linked light if one is set, otherwise the
    // scene's brightest directional — has no intensity for the physical sky to take its brightness
    // from; cleared again as soon as one does.
    bool m_WarnedNoSceneSun = false;

    // The editor's preview hours, one per world at most. m_PreviewCount mirrors the list's size so
    // a frame with no preview anywhere reads one atomic and takes no lock.
    struct PreviewHour
    {
        uint64 WorldId = 0;
        float32 Hours = 0.0f;
    };
    mutable std::mutex m_PreviewMutex;
    std::vector<PreviewHour> m_PreviewHours;
    std::atomic<uint32> m_PreviewCount{0};
};

} } // namespace GameEngine::Engine::Renderer
