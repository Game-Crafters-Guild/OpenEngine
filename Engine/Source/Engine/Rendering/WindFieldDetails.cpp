#include "Components/Rendering/WindVolume.h"
#include "Components/SceneEntityTag.h"
#include "WindFieldData.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Transcendental.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cmath>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
namespace
{

// A wind volume direction of zero length blows along +X.
constexpr Mathematics::Vector3 kFallbackWindDirection(1.0f, 0.0f, 0.0f);

// `offset` is the query point minus the volume center, in meters along the world axes.
float SpatialWeight(const ExtractedWindVolume& vol, const Mathematics::Vector3& offset)
{
    if (vol.Volume.IsGlobal)
        return 1.0f;
    if (!vol.ValidSpatial)
        return 0.0f;

    const float lx = offset.x * vol.AxisX.x + offset.y * vol.AxisX.y + offset.z * vol.AxisX.z;
    const float ly = offset.x * vol.AxisY.x + offset.y * vol.AxisY.y + offset.z * vol.AxisY.z;
    const float lz = offset.x * vol.AxisZ.x + offset.y * vol.AxisZ.y + offset.z * vol.AxisZ.z;

    const float hx = std::max(vol.HalfExtents.x, 0.001f);
    const float hy = std::max(vol.HalfExtents.y, 0.001f);
    const float hz = std::max(vol.HalfExtents.z, 0.001f);

    float dist = 0.0f;
    if (vol.Volume.Shape == Components::WindVolumeShape::Sphere)
    {
        const float k1x = lx / hx;
        const float k1y = ly / hy;
        const float k1z = lz / hz;
        const float k1 = std::sqrt(k1x * k1x + k1y * k1y + k1z * k1z);
        const float k2x = lx / (hx * hx);
        const float k2y = ly / (hy * hy);
        const float k2z = lz / (hz * hz);
        const float k2 = std::sqrt(k2x * k2x + k2y * k2y + k2z * k2z);
        dist = std::max(0.0f, k1 > 0.0f && k2 > 0.0f ? k1 * (k1 - 1.0f) / k2 : 0.0f);
    }
    else if (vol.Volume.Shape == Components::WindVolumeShape::Capsule ||
             vol.Volume.Shape == Components::WindVolumeShape::Cylinder)
    {
        const float radius = std::max(hx, hz);
        const float axisCore = std::max(0.0f, hy - (vol.Volume.Shape == Components::WindVolumeShape::Capsule ? radius : 0.0f));
        const float qy = std::fabs(ly) - axisCore;
        const float qLen = std::sqrt(lx * lx + lz * lz);
        if (vol.Volume.Shape == Components::WindVolumeShape::Capsule)
        {
            dist = std::max(0.0f, std::sqrt(qLen * qLen + std::max(qy, 0.0f) * std::max(qy, 0.0f)) - radius);
        }
        else
        {
            const float dx = qLen - radius;
            const float dy = std::max(qy, 0.0f);
            dist = std::max(dx, 0.0f);
            if (dy > 0.0f)
                dist = std::sqrt(std::max(0.0f, dx) * std::max(0.0f, dx) + dy * dy);
        }
    }
    else
    {
        const float dx = std::max(0.0f, std::fabs(lx) - hx);
        const float dy = std::max(0.0f, std::fabs(ly) - hy);
        const float dz = std::max(0.0f, std::fabs(lz) - hz);
        dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    if (dist <= 0.0f)
        return 1.0f;

    const float blend = std::max(vol.Volume.BlendDistance, 0.0f);
    if (blend <= 0.0f || dist >= blend)
        return 0.0f;

    const float t = 1.0f - (dist / blend);
    return Math::SmoothStep(0.0f, 1.0f, t);
}

// The volume with its exact center, its unit axes and its half extents from the transform's basis.
ExtractedWindVolume ExtractVolume(ECS::EntityHandle entity,
                                  const Components::WindVolume& volume,
                                  const Components::WorldTransform& transform)
{
    ExtractedWindVolume extracted{};
    extracted.Volume = volume;
    extracted.Entity = entity;
    extracted.Center = transform.GetPosition();

    const Mathematics::Vector3 ax(transform.Basis[0]);
    const Mathematics::Vector3 ay(transform.Basis[1]);
    const Mathematics::Vector3 az(transform.Basis[2]);
    const float sx = std::sqrt(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]);
    const float sy = std::sqrt(ay[0] * ay[0] + ay[1] * ay[1] + ay[2] * ay[2]);
    const float sz = std::sqrt(az[0] * az[0] + az[1] * az[1] + az[2] * az[2]);

    if (sx <= 0.0f || sy <= 0.0f || sz <= 0.0f)
    {
        extracted.ValidSpatial = false;
        return extracted;
    }
    extracted.AxisX = ax / sx;
    extracted.AxisY = ay / sy;
    extracted.AxisZ = az / sz;
    extracted.HalfExtents = Mathematics::Vector3(sx, sy, sz) * 0.5f;
    return extracted;
}

} // namespace

