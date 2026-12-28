#include "SceneView/SplineTool/SplineDrapeCache.h"

#include "Components/Spline/SplineComponent.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECS.h"
#include "Scene/SceneTlas.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"

#include <algorithm>
#include <tuple>
#include <utility>

namespace GameEngine::Editor::SceneTools
{
namespace
{

using Mathematics::Vector3;

} // namespace

void SplineDrapeCache::BeginPass(const Mathematics::WorldPosition* cameraPosition)
{
    ++m_Pass;
    m_HasCameraPosition = cameraPosition != nullptr;
    if (cameraPosition)
        m_CameraPosition = *cameraPosition;
    m_Edits.clear();
    m_AtRest.clear();
    m_Waiting.clear();
    m_GroundRead = false;
}

void SplineDrapeCache::Request(ECS::World& world,
                               const SplineECS::SplineService& splineService,
                               ECS::EntityHandle entity,
                               const Components::SplineComponent& component,
                               const Spline::SplineData& data,
                               const Mathematics::WorldPosition& anchor,
                               const Mathematics::Matrix4x4& frameM,
                               bool wantEdges,
                               bool selected)
{
    Entry& entry = m_Entries.GetOrInsert(entity);
    const bool isNew = entry.LastSeen == 0u;
    const bool runChanged =
        isNew ||
        entry.DataIndex != component.SplineDataIndex ||
        entry.Generation != component.SplineDataGeneration ||
        entry.DataVersion != data.Version ||
        entry.Anchor != anchor ||
        entry.FrameMatrix != frameM;
    if (runChanged)
    {
        // The line that stays until the first rays of the new run is in meters from its own anchor.
        if (entry.Anchor != anchor)
            entry.Built = {};
        entry.DataIndex = component.SplineDataIndex;
        entry.Generation = component.SplineDataGeneration;
        entry.DataVersion = data.Version;
        entry.Anchor = anchor;
        entry.FrameMatrix = frameM;
        // The scene digest reads the run's bounds in the frame of the anchor.
        entry.RunBounds = SplineRecipes::RunFrameBounds(splineService, component.SplineDataIndex,
                                                        component.SplineDataGeneration, frameM);
        // The ground read takes a 32-bit world box. Its edges round by at most 1.5 steps of a 32-bit value
        // (47 mm at 300 km, 1.5 m at 10,000 km), inside the read's slack of kGroundReadSlackMetres.
        const Mathematics::Matrix4x4 worldBoxM =
            Mathematics::Matrix4x4::Translation(anchor - Mathematics::WorldPosition{}) * frameM;
        entry.GroundReach = SplineRecipes::GroundReach(
            SplineRecipes::RunFrameBounds(splineService, component.SplineDataIndex, component.SplineDataGeneration,
                                          worldBoxM),
            SplineRecipes::kGroundReadSlackMetres);
        entry.SceneDigest.TlasVersion = SplineRecipes::SceneConformDigest::kNotRead;
        entry.RunBuilt = false;
        DropBuild(entry);
        // An edit shows in its frame, also while other splines wait. A spline that the view draws for the first time
        // is one only when it is selected: a scene that opens has many. New ground is no edit: it comes while the
        // camera moves.
        entry.IsEdit = selected || !isNew;
    }
    // The drape measures the ground under the run, so that ground is one of its inputs: without
    // it the displayed centerline keeps a pre-bake (or pre-sculpt) altitude while the placed
    // pieces, which observe the same revision, move off it.
    if (!std::exchange(m_GroundRead, true))
        m_Ground.Read(world, /*conforms by raycast*/ nullptr);
    const uint64_t surfaceRevision =
        m_Ground.Revision(world, entry.Ground, entry.GroundReach, SplineRecipes::ConformGroundTerms::Heights);
    entry.LastSeen = m_Pass;
    DrapeRequest& request = (entry.IsEdit ? m_Edits : m_AtRest).emplace_back();
    request.Entity = entity;
    request.Data = &data;
    request.SurfaceRevision = surfaceRevision;
    request.WantsEdges = wantEdges;
    request.IsSelected = selected;
    request.LastEdit = entry.LastEdit;
}

const SplineDrapeCache::Drape& SplineDrapeCache::DrapeOf(ECS::EntityHandle entity) const
{
    return m_Entries.Find(entity)->Built;
}

void SplineDrapeCache::CastRays(ECS::World& world)
{
    if (m_Edits.empty() && m_AtRest.empty())
    {
        m_TlasReader.Stop();
    }
    else
    {
        Scene::SceneTlas* const tlas = m_TlasReader.Ready(world);
        if (tlas)
        {
            CastForEdits(world, *tlas);
            ReadMeshesInTurn(world, *tlas);
        }
        GatherWaiting();
        if (tlas)
            CastForWaiting(world, *tlas);
        m_TlasReader.RequestNext(world);
    }

    const uint64_t pass = m_Pass;
    m_Entries.EraseIf([pass](ECS::EntityHandle, const Entry& entry)
                      { return pass - entry.LastSeen > kSplineCacheEvictAfterPasses; });
}

void SplineDrapeCache::CastForEdits(ECS::World& world, Scene::SceneTlas& tlas)
{
    DrapeBudget budget = kDrapeEditBudget;
    // The one that waits the longest for rays first, so that each has its turn when the time ends before the edits do.
    Sort(m_Edits, EditsBefore, budget);
    m_GroupTime = {};
    // Each round gives one group to every build that has rays left.
    bool anyLeft = true;
    while (anyLeft && HasRoom(budget))
    {
        anyLeft = false;
        for (const DrapeRequest& edit : m_Edits)
        {
            const Entry& entry = *m_Entries.Find(edit.Entity);
            if (!entry.Building)
                budget.Time -= m_ShowTime; // its line is shown after the rounds
            if (!HasRoom(budget))
                break;
            if (!entry.Building || entry.Build.RaysLeft() > 0u)
                anyLeft = CastGroup(world, tlas, edit, budget) || anyLeft;
        }
    }
    for (const DrapeRequest& edit : m_Edits)
    {
        Entry& entry = *m_Entries.Find(edit.Entity);
        if (!entry.Building)
            continue; // it got no ray: its turn comes in a later pass
        ShowBuild(edit, entry);
        entry.IsEdit = false;
        entry.LastEdit = m_Pass;
    }
}

bool SplineDrapeCache::EditsBefore(const DrapeRequest& a, const DrapeRequest& b)
{
    return std::make_tuple(a.LastEdit, a.Entity) < std::make_tuple(b.LastEdit, b.Entity);
}

void SplineDrapeCache::ReadMeshesInTurn(ECS::World& world, Scene::SceneTlas& tlas)
{
    const uint64_t version = tlas.Version();
    const std::chrono::steady_clock::time_point start = m_Clock();
    const size_t first = m_NextMeshRead < m_AtRest.size() ? m_NextMeshRead : 0u;
    for (size_t turn = 0; turn < m_AtRest.size(); ++turn)
    {
        const size_t line = (first + turn) % m_AtRest.size();
        Entry& entry = *m_Entries.Find(m_AtRest[line].Entity);
        // A build reads the meshes under its run when it begins.
        if (!entry.RunBuilt || entry.Building || entry.SceneDigest.TlasVersion == version)
            continue;
        if (m_Clock() - start >= kDrapeMeshReadTime)
        {
            m_NextMeshRead = line;
            return;
        }
        ReadMeshesUnder(world, tlas, entry);
    }
}

void SplineDrapeCache::ReadMeshesUnder(ECS::World& world, Scene::SceneTlas& tlas, Entry& entry)
{
    if (SplineRecipes::RefreshSceneConformDigest(world, tlas, entry.Anchor, entry.RunBounds, entry.SceneDigest))
        ++m_SceneDigestRefreshCount;
}

void SplineDrapeCache::GatherWaiting()
{
    for (const DrapeRequest& request : m_AtRest)
    {
        Entry& entry = *m_Entries.Find(request.Entity);
        const bool lacksEdges = request.WantsEdges && !entry.HasEdges;
        const bool waits = !entry.RunBuilt || lacksEdges || entry.OverPendingMesh ||
                           entry.SurfaceRevision != request.SurfaceRevision ||
                           entry.SceneRevision != entry.SceneDigest.Value;
        if (!waits || (request.WantsEdges && !entry.BuildHasEdges))
            DropBuild(entry);
        if (!waits)
        {
            entry.WaitingSince = 0u;
            continue;
        }
        if (entry.WaitingSince == 0u)
            entry.WaitingSince = m_Pass;
        DrapeRequest& waiting = m_Waiting.emplace_back(request);
        waiting.CompletesEdit = request.IsSelected && (!entry.RunBuilt || lacksEdges);
        waiting.WaitingSince = entry.WaitingSince;
        waiting.DistanceSquared = DistanceSquaredToCamera(entry);
    }
}

void SplineDrapeCache::CastForWaiting(ECS::World& world, Scene::SceneTlas& tlas)
{
    DrapeBudget budget = kDrapePassBudget;
    Sort(m_Waiting, BuildsBefore, budget);
    const auto firstOther = std::ranges::find(m_Waiting, false, &DrapeRequest::CompletesEdit);
    const std::span<const DrapeRequest> edits(m_Waiting.begin(), firstOther);
    const std::span<const DrapeRequest> others(firstOther, m_Waiting.end());
    // Neither kind can hold the other: each has half of the budget, one group of rays at least, and what the other
    // one leaves.
    const DrapeBudget half{budget.Rays / 2u, budget.Time / 2};
    DrapeBudget left = CastInOrder(world, tlas, edits, half);
    left = CastInOrder(world, tlas, others, {left.Rays + half.Rays, left.Time + half.Time});
    if (left.Time.count() > 0)
        CastInOrder(world, tlas, edits, left);
}

void SplineDrapeCache::Sort(std::vector<DrapeRequest>& requests, RequestOrder before, DrapeBudget& budget)
{
    const std::chrono::steady_clock::time_point start = m_Clock();
    std::sort(requests.begin(), requests.end(), before);
    budget.Time -= m_Clock() - start;
}

DrapeBudget SplineDrapeCache::CastInOrder(ECS::World& world, Scene::SceneTlas& tlas,
                                          std::span<const DrapeRequest> requests, DrapeBudget budget)
{
    m_GroupTime = {};
    for (const DrapeRequest& request : requests)
    {
        Entry& entry = *m_Entries.Find(request.Entity);
        if (entry.WaitingSince == 0u)
            continue; // it ended in this pass
        bool hasRaysLeft = true;
        while (hasRaysLeft && HasRoom(budget))
            hasRaysLeft = CastGroup(world, tlas, request, budget);
        if (hasRaysLeft)
            break;
        ShowBuild(request, entry);
        budget.Time -= m_ShowTime;
    }
    return budget;
}

// The selected splines that complete an edit first, then the longest wait, then the nearest to the camera.
bool SplineDrapeCache::BuildsBefore(const DrapeRequest& a, const DrapeRequest& b)
{
    return std::make_tuple(!a.CompletesEdit, a.WaitingSince, a.DistanceSquared, a.Entity) <
           std::make_tuple(!b.CompletesEdit, b.WaitingSince, b.DistanceSquared, b.Entity);
}

bool SplineDrapeCache::HasRoom(const DrapeBudget& budget) const
{
    return budget.Rays > 0u && (m_GroupTime.count() == 0 || budget.Time >= m_GroupTime);
}

bool SplineDrapeCache::CastGroup(ECS::World& world, Scene::SceneTlas& tlas, const DrapeRequest& request,
                                 DrapeBudget& budget)
{
    GE_CPU_PROFILE_SCOPE("SplineDrapeCache.CastGroup");
    const std::chrono::steady_clock::time_point start = m_Clock();
    Entry& entry = *m_Entries.Find(request.Entity);
    if (!entry.Building)
    {
        if (!m_SpareBuilds.empty())
        {
            entry.Build = std::move(m_SpareBuilds.back());
            m_SpareBuilds.pop_back();
        }
        entry.Build.Begin(*request.Data, entry.Anchor, entry.FrameMatrix, request.WantsEdges,
                          Components::SplineConformTarget::Scene);
        ReadMeshesUnder(world, tlas, entry);
        entry.Building = true;
        entry.BuildHasEdges = request.WantsEdges;
        // A build over several passes keeps the revisions of its first ray: a change after it builds again.
        entry.BuildSurfaceRevision = request.SurfaceRevision;
        entry.BuildSceneRevision = entry.SceneDigest.Value;
    }
    const uint32_t rays = entry.Build.Cast(world, std::min(kDrapeRaysPerGroup, budget.Rays));
    m_RayCount += rays;
    const bool hasRaysLeft = entry.Build.RaysLeft() > 0u;
    // A page that lands between two parts under a coarse sample must change the revision. A part that found the
    // finest ground alone says nothing about the rest of the run, nor about the line that stands.
    const SplineRecipes::ConformMissTally& tally = entry.Build.Tally();
    if (!hasRaysLeft || tally.CoarseHeights > 0u || tally.Misses > 0u)
        entry.Ground.RecordBuild(tally);
    m_GroupTime = m_Clock() - start;
    budget.Rays -= rays;
    budget.Time -= m_GroupTime;
    return hasRaysLeft;
}

void SplineDrapeCache::ShowBuild(const DrapeRequest& request, Entry& entry)
{
    const std::chrono::steady_clock::time_point start = m_Clock();
    entry.Build.Write(entry.Built.Polylines);
    BuildSplineDrapedKnotHeights(*request.Data, entry.Built.Polylines.Center, entry.Built.KnotDrapedY);
    entry.Built.Bounds = Mathematics::AABB::FromPoints(entry.Built.Polylines.Center);
    entry.Built.Bounds.Expand(Mathematics::AABB::FromPoints(entry.Built.Polylines.Left));
    entry.Built.Bounds.Expand(Mathematics::AABB::FromPoints(entry.Built.Polylines.Right));
    m_ShowTime = m_Clock() - start;
    if (entry.Build.RaysLeft() > 0u)
        return;
    entry.RunBuilt = true;
    entry.HasEdges = entry.BuildHasEdges;
    entry.SurfaceRevision = entry.BuildSurfaceRevision;
    entry.SceneRevision = entry.BuildSceneRevision;
    entry.OverPendingMesh = entry.Build.Tally().PendingBvh > 0u;
    entry.WaitingSince = 0u;
    DropBuild(entry);
}

void SplineDrapeCache::DropBuild(Entry& entry)
{
    if (!entry.Building)
        return;
    entry.Building = false;
    m_SpareBuilds.push_back(std::move(entry.Build));
}

// The distance to the nearest point of the run's bounds, in the frame of the run's anchor: 0 for a run that passes under
// the camera, and with no camera.
float SplineDrapeCache::DistanceSquaredToCamera(const Entry& entry) const
{
    if (!m_HasCameraPosition)
        return 0.0f;
    const Vector3 camera = m_CameraPosition - entry.Anchor;
    return (Mathematics::ClosestPointOnAABB(camera, entry.RunBounds) - camera).LengthSquared();
}

} // namespace GameEngine::Editor::SceneTools
