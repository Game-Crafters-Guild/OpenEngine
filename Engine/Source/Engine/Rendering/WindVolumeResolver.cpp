#include "Engine/Rendering/WindVolumeResolver.h"

#include "Components/Rendering/WindVolume.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace GameEngine::Engine::Renderer
{
namespace
{

struct ExtractedWindVolume
{
    Components::WindVolume Volume{};
    ECS::EntityHandle Entity;
    Mathematics::WorldPosition Center{};
    Mathematics::Vector3 AxisX{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 AxisY{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 AxisZ{0.0f, 0.0f, 1.0f};
    Mathematics::Vector3 HalfExtents{0.5f, 0.5f, 0.5f};
    bool ValidSpatial = true;
};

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
    return t * t * (3.0f - 2.0f * t);
}

void HashBytes(uint64& hash, const void* data, std::size_t size)
{
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < size; ++i)
    {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
}

int32 Quantize(float value, float scale)
{
    return static_cast<int32>(std::lround(value * scale));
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

// Extraction runs once per tick per caller; the scratch keeps its capacity across calls
// instead of allocating per frame. thread_local because ResolveAt is also called from
// package extraction systems on their own threads.
std::vector<ExtractedWindVolume>& ExtractVolumes(ECS::World& world)
{
    static thread_local std::vector<ExtractedWindVolume> volumes;
    volumes.clear();
    world.Query<ECS::Read<Components::WindVolume>, ECS::Read<Components::WorldTransform>>().Each(
        [](ECS::EntityHandle entity, const Components::WindVolume& volume, const Components::WorldTransform& transform)
        { volumes.push_back(ExtractVolume(entity, volume, transform)); });

    std::sort(volumes.begin(), volumes.end(), [](const ExtractedWindVolume& a, const ExtractedWindVolume& b)
    {
        if (a.Volume.Priority != b.Volume.Priority)
            return a.Volume.Priority < b.Volume.Priority;
        return a.Entity < b.Entity;
    });

    return volumes;
}

} // namespace

ResolvedWind WindVolumeResolver::ResolveAt(ECS::World& world,
                                           const Mathematics::WorldPosition& point,
                                           const ResolvedWind& baseWind)
{
    const auto& volumes = ExtractVolumes(world);

    // Both ends of each offset round once in the frame of the query point. The anchor is 0 within
    // kNearOriginFrameMeters, where the offset keeps the bits of the 32-bit world difference.
    const Mathematics::WorldPosition anchor = point.FrameAnchor();
    const Mathematics::Vector3 framePoint = point - anchor;

    ResolvedWind result = baseWind;
    for (const ExtractedWindVolume& volume : volumes)
    {
        const Mathematics::Vector3 offset = framePoint - (volume.Center - anchor);
        const float influence = Math::Clamp01(volume.Volume.Weight) * SpatialWeight(volume, offset);
        if (influence <= 0.0f)
            continue;

        const Mathematics::Vector3 dir =
            Mathematics::Vector3(volume.Volume.DirectionX, volume.Volume.DirectionY, volume.Volume.DirectionZ)
                .NormalizeOr(kFallbackWindDirection);

        const ResolvedWind target{
            dir.x * std::max(volume.Volume.Speed, 0.0f),
            dir.y * std::max(volume.Volume.Speed, 0.0f),
            dir.z * std::max(volume.Volume.Speed, 0.0f),
            std::max(volume.Volume.Turbulence, 0.0f),
            std::max(volume.Volume.GustFrequency, 0.0f),
            std::max(volume.Volume.GustScale, 0.001f),
            influence};

        if (volume.Volume.BlendMode == Components::WindVolumeBlendMode::Override)
        {
            result.VelocityX += (target.VelocityX - result.VelocityX) * influence;
            result.VelocityY += (target.VelocityY - result.VelocityY) * influence;
            result.VelocityZ += (target.VelocityZ - result.VelocityZ) * influence;
            result.Turbulence += (target.Turbulence - result.Turbulence) * influence;
            result.GustFrequency += (target.GustFrequency - result.GustFrequency) * influence;
            result.GustScale += (target.GustScale - result.GustScale) * influence;
        }
        else if (target.VelocityX == 0.0f && target.VelocityY == 0.0f && target.VelocityZ == 0.0f)
        {
            result.VelocityX *= (1.0f - influence);
            result.VelocityY *= (1.0f - influence);
            result.VelocityZ *= (1.0f - influence);
            result.Turbulence *= (1.0f - influence);
            result.GustFrequency += (target.GustFrequency - result.GustFrequency) * influence;
            result.GustScale += (target.GustScale - result.GustScale) * influence;
        }
        else
        {
            result.VelocityX += target.VelocityX * influence;
            result.VelocityY += target.VelocityY * influence;
            result.VelocityZ += target.VelocityZ * influence;
            result.Turbulence += target.Turbulence * influence;
            result.GustFrequency += (target.GustFrequency - result.GustFrequency) * influence;
            result.GustScale += (target.GustScale - result.GustScale) * influence;
        }

        result.Weight = std::max(result.Weight, influence);
    }

    result.Turbulence = std::max(result.Turbulence, 0.0f);
    result.GustFrequency = std::max(result.GustFrequency, 0.0f);
    result.GustScale = std::max(result.GustScale, 0.001f);
    return result;
}

void WindVolumeResolver::ExtractGPU(ECS::World& world,
                                    const Mathematics::WorldPosition& frameOrigin,
                                    std::vector<Rendering::WindVolumeGPU>& out)
{
    const auto& volumes = ExtractVolumes(world);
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
        const Mathematics::Vector3 direction =
            Mathematics::Vector3(v.Volume.DirectionX, v.Volume.DirectionY, v.Volume.DirectionZ)
                .NormalizeOr(kFallbackWindDirection);
        const float speed = std::max(v.Volume.Speed, 0.0f);
        gpu.VelocityWeight[0] = direction.x * speed;
        gpu.VelocityWeight[1] = direction.y * speed;
        gpu.VelocityWeight[2] = direction.z * speed;
        gpu.VelocityWeight[3] = Math::Clamp01(v.Volume.Weight);
        gpu.Gust[0] = std::max(v.Volume.Turbulence, 0.0f);
        gpu.Gust[1] = std::max(v.Volume.GustFrequency, 0.0f);
        gpu.Gust[2] = std::max(v.Volume.GustScale, 0.001f);
        gpu.Gust[3] = std::max(v.Volume.BlendDistance, 0.0f);
        gpu.Mode[0] = static_cast<float>(v.Volume.BlendMode);
        out.push_back(gpu);
    }
}

uint64 WindVolumeResolver::QuantizedHash(const ResolvedWind& wind)
{
    uint64 hash = 1469598103934665603ull;
    const int32 values[] = {
        Quantize(wind.VelocityX, 1000.0f),
        Quantize(wind.VelocityY, 1000.0f),
        Quantize(wind.VelocityZ, 1000.0f),
        Quantize(wind.Turbulence, 1000.0f),
        Quantize(wind.GustFrequency, 1000.0f),
        Quantize(wind.GustScale, 1000.0f),
        Quantize(wind.Weight, 1000.0f),
    };
    HashBytes(hash, values, sizeof(values));
    return hash;
}

} // namespace GameEngine::Engine::Renderer
