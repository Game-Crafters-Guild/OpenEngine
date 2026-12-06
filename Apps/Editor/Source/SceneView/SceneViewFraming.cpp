#include "SceneView/SceneViewFraming.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Rect.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Common/Math.h"
#include "SceneView/SceneViewCameraRig.h"
#include "SceneView/SceneViewController.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainHeightSource.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"
#include "Types/InlineVector.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

// The ground of a planet: its relief shell about its center, the entity's exact position, as offsets from
// `anchor`. The shell's corners are found in double and rounded once.
bool PlanetGroundBounds(ECS::World& world, ECS::EntityHandle entity, const Components::Terrain& terrain,
                        const Components::WorldTransform& worldXf, const Mathematics::WorldPosition& anchor,
                        Mathematics::AABB& out)
{
    const auto* relief = world.GetComponent<Components::TerrainPlanetRelief>(entity);
    const float outer = relief ? TerrainECS::PlanetReliefShellOf(terrain.PlanetRadius, *relief).Outer
                               : terrain.PlanetRadius;
    if (!(outer > 0.0f))
        return false;
    const Mathematics::WorldPosition center = worldXf.GetPosition();
    const Mathematics::WorldPosition low{center.X - outer, center.Y - outer, center.Z - outer};
    const Mathematics::WorldPosition high{center.X + outer, center.Y + outer, center.Z + outer};
    out = {low - anchor, high - anchor};
    return true;
}

