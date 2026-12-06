#include "PhysicsECS/HeightFieldDataProvider.h"

#include "PhysicsECS/Components/HeightFieldColliderShape.h"

#include "Components/Transform.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Physics/PhysicsWorld.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::PhysicsECS
{
namespace
{

// Padding applied to heightfield wake boxes so bodies resting just outside
// the exact region bounds (or above/below the sampled heights) still wake.
constexpr float32 kWakeBoxPaddingMeters = 2.0f;

// The surface height at local point (x, z) of a heightfield of `sampleCount` samples a side over
// shape.sizeX x shape.sizeZ meters centered on the local origin, bilinear between the four samples
// around the point, in local meters. Empty outside the grid and where a sample is a hole.
std::optional<float32> SampleHeightFieldSurface(std::span<const float32> samples, uint32 sampleCount,
                                                const Components::HeightFieldColliderShape& shape, float32 x,
                                                float32 z)
{
    const uint32 last = sampleCount - 1u;
    const float32 gridX = (x + shape.sizeX * 0.5f) * static_cast<float32>(last) / shape.sizeX;
    const float32 gridZ = (z + shape.sizeZ * 0.5f) * static_cast<float32>(last) / shape.sizeZ;
    if (!(gridX >= 0.0f && gridZ >= 0.0f && gridX <= static_cast<float32>(last) &&
          gridZ <= static_cast<float32>(last)))
        return std::nullopt;
    const uint32 x0 = std::min(static_cast<uint32>(gridX), last - 1u);
    const uint32 z0 = std::min(static_cast<uint32>(gridZ), last - 1u);
    const float32 fx = gridX - static_cast<float32>(x0);
    const float32 fz = gridZ - static_cast<float32>(z0);
    const size_t row0 = static_cast<size_t>(z0) * sampleCount;
    const size_t row1 = row0 + sampleCount;
    const float32 s00 = samples[row0 + x0];
    const float32 s10 = samples[row0 + x0 + 1u];
    const float32 s01 = samples[row1 + x0];
    const float32 s11 = samples[row1 + x0 + 1u];
    if (s00 == Physics::kHeightFieldNoCollision || s10 == Physics::kHeightFieldNoCollision ||
        s01 == Physics::kHeightFieldNoCollision || s11 == Physics::kHeightFieldNoCollision)
        return std::nullopt;
    const float32 nearRow = Math::Lerp(s00, s10, fx);
    const float32 farRow = Math::Lerp(s01, s11, fx);
    return Math::Lerp(nearRow, farRow, fz) * shape.heightScale;
}

} // namespace

static HeightFieldDataProvider s_Provider = nullptr;

void SetHeightFieldDataProvider(HeightFieldDataProvider provider)
{
    s_Provider = provider;
}

HeightFieldDataProvider GetHeightFieldDataProvider()
{
    return s_Provider;
}

Physics::WorldBox HeightFieldRegionWorldBox(const Components::WorldTransform& wt,
                                            const Components::HeightFieldColliderShape& shape, uint32 sampleCount,
                                            int32 minX, int32 minZ, int32 maxX, int32 maxZ, float32 minRawHeight,
                                            float32 maxRawHeight)
{
    const float32 scaleX = shape.sizeX / static_cast<float32>(sampleCount - 1);
    const float32 scaleZ = shape.sizeZ / static_cast<float32>(sampleCount - 1);

    // The region's local box: the shape offset puts the grid's center at the local origin.
    const Mathematics::Vector3 localLow{-shape.sizeX * 0.5f + static_cast<float32>(minX) * scaleX,
                                        minRawHeight * shape.heightScale,
                                        -shape.sizeZ * 0.5f + static_cast<float32>(minZ) * scaleZ};
    const Mathematics::Vector3 localHigh{-shape.sizeX * 0.5f + static_cast<float32>(maxX) * scaleX,
                                         maxRawHeight * shape.heightScale,
                                         -shape.sizeZ * 0.5f + static_cast<float32>(maxZ) * scaleZ};

    // A negative height scale puts the low height above the high one: the two corners are put in order.
    Mathematics::AABB localBox = Mathematics::AABB::Empty();
    localBox.Expand(localLow);
    localBox.Expand(localHigh);

    // The box turns through the basis only, so it is an offset from the collider's position and 32 bits
    // hold it at any distance from the world origin. The position adds in double.
    const Mathematics::Matrix4x4 basis = wt.ToMatrix4x4(Mathematics::Vector3());
    Mathematics::AABB offsetBox =
        Mathematics::BoundingBox::FromMinMax(localBox.min, localBox.max).TransformToAABB(basis.Data());
    offsetBox.Inflate(Mathematics::Vector3{kWakeBoxPaddingMeters, kWakeBoxPaddingMeters, kWakeBoxPaddingMeters});
    const Mathematics::BoundingBox offsetBounds = Mathematics::BoundingBox::FromMinMax(offsetBox.min, offsetBox.max);
    return Physics::WorldBox{wt.GetPosition() + offsetBounds.center, offsetBounds.halfExtents};
}

void SettleBodiesOnHeightField(Physics::PhysicsWorld& physicsWorld, const Components::WorldTransform& wt,
                               const Components::HeightFieldColliderShape& shape, std::span<const float32> samples,
                               uint32 sampleCount, const Physics::WorldBox& wakeBox)
{
    std::vector<Physics::BodyBounds> bodies;
    physicsWorld.GetDynamicBodiesInAABB(wakeBox, bodies);
    if (!bodies.empty() && sampleCount >= 2u && samples.size() >= static_cast<size_t>(sampleCount) * sampleCount &&
        shape.sizeX > 0.0f && shape.sizeZ > 0.0f)
    {
        const Mathematics::Vector3 upAxis(wt.Basis[1].x, wt.Basis[1].y, wt.Basis[1].z);
        const float32 upScale = upAxis.Length();
        const Mathematics::Vector3 up = upAxis.Normalize();
        const float32 clearance = physicsWorld.GetContactDistance();
        for (const Physics::BodyBounds& body : bodies)
        {
            // The body's center in the collider's frame, in double: an offset from the collider's position.
            const Mathematics::WorldPosition local = Components::LocalPositionUnder(wt, body.bounds.Center);
            const std::optional<float32> surface = SampleHeightFieldSurface(
                samples, sampleCount, shape, static_cast<float32>(local.X), static_cast<float32>(local.Z));
            if (!surface)
                continue;
            // The gap along `up` from the surface to the lowest point of the body's bounds. It is a
            // difference of two local heights, so it is small at any distance from the world origin.
            const Mathematics::Vector3& halfSize = body.bounds.HalfExtents;
            const float32 reachAlongUp =
                halfSize.x * std::abs(up.x) + halfSize.y * std::abs(up.y) + halfSize.z * std::abs(up.z);
            const float32 gap = static_cast<float32>((local.Y - *surface) * upScale) - reachAlongUp;
            if (gap >= 0.0f)
                continue;
            Physics::Transform transform = physicsWorld.GetBodyTransform(body.body);
            transform.position = transform.position + up * (clearance - gap);
            physicsWorld.SetBodyTransform(body.body, transform, Physics::ActivationMode::Activate);
        }
    }
    physicsWorld.ActivateBodiesInAABB(wakeBox);
}

} // namespace GameEngine::PhysicsECS
