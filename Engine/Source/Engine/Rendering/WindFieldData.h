#pragma once

#include "Engine/Rendering/WindField.h"
#include "GlobalAirTravel.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECS.h"

#include <span>

namespace GameEngine::Engine::Renderer
{

struct ExtractedWindVolume
{
    Components::WindVolume Volume{};
    ECS::EntityHandle Entity;
    Components::SceneEntityTag SavedId{};
    Mathematics::WorldPosition Center{};
    Mathematics::Vector3 AxisX{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 AxisY{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 AxisZ{0.0f, 0.0f, 1.0f};
    Mathematics::Vector3 HalfExtents{0.5f, 0.5f, 0.5f};
    bool ValidSpatial = true;
    Mathematics::Vector3F64 Travel;
    Wind::WindQuery Profile;
};

struct WindFieldData
{
    std::vector<ExtractedWindVolume> Volumes;
    std::vector<GlobalAirTravelKnot> GlobalAirTravel;
    Wind::WindQuery Calm;
    float64 Clock = 0.0;
    uint64 ResetGeneration = 0;
    std::size_t FirstOverlay = 0;

    std::span<const ExtractedWindVolume> Overlays() const
    {
        return std::span<const ExtractedWindVolume>(Volumes).subspan(FirstOverlay);
    }
};

namespace WindDetails
{

void Gather(ECS::World& world, std::vector<ExtractedWindVolume>& volumes);
Mathematics::Vector3 Velocity(const Components::WindVolume& volume);
Wind::WindSettings SettingsOf(Components::WindVolume& volume);
enum class Sampling
{
    Current,
    Mean,
    GlobalMean
};

struct WindBlendState
{
    Wind::WindSample Result{};
    float32 Speed = 0.0f;
    float32 Variation = 0.0f;
    bool IncludeGusts = false;
};

WindBlendState BeginWindBlend(Wind::WindSample base, bool includeGusts);
void BlendWindVolume(WindBlendState& state, const Components::WindVolume& volume, float32 influence,
                     const Mathematics::Vector3& meanVelocity, const Mathematics::Vector3& appliedVelocity, bool calm);
Wind::WindSample FinishWindBlend(WindBlendState state);

Wind::WindSample Resolve(std::span<const ExtractedWindVolume> volumes, const Mathematics::WorldPosition& point,
                         Wind::WindSample result, Sampling sampling);
void Pack(std::span<const ExtractedWindVolume> volumes, const Mathematics::WorldPosition& frameOrigin,
          std::vector<Rendering::WindVolumeGPU>& out);
std::shared_ptr<const WindFieldData> PublishedData(const ECS::World& world);

} // namespace WindDetails

} // namespace GameEngine::Engine::Renderer