// The world height range of a tiled terrain's Full tiles (TerrainECS::FullTileHeightRange), not widened to
// the nominal band, so a flat terrain frames flat. False while no Full tile holds a range.
bool StreamedTileHeightRange(const TerrainECS::TerrainService& service, const Components::Terrain& terrain,
                             const TerrainECS::SurfaceHeightQuery& query, float& outLow, float& outHigh)
{
    const TerrainECS::TiledTerrainData* tiled =
        service.GetTiledTerrainData({terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (!tiled)
        return false;
    float32 minNormalized = 0.0f;
    float32 maxNormalized = 0.0f;
    if (!TerrainECS::FullTileHeightRange(*tiled, minNormalized, maxNormalized))
        return false;
    // The extremes keep a negative Height Scale from inverting the range.
    const float a = query.OriginY() + minNormalized * query.HeightScale();
    const float b = query.OriginY() + maxNormalized * query.HeightScale();
    outLow = std::min(a, b);
    outHigh = std::max(a, b);
    return true;
}

// A box of 32-bit world values as offsets from `anchor`.
Mathematics::AABB OffsetFromAnchor(const Mathematics::AABB& box, const Mathematics::WorldPosition& anchor)
{
    return {Mathematics::WorldPosition::FromVector3(box.min) - anchor,
            Mathematics::WorldPosition::FromVector3(box.max) - anchor};
}

// The ground of the terrain on `entity` as offsets from `anchor`: a planet's relief shell, or a planar terrain's
// footprint over its ground's height range (the base height while no tile has streamed). False with no terrain.
bool TerrainGroundBounds(ECS::World& world, ECS::EntityHandle entity, const Mathematics::WorldPosition& anchor,
                         Mathematics::AABB& out)
{
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    const auto* worldXf = world.GetComponent<Components::WorldTransform>(entity);
    if (!terrain || !worldXf)
        return false;
    if (terrain->Domain == Components::TerrainDomain::Spherical)
        return PlanetGroundBounds(world, entity, *terrain, *worldXf, anchor, out);

    TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    if (!service)
        return false;
    const TerrainECS::SurfaceHeightQuery query = service->SurfaceQuery(*terrain, *worldXf);
    if (!query.IsValid())
        return false;
    float low = query.OriginY();
    float high = query.OriginY();
    if (query.WholeMap())
        query.HeightRange(low, high);
    else
        StreamedTileHeightRange(*service, *terrain, query, low, high);
    const Mathematics::Rect footprint = query.Footprint();
    out = OffsetFromAnchor({{footprint.X, low, footprint.Y}, {footprint.Right(), high, footprint.Bottom()}}, anchor);
    return true;
}

// True when the tiled planar terrain of `terrain` publishes GPU height and surface tables (TerrainPublishesGpuPages).
bool PlanarTerrainPublishesGpuPages(const TerrainECS::TerrainService& service, const Components::Terrain& terrain)
{
    const TerrainECS::TerrainPages* pages = service.FindTerrainPages();
    const TerrainECS::TiledTerrainData* tiled =
        service.GetTiledTerrainData({terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    return pages && tiled &&
           TerrainECS::TerrainPublishesGpuPages(*pages, {tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration});
}

// The origin of the sector of `position`: the frame framing works in.
Mathematics::WorldPosition SectorOriginOf(const Mathematics::WorldPosition& position)
{
    Mathematics::Vector3Int sector;
    Mathematics::Vector3 local;
    position.ToSector(sector, local);
    return Mathematics::WorldPosition::FromSector(sector, Mathematics::Vector3{});
}

// The box of what `entity` draws, as offsets from `anchor`: its LocalBounds, or the ground of its terrain.
bool EntityWorldBounds(ECS::World& world, ECS::EntityHandle entity, const Mathematics::WorldPosition& anchor,
                       Mathematics::AABB& out)
{
    const auto* bounds = world.GetComponent<Components::LocalBounds>(entity);
    if (!bounds || bounds->Box.RadiusSquared() <= 0.0f)
        return TerrainGroundBounds(world, entity, anchor, out);

    const auto* worldXf = world.GetComponent<Components::WorldTransform>(entity);
    if (!worldXf)
        return false;

    out = bounds->Box.TransformToAABB(worldXf->ToMatrix4x4(worldXf->GetPosition() - anchor).Data());
    return true;
}

void AccumulateWorldBounds(ECS::World& world, ECS::EntityHandle entity, SubtreeWorldBounds& out)
{
    if (!entity.IsValid() || !world.IsValid(entity))
        return;

    Mathematics::AABB aabb;
    if (!EntityWorldBounds(world, entity, out.Anchor, aabb))
        return;
    if (!out.HasBounds)
    {
        out.Box = aabb;
        out.HasBounds = true;
        return;
    }

    out.Box.min.x = std::min(out.Box.min.x, aabb.min.x);
    out.Box.min.y = std::min(out.Box.min.y, aabb.min.y);
    out.Box.min.z = std::min(out.Box.min.z, aabb.min.z);
    out.Box.max.x = std::max(out.Box.max.x, aabb.max.x);
    out.Box.max.y = std::max(out.Box.max.y, aabb.max.y);
    out.Box.max.z = std::max(out.Box.max.z, aabb.max.z);
}

} // namespace

bool ComputeSubtreeWorldBounds(ECS::World& world, ECS::EntityHandle root, SubtreeWorldBounds& out)
{
    out = {};
    if (!root.IsValid() || !world.IsValid(root))
        return false;

    // Fallback target for the no-bounds case. WorldTransform is the rendered
    // truth; the local Transform position covers entities the hierarchy
    // system has not visited yet.
    Mathematics::WorldPosition rootPosition{};
    if (const auto* worldXf = world.GetComponent<Components::WorldTransform>(root))
        rootPosition = worldXf->GetPosition();
    else if (const auto* xf = world.GetComponent<Components::Transform>(root))
        rootPosition = xf->GetPosition();
    out.Anchor = SectorOriginOf(rootPosition);
    out.FallbackPosition = out.Anchor + (rootPosition - out.Anchor);

    AccumulateWorldBounds(world, root, out);

    std::vector<ECS::EntityHandle> descendants;
    Components::DescendantsOf(world, root, descendants);
    for (ECS::EntityHandle descendant : descendants)
        AccumulateWorldBounds(world, descendant, out);

    return true;
}

SubtreeWorldBounds ComputeSceneWorldBounds(ECS::World& world)
{
    SubtreeWorldBounds out;
    for (auto* archetype : world.GetAllArchetypes())
    {
        if (!archetype)
            continue;
        for (const auto& entity : archetype->CollectEntities())
        {
            const auto* bounds = world.GetComponent<Components::LocalBounds>(entity);
            const auto* worldXf = world.GetComponent<Components::WorldTransform>(entity);
            if (!bounds || bounds->Box.RadiusSquared() <= 0.0f || !worldXf)
                continue;
            if (!out.HasBounds)
                out.Anchor = SectorOriginOf(worldXf->GetPosition());
            AccumulateWorldBounds(world, entity, out);
        }
    }
    return out;
}

FramingTarget ComputeFramingTarget(const SubtreeWorldBounds& bounds)
{
    constexpr float kRadiusScale = 1.8f;
    constexpr float kMinimumDistance = 0.5f;
    constexpr float kNoBoundsDistance = 3.0f;
    if (!bounds.HasBounds)
        return {bounds.FallbackPosition, kNoBoundsDistance};
    return {bounds.Center(), std::max(bounds.Radius() * kRadiusScale, kMinimumDistance)};
}

bool ComputeLookAtPose(const Mathematics::WorldPosition& target, const Mathematics::Vector3& direction,
                       float distance, SceneViewCameraPose& out)
{
    const float length = std::sqrt(Mathematics::Vector3::Dot(direction, direction));
    if (length < 1.0e-6f)
        return false;
    const Mathematics::Vector3 look(direction.x / length, direction.y / length, direction.z / length);
    constexpr float kDegreesPerRadian = 180.0f / Mathematics::Pi;
    out.Position = target + look * -distance;
    out.YawDeg = std::atan2(look.z, look.x) * kDegreesPerRadian;
    out.PitchDeg = std::asin(look.y) * kDegreesPerRadian;
    out.Distance = distance;
    return true;
}

SceneViewCameraPose ComputePerspectiveFramingPose(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& bounds,
                                                  const SceneViewCameraPose& currentPose,
                                                  float fieldOfViewDeg, float aspect, float nearClip)
{
    using Mathematics::Vector3;
    const auto box = Mathematics::BoundingBox::FromMinMax(bounds.min, bounds.max);
    const Vector3 center = box.center;
    const Vector3 halfExtents = box.halfExtents;
    const Mathematics::WorldPosition pivot = anchor + center;
    // The camera's offset from the box's low corner, so a far camera compares sides in a small frame.
    const Vector3 fromLowCorner = currentPose.Position - (anchor + bounds.min);
    Vector3 look = Vector3(CameraRig::LookDirection(currentPose.YawDeg, currentPose.PitchDeg));

    // A box whose thin side is under a tenth of its largest is flat: seen level, it fills a strip of
    // the view. A floor counts as flat with everything that stands on it below that share of its size.
    constexpr float kFlatThicknessRatio = 0.1f;
    // The sine of 30 degrees: a flat box is never viewed closer to edge-on than that.
    constexpr float kMinimumPlaneViewSine = 0.5f;
    const float flatThickness = std::max({halfExtents.x, halfExtents.y, halfExtents.z}) * kFlatThicknessRatio;
    for (size_t axis = 0; axis < 3; ++axis)
    {
        if (halfExtents[axis] > flatThickness ||
            halfExtents[(axis + 1) % 3] <= flatThickness ||
            halfExtents[(axis + 2) % 3] <= flatThickness ||
            std::abs(look[axis]) >= kMinimumPlaneViewSine)
            continue;

        look[axis] = 0.0f;
        look = look.NormalizeOrZero() * std::sqrt(1.0f - kMinimumPlaneViewSine * kMinimumPlaneViewSine);
        // Only a camera past the low face views from that side, so a camera standing among the
        // objects on a floor views the floor from above.
        look[axis] = fromLowCorner[axis] < 0.0f ? kMinimumPlaneViewSine : -kMinimumPlaneViewSine;
        break;
    }

    SceneViewCameraPose result = currentPose;
    // look is a unit vector here, so the pose is always set.
    ComputeLookAtPose(pivot, look, nearClip, result);
    // The fit reads only the size of each corner's offset along right and up, so the sign of the
    // pan basis does not matter.
    Mathematics::Vector3F64 rigRight;
    Mathematics::Vector3F64 rigUp;
    CameraRig::PanBasis(result.YawDeg, result.PitchDeg, rigRight, rigUp);
    const Vector3 right = Vector3(rigRight);
    const Vector3 up = Vector3(rigUp);
    look = Vector3(CameraRig::LookDirection(result.YawDeg, result.PitchDeg));

    constexpr float kFramingPadding = 1.1f;
    const float tanHalfVertical = std::tan(Mathematics::ToRadians(fieldOfViewDeg) * 0.5f);
    const float tanHalfHorizontal = tanHalfVertical * aspect;
    float distance = box.Radius() + nearClip;
    const Mathematics::AABB centeredBounds{halfExtents * -1.0f, halfExtents};
    for (const Vector3& offset : centeredBounds.Corners())
    {
        const float depth = Vector3::Dot(offset, look);
        distance = std::max({distance, nearClip - depth,
                             kFramingPadding * std::abs(Vector3::Dot(offset, right)) / tanHalfHorizontal - depth,
                             kFramingPadding * std::abs(Vector3::Dot(offset, up)) / tanHalfVertical - depth});
    }

    result.Position = CameraRig::OrbitCameraPosition(pivot, result.YawDeg, result.PitchDeg, distance);
    result.Distance = distance;
    return result;
}

float ExpandFarClipForFraming(float farClip, float distance)
{
    constexpr float kFarClipDistanceScale = 2.0f;
    return std::max(farClip, distance * kFarClipDistanceScale);
}

float ExpandFarClipForPlanarTerrain(ECS::World& world, const Mathematics::WorldPosition& cameraPosition,
                                    float farClip)
{
    // One percent past the farthest corner, so that corner's depth stays in front of the far plane.
    constexpr float kFarCornerMargin = 1.01f;
    const TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    if (!service)
        return farClip;
    // A scene holds a few planar terrains: up to this count, the per-frame list takes no heap block.
    constexpr std::size_t kInlinePlanarTerrains = 4;
    InlineVector<ECS::EntityHandle, kInlinePlanarTerrains> planarTerrains;
    world.Query<ECS::Read<Components::Terrain>>().Each(
        [&planarTerrains](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            if (terrain.Domain == Components::TerrainDomain::Planar)
                planarTerrains.PushBack(entity);
        });
    // The views share one far plane, and a terrain drawn from its textures streams its CPU tiles out to it:
    // one such terrain keeps the plane at `farClip` for all.
    float required = farClip;
    for (ECS::EntityHandle entity : planarTerrains)
    {
        if (!PlanarTerrainPublishesGpuPages(*service, *world.GetComponent<Components::Terrain>(entity)))
            return farClip;
        // The ground as offsets from the camera, so each corner's distance is exact at any distance from the origin.
        Mathematics::AABB ground;
        if (!TerrainGroundBounds(world, entity, cameraPosition, ground))
            continue;
        for (const Mathematics::Vector3& corner : ground.Corners())
            required = std::max(required, corner.Length() * kFarCornerMargin);
    }
    return required;
}

bool SameCameraPlacement(const SceneViewCameraPose& a, const SceneViewCameraPose& b)
{
    return a.Position == b.Position && a.YawDeg == b.YawDeg &&
           a.PitchDeg == b.PitchDeg && a.Is2D == b.Is2D;
}

} // namespace GameEngine::Editor
