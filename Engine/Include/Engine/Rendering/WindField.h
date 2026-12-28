#pragma once

#include "Rendering/Core/WindVolumeGPU.h"
#include "Wind/WindQuery.h"

#include <memory>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{

struct WindFieldData;

/// An immutable frame. A retained copy remains valid across updates and world destruction.
class WindField
{
public:
    /// Take a snapshot outside the exclusive update. Gameplay depends on SceneWind.
    /// Extraction depends on WindPoses for the latest hierarchy transforms.
    /// Jobs can retain and sample their copy while subsequent frames publish.
    static WindField Read(const ECS::World& world);
    /// Sustained wind from all global volumes at this point, in world space. Excludes spatial overrides.
    Wind::WindSample SampleGlobalMean(const Mathematics::WorldPosition& point) const;
    /// Sustained wind from all global volumes at this height, in local East / Up / North meters per second.
    /// Blends all global volumes in priority order (override and additive), excludes spatial overrides,
    /// and does not depend on a world sample point or planet poles.
    Wind::WindSample SampleGlobalMeanAtHeight(float32 heightMeters) const;
    /// Accumulated air travel in meters from all global volumes at this point, in world space.
    /// Projects SampleGlobalTravelAtHeight at the point's height onto the local axes at the point,
    /// so the result is zero at a planet's poles and center. Excludes spatial overrides.
    Mathematics::Vector3F64 SampleGlobalTravel(const Mathematics::WorldPosition& point) const;
    /// Accumulated air travel in meters from all global volumes at this height, in local East / Up / North axes.
    /// Starts at zero when the world resets, follows the wind clock and grows without limit: wrap it by the pattern size before converting to 32-bit float.
    Mathematics::Vector3F64 SampleGlobalTravelAtHeight(float32 heightMeters) const;
    Wind::WindSample SampleMean(const Mathematics::WorldPosition& point) const;
    Mathematics::Vector3 SampleNow(const Mathematics::WorldPosition& point) const;

    void ExtractOverlays(const Mathematics::WorldPosition& origin, std::vector<Rendering::WindVolumeGPU>& out) const;

    bool IsPublished() const { return m_Data != nullptr; }
    /// A global override at full weight replaces everything before it in blend order.
    bool HasGlobalProfile() const;
    const Wind::WindQuery& Profile() const;

private:
    std::shared_ptr<const WindFieldData> m_Data;
};

} // namespace GameEngine::Engine::Renderer