namespace WindDetails
{

void Gather(ECS::World& world, std::vector<ExtractedWindVolume>& volumes)
{
    volumes.clear();
    world.Query<ECS::Read<Components::WindVolume>, ECS::Optional<Components::WorldTransform>,
                ECS::Optional<Components::SceneEntityTag>>().Each(
        [&volumes](ECS::EntityHandle entity, const Components::WindVolume& volume,
                   const Components::WorldTransform* transform, const Components::SceneEntityTag* tag)
        {
            if (volume.IsGlobal)
            {
                auto& entry = volumes.emplace_back();
                entry.Entity = entity;
                entry.Volume = volume;
            }
            else if (transform)
                volumes.push_back(ExtractVolume(entity, volume, *transform));
            else
                return;
            if (tag)
                volumes.back().SavedId = *tag;
        });
    std::sort(volumes.begin(), volumes.end(), [](const ExtractedWindVolume& a, const ExtractedWindVolume& b)
    {
        if (a.Volume.Priority != b.Volume.Priority)
            return a.Volume.Priority < b.Volume.Priority;
        if (a.Volume.IsGlobal != b.Volume.IsGlobal)
            return a.Volume.IsGlobal;
        // A new global override follows the saved winds while it awaits its scene ID.
        // Otherwise an empty ID sorts before "wind" until the editor assigns "wind_2".
        if (a.Volume.IsGlobal && a.SavedId.View().empty() != b.SavedId.View().empty())
            return b.SavedId.View().empty();
        if (a.SavedId.View() != b.SavedId.View())
            return a.SavedId.View() < b.SavedId.View();
        return a.Entity < b.Entity;
    });
}

Mathematics::Vector3 Velocity(const Components::WindVolume& volume)
{
    return Mathematics::Vector3(volume.DirectionX, volume.DirectionY, volume.DirectionZ)
               .NormalizeOr(kFallbackWindDirection) * std::max(volume.Speed, 0.0f);
}

Wind::WindSettings SettingsOf(Components::WindVolume& volume)
{
    static_assert(Components::kMaxWindVolumeLayers == Wind::kMaxWindLayers);
    volume.Speed = std::clamp(Math::FiniteOr(volume.Speed, 0.0f), 0.0f, Components::kWindVolumeMaxSpeed);
    volume.Turbulence = Math::Clamp01(Math::FiniteOr(volume.Turbulence, 0.35f));
    volume.GustScale = std::clamp(Math::FiniteOr(volume.GustScale, 70.0f), Components::kWindVolumeMinGustSize,
                                  Components::kWindVolumeMaxGustSize);
    volume.GustSeed = Math::FiniteOr(volume.GustSeed, 3.0f);
    volume.GustFrequency = std::max(0.0f, Math::FiniteOr(volume.GustFrequency, 0.5f));
    volume.Weight = Math::Clamp01(Math::FiniteOr(volume.Weight, 0.0f));
    volume.DirectionX = Math::FiniteOr(volume.DirectionX, 0.0f);
    volume.DirectionY = Math::FiniteOr(volume.DirectionY, 0.0f);
    volume.DirectionZ = Math::FiniteOr(volume.DirectionZ, 0.0f);
    const auto velocity = Velocity(volume);
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees = Math::Wrap(Mathematics::ToDegrees(Math::Atan2(velocity.z, velocity.x)), 360.0f);
    settings.SpeedMetersPerSecond = Mathematics::Vector2(velocity.x, velocity.z).Length();
    settings.VerticalSpeed = velocity.y;
    settings.Gustiness = volume.Turbulence;
    settings.GustSizeMeters = volume.GustScale;
    settings.GustSeed = volume.GustSeed;
    settings.LayerCount = volume.IsGlobal ? std::min(volume.LayerCount, Wind::kMaxWindLayers) : 0u;
    for (uint32 i = 0; i < settings.LayerCount; ++i)
    {
        const auto& layer = volume.Layers[i];
        settings.Layers[i] = {Math::FiniteOr(layer.Height, 0.0f), Math::Wrap(Math::FiniteOr(layer.BlowsToward, 0.0f), 360.0f),
                              std::clamp(Math::FiniteOr(layer.Speed, 0.0f), 0.0f, Components::kWindVolumeMaxSpeed)};
    }
    return settings;
}

WindBlendState BeginWindBlend(Wind::WindSample base, bool includeGusts)
{
    const float32 speed = includeGusts ? 0.0f : base.Velocity.Length();
    return {base, speed, speed * base.Gustiness, includeGusts};
}

void BlendWindVolume(WindBlendState& state, const Components::WindVolume& volume, float32 influence,
                     const Mathematics::Vector3& meanVelocity, const Mathematics::Vector3& appliedVelocity, bool calm)
{
    // A shelter reduces the speed and the gust by the same share. Opposed winds can
    // cancel their mean but still have gusts, so weight each share before cancellation.
    const bool replace = volume.BlendMode == Components::WindVolumeBlendMode::Override;
    const float32 keep = replace || calm ? 1.0f - influence : 1.0f;
    state.Result.Velocity = state.Result.Velocity * keep + appliedVelocity * influence;
    if (!state.IncludeGusts)
    {
        const float32 contribution = meanVelocity.Length() * influence;
        state.Speed = state.Speed * keep + contribution;
        state.Variation = state.Variation * keep + contribution * volume.Turbulence;
    }
}

Wind::WindSample FinishWindBlend(WindBlendState state)
{
    state.Result.Gustiness = state.Speed > 0.0f ? Math::Clamp01(state.Variation / state.Speed) : 0.0f;
    return state.Result;
}

Wind::WindSample Resolve(std::span<const ExtractedWindVolume> volumes, const Mathematics::WorldPosition& point,
                         Wind::WindSample result, Sampling sampling)
{
    // Both ends of each offset round once in the frame of the query point. The anchor is 0 within
    // kNearOriginFrameMeters, where the offset keeps the bits of the 32-bit world difference.
    const Mathematics::WorldPosition anchor = point.FrameAnchor();
    const Mathematics::Vector3 framePoint = point - anchor;

    WindBlendState state = BeginWindBlend(result, sampling == Sampling::Current);
    for (const ExtractedWindVolume& volume : volumes)
    {
        if (sampling == Sampling::GlobalMean && !volume.Volume.IsGlobal)
            continue;
        const Mathematics::Vector3 offset = framePoint - (volume.Center - anchor);
        const float32 influence = Math::Clamp01(volume.Volume.Weight) * SpatialWeight(volume, offset);
        if (influence <= 0.0f)
            continue;

        const Mathematics::Vector3 mean = volume.Profile.SampleMean(point).Velocity;
        const bool calm = mean.x == 0.0f && mean.y == 0.0f && mean.z == 0.0f;
        const Mathematics::Vector3 applied =
            state.IncludeGusts && !calm ? mean * volume.Profile.GustFactor(point) : mean;
        BlendWindVolume(state, volume.Volume, influence, mean, applied, calm);
    }

    return FinishWindBlend(state);
}

void Pack(std::span<const ExtractedWindVolume> volumes, const Mathematics::WorldPosition& frameOrigin,
          std::vector<Rendering::WindVolumeGPU>& out)
{
    out.clear();
    out.reserve(volumes.size());
    for (const auto& v : volumes)
    {
        Rendering::WindVolumeGPU gpu{};
        const Mathematics::Vector3 center = v.Center - frameOrigin;
        for (int i = 0; i < 3; ++i)
        {
            gpu.CenterShape[i] = center[i];
            gpu.AxisXExtent[i] = v.AxisX[i];
            gpu.AxisYExtent[i] = v.AxisY[i];
            gpu.AxisZExtent[i] = v.AxisZ[i];
        }
        gpu.CenterShape[3] = v.Volume.IsGlobal ? -1.0f
            : !v.ValidSpatial ? -2.0f : static_cast<float>(v.Volume.Shape);
        gpu.AxisXExtent[3] = std::max(v.HalfExtents.x, 0.001f);
        gpu.AxisYExtent[3] = std::max(v.HalfExtents.y, 0.001f);
        gpu.AxisZExtent[3] = std::max(v.HalfExtents.z, 0.001f);
        gpu.VelocityWeight = Mathematics::Vector4(Velocity(v.Volume), Math::Clamp01(v.Volume.Weight));
        gpu.Gust[0] = std::max(v.Volume.Turbulence, 0.0f);
        gpu.Gust[2] = std::max(v.Volume.GustScale, 0.001f);
        gpu.Gust[3] = std::max(v.Volume.BlendDistance, 0.0f);
        const auto travel = v.Profile.GustTravel();
        gpu.Mode = Mathematics::Vector4(static_cast<float>(v.Volume.BlendMode), travel.x, travel.y, v.Volume.GustSeed);
        if (v.Volume.IsGlobal)
        {
            // Global volumes have no bounds. Store up to four extra height knots in those lanes.
            const auto& settings = v.Profile.Settings();
            gpu.Gust.w = static_cast<float32>(settings.LayerCount);
            Mathematics::Vector4* slots[] = {&gpu.AxisXExtent, &gpu.AxisYExtent, &gpu.AxisZExtent, &gpu.CenterShape};
            for (uint32 i = 0; i < settings.LayerCount; ++i)
            {
                const auto& layer = settings.Layers[i];
                const auto velocity = layer.Velocity();
                *slots[i] = Mathematics::Vector4(velocity.x, velocity.y, layer.HeightMeters, -1.0f);
            }
        }
        out.push_back(gpu);
    }
}


} // namespace WindDetails

} // namespace GameEngine::Engine::Renderer
