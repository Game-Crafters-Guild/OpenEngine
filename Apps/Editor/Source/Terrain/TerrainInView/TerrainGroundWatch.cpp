#include "Terrain/TerrainInView/TerrainGroundWatch.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"
#include "SceneView/SceneViewFraming.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>

namespace GameEngine::Editor
{
namespace
{

// The ground before the action is read once, so a coarse answer counts. The new ground is waited for at the
// finest level: a coarse level can lie meters off the ground the camera keeps its height above.
constexpr TerrainECS::SurfaceHeightPolicy kBeforePolicy = TerrainECS::SurfaceHeightPolicy::AcceptCoarse;
constexpr TerrainECS::SurfaceHeightPolicy kAfterPolicy = TerrainECS::SurfaceHeightPolicy::RequireFinest;

// The planar ground under `position`, in world meters. A coarse answer fetches the finest page under the point
// once (SampleFinestSurfaceHeight). False off a planar terrain, while no page under the point is on the CPU,
// and under RequireFinest while the answer is still coarse.
bool SampleGround(ECS::World& world, const Mathematics::WorldPosition& position,
                  TerrainECS::SurfaceHeightPolicy policy, float& outGround)
{
    const TerrainECS::SurfaceHeightQuery query = TerrainECS::ResolveSurfaceHeightQuery(world, position);
    if (!query.IsValid() || query.IsSpherical())
        return false;
    TerrainECS::SurfaceHeightSample sample;
    if (!TerrainECS::SampleFinestSurfaceHeight(world, position, query, sample).Sampled)
        return false;
    if (policy == TerrainECS::SurfaceHeightPolicy::RequireFinest && sample.Detail != TerrainECS::SurfaceHeightDetail::Finest)
        return false;
    outGround = sample.Height;
    return true;
}

// True when the live terrain under `position` is built from its component as it is now: no base, size or
// density change waits for the extraction system, and a Function base has its height function. A
// terrain that is one heightfield, not tiles, is always current.
bool LiveGroundIsCurrent(ECS::World& world, const Mathematics::WorldPosition& position)
{
    TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    const TerrainECS::SurfaceHeightTerrain found = TerrainECS::FindSurfaceHeightTerrain(world, position);
    if (!service || !found.Terrain)
        return false;
    const Components::Terrain& terrain = *found.Terrain;
    const TerrainECS::TiledTerrainData* tiled =
        service->GetTiledTerrainData({terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (!tiled)
        return true;
    if (!service->IsTiledTerrainBaseReady(terrain))
        return false;
    const TerrainECS::TiledTerrainEdit edit =
        service->CompareTiledTerrainConfig(tiled->Config, terrain, TerrainECS::ResolveGeneratedNoiseRelief(world));
    return !edit.BaseChanged && !edit.Structural();
}

} // namespace

TerrainGroundWatch::TerrainGroundWatch(const SceneViewCameraPose& pose, float groundBefore)
    : m_Pose(pose), m_GroundBefore(groundBefore)
{
}

bool TerrainGroundWatch::IsGroundChange(const EditorChangeNotifications::ComponentChangedEvent& event)
{
    using ChangeKind = EditorChangeNotifications::ChangeKind;
    if (event.kind != ChangeKind::Commit && event.kind != ChangeKind::UndoRedo)
        return false;
    return event.componentType == ECS::GetComponentTypeId<Components::Terrain>() ||
           event.componentType == ECS::GetComponentTypeId<Components::TerrainModifierVolume>() ||
           event.componentType == ECS::GetComponentTypeId<Components::SplineComponent>() ||
           TerrainECS::IsTerrainEffectComponent(event.componentType);
}

bool TerrainGroundWatch::IsGroundChange(const EditorChangeNotifications::WorldStructureChangedEvent& event)
{
    using ChangeKind = EditorChangeNotifications::ChangeKind;
    return event.kind == ChangeKind::Commit || event.kind == ChangeKind::UndoRedo;
}

std::optional<TerrainGroundWatch> TerrainGroundWatch::Start(ECS::World& world, const SceneViewCameraPose& pose)
{
    float ground = 0.0f;
    if (pose.Is2D || !SampleGround(world, pose.Position, kBeforePolicy, ground) || !(pose.Position.Y > ground))
        return std::nullopt;
    return TerrainGroundWatch(pose, ground);
}

std::optional<float> TerrainGroundWatch::LiftedHeight(float cameraY, float groundBefore, float groundAfter)
{
    const float clearanceBefore = cameraY - groundBefore;
    const float clearanceAfter = cameraY - groundAfter;
    if (!(clearanceBefore > 0.0f) || clearanceAfter >= kMinimumClearance || clearanceAfter >= clearanceBefore)
        return std::nullopt;
    // A camera above the new ground rises to the minimum only, so a repeat of the same change finds it there.
    const float clearance = clearanceAfter > 0.0f ? kMinimumClearance : std::max(clearanceBefore, kMinimumClearance);
    const float lifted = groundAfter + clearance;
    if (!(lifted > cameraY))
        return std::nullopt;
    return lifted;
}

bool TerrainGroundWatch::Settle(ECS::World& world, const SceneViewCameraPose& current,
                                std::optional<SceneViewCameraPose>& outLift) const
{
    outLift.reset();
    if (!SameCameraPlacement(current, m_Pose))
        return true;
    float ground = 0.0f;
    if (!LiveGroundIsCurrent(world, current.Position) || !SampleGround(world, current.Position, kAfterPolicy, ground))
        return false;
    // Heights are planar-ground heights, which a float holds; only the camera's horizontal position is far.
    if (const std::optional<float> height =
            LiftedHeight(static_cast<float>(current.Position.Y), m_GroundBefore, ground))
    {
        outLift = current;
        outLift->Position.Y = *height;
    }
    return true;
}

} // namespace GameEngine::Editor
