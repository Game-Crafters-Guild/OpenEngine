#include "SplineRecipes/Paving/SplinePavingController.h"

#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "../PlanarGroundSnapshot.h"
#include "../SplineSurfaceConformInternal.h"
#include "PavingAsyncBuild.h"
#include "PavingInputSignals.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/Paving/SplinePavingSanitize.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeValidation.h"
#include "SplineRecipes/Wake/RecipeSignals.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

// How far from its splines' centerlines a paving reads the ground: the widest member strip
// (ExtrudeGroundReach) and the widest curb.
float32 PavingGroundReach(const PavingWorld& pavings)
{
    float32 strip = kGroundReadSlackMetres;
    for (const auto& spline : pavings.Splines)
    {
        if (spline.Strip)
            strip = std::max(strip, ExtrudeGroundReach(*spline.Strip));
    }
    float32 curb = 0.0f;
    for (const PavingCandidate& candidate : pavings.Candidates)
        curb = std::max(curb, candidate.Recipe.BorderWidth);
    return strip + curb;
}

// The bounds of every group's splines (PavingGroup::Bounds), each widened on the ground by `reachMetres`, as one
// 32-bit world box (WorldReachOf).
Mathematics::AABB WorldReachOfGroups(const PavingWorld& pavings, float32 reachMetres)
{
    Mathematics::AABB reach = Mathematics::AABB::Empty();
    for (const PavingGroup& group : pavings.Groups)
        reach.Expand(WorldReachOf(group.Anchor, GroundReach(group.Bounds, reachMetres)));
    return reach;
}

// The built-in paving's linear base color: a flat mid gray, so a paving with no material
// renders as paving on the first try.
constexpr float32 kDefaultPavingGray = 0.5f;

GUID DefaultPavingMaterialGuid()
{
    return GUID::Derive(GUID::Null(), "engine/material/spline-paving-default");
}

GUID LidKeySpace(ECS::EntityHandle owner)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-paving-lid/" + owner.ToString());
}

GUID BorderKeySpace(ECS::EntityHandle owner)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-paving-border/" + owner.ToString());
}

GUID BandKeySpace(ECS::EntityHandle owner)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-paving-band/" + owner.ToString());
}

GUID CourseKeySpace(ECS::EntityHandle owner, const Components::MaterialRef& material)
{
    const GUID space = GUID::Derive(GUID::Null(), "engine/mesh/spline-paving-course/" + owner.ToString());
    return GUID::Derive(space, std::string(material.ToGuid().ToString()));
}

MaterialDocument DefaultPavingDocument()
{
    MaterialDocument document = MaterialDocument::CreateDefaultPBR("Spline Paving");
    document.properties["baseColor"] = std::vector<float>{kDefaultPavingGray, kDefaultPavingGray, kDefaultPavingGray, 1.0f};
    return document;
}

std::string_view ReasonFor(PavingRole role)
{
    switch (role)
    {
    case PavingRole::PavedBy:
        return kPavedByAnotherReason;
    case PavingRole::NothingToPave:
        return kNothingToPaveReason;
    case PavingRole::Owns:
        break;
    }
    return std::string_view();
}

bool HoldsCandidate(const PavingWorld& paved, ECS::EntityHandle entity)
{
    return std::any_of(paved.Candidates.begin(), paved.Candidates.end(),
                       [entity](const PavingCandidate& candidate) { return candidate.Entity == entity; });
}

void ReportPendingStates(const PavingWorld& observed, RecipeBuildStates& states)
{
    for (const PavingCandidate& candidate : observed.Candidates)
        states.Set(RecipeKind::Paving, candidate.Entity, BuildState::Pending);
}

void ReportHeldStates(const PavingWorld& observed, RecipeBuildStates& states)
{
    for (const PavingCandidate& candidate : observed.Candidates)
        states.Set(RecipeKind::Paving, candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
}

// Asks for the terrain heights under the strip of each road in `roads`, sorted, and returns whether each one has
// landed: a strip builds again in the update in which its region changes.
bool StripHeightsLanded(ECS::World& world, std::span<const ECS::EntityHandle> roads)
{
    const auto* splines = SplineECS::SplineService::TryGet();
    if (!splines)
        return true;
    bool landed = true;
    world.Query<ECS::Read<Components::SplineExtrude>, ECS::Read<Components::SplineComponent>,
                ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle road, const Components::SplineExtrude& strip, const Components::SplineComponent& spline,
            const Components::WorldTransform& transform)
        {
            if (!Components::ReadsSurface(strip) || !std::ranges::binary_search(roads, road))
                return;
            const Mathematics::WorldPosition anchor = transform.GetPosition().FrameAnchor();
            landed = RunHeightsLanded(world, *splines, spline.SplineDataIndex, spline.SplineDataGeneration, anchor,
                                      transform.ToMatrix4x4(transform.GetPosition() - anchor),
                                      ExtrudeGroundReach(strip)) &&
                     landed;
        });
    return landed;
}

void ReportInFlightStates(const PavingWorld& observed, bool heldForPickingData, RecipeBuildStates& states)
{
    if (heldForPickingData)
        ReportHeldStates(observed, states);
    else
        ReportPendingStates(observed, states);
}

} // namespace

struct SplinePavingController::AsyncBuildState
{
    struct PendingBuild
    {
        std::shared_ptr<PavingJobPayload> Payload;
        JobSystem::TaskHandle Task;
        ObservedState TargetObserved;
        PavingBuildStage Stage = PavingBuildStage::Planning;
    };

    std::optional<PendingBuild> Pending;
    // Cancelled handles kept until they finish so Shutdown and destruction can always join them.
    std::vector<JobSystem::TaskHandle> RetiredTasks;
};

SplinePavingController::SplinePavingController()
    : m_Async(std::make_unique<AsyncBuildState>()), m_Inputs(std::make_unique<PavingInputSignals>())
{
}

SplinePavingController::~SplinePavingController()
{
    CancelPendingBuild();
    JoinRetiredBuilds();
}

void SplinePavingController::WakeAll()
{
    m_AtRest = false;
    *m_Inputs = {};
}

void SplinePavingController::PruneRetiredTasks()
{
    std::erase_if(m_Async->RetiredTasks, [](const JobSystem::TaskHandle& task) { return !task.IsValid() || task.IsDone(); });
}

void SplinePavingController::CancelPendingBuild()
{
    if (!m_Async)
        return;
    if (m_Async->Pending)
    {
        if (m_Async->Pending->Payload)
            m_Async->Pending->Payload->Cancelled.store(true, std::memory_order_release);
        m_Async->Pending->Task.Cancel();
        if (m_Async->Pending->Task.IsValid())
            m_Async->RetiredTasks.push_back(std::move(m_Async->Pending->Task));
        m_Async->Pending.reset();
    }
    PruneRetiredTasks();
}

void SplinePavingController::JoinRetiredBuilds()
{
    if (!m_Async)
        return;
    for (JobSystem::TaskHandle& task : m_Async->RetiredTasks)
    {
        if (task.IsValid())
            task.Wait();
    }
    m_Async->RetiredTasks.clear();
}

void SplinePavingController::Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                    Rendering::MeshGPURegistry& meshRegistry,
                                    float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals)
{
    // A world reset destroys every chunk with no per-entity event: drop the bookkeeping first.
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (resetGeneration != m_LastWorldResetGeneration)
    {
        m_LastWorldResetGeneration = resetGeneration;
        CancelPendingBuild();
        m_Hold = {};
        m_HeldRoads.clear();
        m_PendingRoads.clear();
        for (auto& [ownerEntity, owner] : m_Owners)
        {
            owner.Lid.DropAfterWorldReset(&meshRegistry);
            owner.Border.DropAfterWorldReset(&meshRegistry);
            owner.Band.DropAfterWorldReset(&meshRegistry);
            for (CourseChunks& courses : owner.Courses)
                courses.Chunks.DropAfterWorldReset(&meshRegistry);
        }
        m_Owners.Clear();
        SetRoadTrims({});
        m_Approaches.clear();
        ++m_ApproachesVersion;
        m_Statuses.Clear();
        m_LastStates.Clear();
        m_LoggedNotices.Clear();
        m_Gate.MarkUnbuilt({});
        WakeAll();
    }
    PruneRetiredTasks();
    if (m_Materials.Update(renderServices))
        WakeAll();

    // Every signal is read, so that none stays raised for the next update.
    const bool inputsChanged = m_Inputs->Read(world);
    const bool hasPavings = RecipeCount() > 0u;
    bool groundMoved = false;
    if (hasPavings)
    {
        const uint64 position = signals.Ground().Position();
        groundMoved = std::exchange(m_GroundPosition, position) != position && signals.Ground().Follow(world, m_Ground);
    }
    const bool piecesLost = signals.PiecesLost() && !OutputsAlive(world);
    const bool audited = signals.TakeAuditTurn(RecipeCount()) < RecipeCount();
    // With no paving now and none before, there is nothing to observe or to retire.
    if (!hasPavings && world.Query<ECS::Read<Components::SplinePaving>>().Count() == 0u)
    {
        m_AtRest = true;
        return;
    }
    if (m_AtRest && !inputsChanged && !groundMoved && !piecesLost)
    {
        if (!audited)
            return;
        const bool missed = !LastObservationStands(world);
        signals.RecordAudit(m_Gate.LastSeen().Recipes.front().Entity, missed, "Spline Paving");
        if (!missed)
            return;
    }
    signals.CountObservation();
    m_AtRest = UpdatePavings(world, renderServices, meshRegistry, deltaSeconds, states, signals);
}

bool SplinePavingController::UpdatePavings(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                           Rendering::MeshGPURegistry& meshRegistry, float32 deltaSeconds,
                                           RecipeBuildStates& states, RecipeSignals& signals)
{
    const PavingWorld observed = GatherPavings(world);
    std::vector<ECS::EntityHandle> pavings;
    for (const PavingCandidate& candidate : observed.Candidates)
        pavings.push_back(candidate.Entity);
    std::ranges::sort(pavings);
    states.KeepOnly(RecipeKind::Paving, pavings);
    m_Inputs->FollowMaterials(observed.Candidates);
    if (observed.Candidates.empty())
    {
        CancelPendingBuild();
        if (HoldForStrips(world, {}))
            return false;
        m_Hold = {};
        m_HeldRoads.clear();
        m_PendingRoads.clear();
        if (RetireAll(world, &meshRegistry))
            world.ProcessCommands();
        SetRoadTrims({});
        m_Approaches.clear();
        ++m_ApproachesVersion;
        m_Statuses.Clear();
        m_LastStates.Clear();
        m_LoggedNotices.Clear();
        m_Gate.MarkUnbuilt({});
        return true;
    }
    // A paving came back while the regions of the last one waited to leave with the strips.
    if (m_Offer.Trims && !m_Async->Pending)
    {
        WithdrawOffer();
        m_PendingRoads.clear();
    }

    ObservedState current;
    for (const PavingCandidate& candidate : observed.Candidates)
    {
        const PavingSeamMaterial seamMaterial = PavingSeamMaterialOf(candidate.Recipe.Material);
        current.Recipes.push_back({candidate.Entity, PavingGeometryKey(candidate.Recipe),
                                   seamMaterial.Symmetry, seamMaterial.TilesPerUV});
    }
    current.Splines = observed.Splines;
    current.Junctions = observed.Junctions;
    for (const PavingGroup& group : observed.Groups)
        current.GroupAnchors.push_back(group.Anchor);
    // Every paving reads the ground under its runs: the lid lies on it.
    const Mathematics::AABB groundReach = WorldReachOfGroups(observed, PavingGroundReach(observed));
    current.SurfaceRevision = ObservedSurfaceRevision(
        true, signals.Ground().Revision(world, m_Ground, groundReach, ConformGroundTerms::HeightsAndBakes));

    if (m_Async->Pending)
    {
        AdvanceAsyncBuild(world, renderServices, meshRegistry, observed, current, states, signals);
        return false;
    }

    const ConformSurfaceReadiness readiness = ConformSurfaceState(world, WorldReachOfGroups(observed, 0.0f));
    const ECS::EntityHandle firstEntity = observed.Candidates.front().Entity;
    if (!m_Gate.ShouldRebuild(current, OutputsAlive(world), readiness, true, deltaSeconds, firstEntity))
    {
        if (m_Hold.Held)
        {
            ReportHeldStates(observed, states);
            Rebind(world, renderServices, observed);
            return false;
        }
        const BuildState waiting = StateWhileGateWaits(m_Gate, current);
        for (const PavingCandidate& candidate : observed.Candidates)
        {
            const auto* last = m_LastStates.Find(candidate.Entity);
            if (waiting == BuildState::Built && last)
                states.Set(RecipeKind::Paving, candidate.Entity, last->first, last->second);
            else
                states.Set(RecipeKind::Paving, candidate.Entity, waiting,
                           waiting == BuildState::Held ? kHeldForTerrainReason : std::string_view());
        }
        Rebind(world, renderServices, observed);
        return waiting == BuildState::Built;
    }

    PavingWorld paved = observed;
    JobSystem::WorkStealingThreadPool* jobSystem = world.GetJobSystem();
    if (jobSystem && !jobSystem->IsInlineMode())
    {
        auto payload = std::make_shared<PavingJobPayload>();
        payload->Built.SeamMaterials = SnapshotSeamMaterials(paved.Candidates);
        CopyRoads(paved);
        payload->Built.Paved = std::move(paved);
        JobSystem::TaskHandle task = jobSystem->Submit(
            [payload]() { RunPavingPlanning(*payload); }, JobSystem::JobPriority::Background);
        if (task.IsValid() && !task.IsCancelled())
        {
            if (!m_Hold.Held)
                HoldCandidateRoads(m_RoadTrims, payload->Built.Paved, m_PendingRoads);
            m_Async->Pending =
                AsyncBuildState::PendingBuild{std::move(payload), std::move(task), current, PavingBuildStage::Planning};
            m_MeshWait = {};
            ReportInFlightStates(observed, m_Hold.Held, states);
            Rebind(world, renderServices, observed);
            return false;
        }
        // Pool is shutting down: finish synchronously from the gathered payload.
        paved = std::move(payload->Built.Paved);
    }

    m_PendingRoads.clear();
    const bool worldDirty =
        RebuildSynchronous(world, renderServices, meshRegistry, observed, current, std::move(paved), states, signals);
    if (!m_Hold.Held)
        m_Gate.MarkBuilt(current);
    if (worldDirty)
        world.ProcessCommands();
    // One more observation tells whether the build itself changed an input.
    return false;
}

void SplinePavingController::SetRoadTrims(PavingRoadTrims trims)
{
    m_RoadTrims = std::move(trims);
    ++m_RoadTrimsVersion;
    WithdrawOffer();
}

PavedRoads SplinePavingController::Roads() const
{
    return {m_RoadTrims, m_RoadTrimsVersion, m_HeldRoads, m_PendingRoads, m_Offer.Trims ? &*m_Offer.Trims : nullptr,
            m_Offer.Version};
}

void SplinePavingController::WithdrawOffer()
{
    if (!m_Offer.Trims)
        return;
    m_Offer = {std::nullopt, m_Offer.Version + 1u, false};
}

bool SplinePavingController::OutputsAlive(const ECS::World& world) const
{
    const auto alive = [&world](const auto& entry)
    {
        const OwnerState& owner = entry.second;
        return owner.Lid.ChunksAlive(world) && owner.Border.ChunksAlive(world) && owner.Band.ChunksAlive(world) &&
               std::all_of(owner.Courses.begin(), owner.Courses.end(),
                           [&world](const CourseChunks& courses) { return courses.Chunks.ChunksAlive(world); });
    };
    return std::all_of(m_Owners.begin(), m_Owners.end(), alive);
}

bool SplinePavingController::LastObservationStands(ECS::World& world) const
{
    const ObservedState& seen = m_Gate.LastSeen();
    const auto recipeStands = [&world](const ObservedRecipe& recipe)
    {
        const auto* paving = world.GetComponent<Components::SplinePaving>(recipe.Entity);
        if (!paving)
            return false;
        const Components::SplinePaving sanitized = SanitizePavingRecipe(*paving);
        const PavingSeamMaterial material = PavingSeamMaterialOf(sanitized.Material);
        return PavingGeometryKey(sanitized) == recipe.Geometry && material.Symmetry == recipe.PatternSymmetry &&
               material.TilesPerUV == recipe.PatternTilesPerUV;
    };
    return OutputsAlive(world) && std::all_of(seen.Recipes.begin(), seen.Recipes.end(), recipeStands) &&
           std::all_of(seen.Splines.begin(), seen.Splines.end(), [&world](const PavingSplineObservation& spline)
                       { return ObservePavingSpline(world, spline.Entity) == spline; });
}

void SplinePavingController::DispatchOrFinishMeshing(ECS::World& world,
                                                     Engine::Renderer::RenderServices* renderServices,
                                                     Rendering::MeshGPURegistry& meshRegistry,
                                                     const PavingWorld& observed, const ObservedState& current,
                                                     ObservedState builtFor,
                                                     const std::shared_ptr<PavingJobPayload>& payload,
                                                     RecipeBuildStates& states)
{
    JobSystem::WorkStealingThreadPool* jobSystem = world.GetJobSystem();
    if (jobSystem && !jobSystem->IsInlineMode())
    {
        JobSystem::TaskHandle meshTask = jobSystem->Submit(
            [payload]() { RunPavingMeshing(*payload); }, JobSystem::JobPriority::Background);
        if (meshTask.IsValid() && !meshTask.IsCancelled())
        {
            m_Async->Pending = AsyncBuildState::PendingBuild{payload, std::move(meshTask), std::move(builtFor),
                                                             PavingBuildStage::Meshing};
            ReportPendingStates(observed, states);
            Rebind(world, renderServices, observed);
            return;
        }
    }

    // Job system detached or shutting down: finish meshing inline and commit.
    RunPavingMeshing(*payload);
    if (payload->UseGroundSnapshot && payload->SnapshotIncomplete)
    {
        payload->ResetMeshOutputs();
        payload->UseGroundSnapshot = false;
        payload->SnapshotIncomplete = false;
        if (!PreparePavingLiveGround(world, *payload, m_Hold, m_RoadTrims, m_HeldRoads))
        {
            m_PendingRoads.clear();
            ReportHeldStates(observed, states);
            return;
        }
        m_HeldRoads.clear();
        RunPavingMeshing(*payload);
    }
    m_Ground.RecordBuild(payload->Built.Misses);
    const bool worldDirty =
        CommitBuiltPaving(world, renderServices, meshRegistry, observed, current, builtFor, payload->Built, states);
    Rebind(world, renderServices, observed);
    if (worldDirty)
        world.ProcessCommands();
}

void SplinePavingController::AdvanceAsyncBuild(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                               Rendering::MeshGPURegistry& meshRegistry,
                                               const PavingWorld& observed, const ObservedState& current,
                                               RecipeBuildStates& states, RecipeSignals& signals)
{
    AsyncBuildState::PendingBuild& pending = *m_Async->Pending;
    if (!pending.Task.IsDone())
    {
        // The strips' heights load while the region is made.
        if (pending.Stage == PavingBuildStage::Meshing)
            (void)StripHeightsLanded(world, m_PendingRoads);
        ReportInFlightStates(observed, m_Hold.Held, states);
        Rebind(world, renderServices, observed);
        return;
    }

    const bool cancelled = !pending.Task.IsCompleted() || pending.Payload->Cancelled.load(std::memory_order_acquire);
    if (cancelled)
    {
        m_Async->Pending.reset();
        WithdrawOffer();
        if (!m_Hold.Held)
            m_PendingRoads.clear();
        ReportInFlightStates(observed, m_Hold.Held, states);
        Rebind(world, renderServices, observed);
        return;
    }

    if (pending.Stage == PavingBuildStage::Planning)
    {
        const std::shared_ptr<PavingJobPayload> payload = pending.Payload;
        const bool plansNoRegion = PlansNoRegion(payload->Built);
        const bool awaitsHeights = !PavingHeightsLanded(world, payload->Built);
        // The strips that the region trims are known at its end, which waits for them (HoldForStrips).
        std::vector<ECS::EntityHandle> roads;
        HoldCandidateRoads(m_RoadTrims, payload->Built.Paved, roads);
        (void)StripHeightsLanded(world, roads);
        if (plansNoRegion ? HoldForStrips(world, payload->Built.RoadTrims)
                          : (LandsOnSceneMeshes(payload->Built) && signals.HoldForMeshes(m_MeshWait)) || awaitsHeights)
        {
            // The plan stays: its rays, or its end, come in one of the next updates.
            ReportInFlightStates(observed, m_Hold.Held, states);
            Rebind(world, renderServices, observed);
            return;
        }
        ObservedState builtFor = std::move(pending.TargetObserved);
        m_Async->Pending.reset();
        if (plansNoRegion)
        {
            const bool worldDirty = CommitBuiltPaving(world, renderServices, meshRegistry, observed, current, builtFor,
                                                      payload->Built, states);
            Rebind(world, renderServices, observed);
            if (worldDirty)
                world.ProcessCommands();
            return;
        }

        if (SnapshotPavingGround(world, *payload))
        {
            payload->UseGroundSnapshot = true;
            m_Hold = {};
            m_HeldRoads.clear();
            HoldCandidateRoads(m_RoadTrims, payload->Built.Paved, m_PendingRoads);
            m_Ground.BeginBuild();
            builtFor.SurfaceRevision = current.SurfaceRevision;
        }
        else
        {
            payload->UseGroundSnapshot = false;
            if (!PreparePavingLiveGround(world, *payload, m_Hold, m_RoadTrims, m_HeldRoads))
            {
                m_PendingRoads.clear();
                ReportHeldStates(observed, states);
                return;
            }
            m_HeldRoads.clear();
            HoldRoads(m_RoadTrims, payload->Built.RoadTrims, m_PendingRoads);
            m_Ground.RecordBuild(payload->Built.Misses);
            builtFor.SurfaceRevision = current.SurfaceRevision;
        }

        DispatchOrFinishMeshing(world, renderServices, meshRegistry, observed, current, std::move(builtFor), payload,
                                states);
        return;
    }

    const bool lacksGround = pending.Payload->UseGroundSnapshot && pending.Payload->SnapshotIncomplete;
    if (!lacksGround && HoldForStrips(world, pending.Payload->Built.RoadTrims))
    {
        ReportPendingStates(observed, states);
        Rebind(world, renderServices, observed);
        return;
    }
    AsyncBuildState::PendingBuild completed = std::move(*m_Async->Pending);
    m_Async->Pending.reset();
    if (lacksGround)
    {
        completed.Payload->ResetMeshOutputs();
        completed.Payload->UseGroundSnapshot = false;
        completed.Payload->SnapshotIncomplete = false;
        if (!PreparePavingLiveGround(world, *completed.Payload, m_Hold, m_RoadTrims, m_HeldRoads))
        {
            m_PendingRoads.clear();
            ReportHeldStates(observed, states);
            return;
        }
        m_HeldRoads.clear();
        HoldRoads(m_RoadTrims, completed.Payload->Built.RoadTrims, m_PendingRoads);
        m_Ground.RecordBuild(completed.Payload->Built.Misses);
        completed.TargetObserved.SurfaceRevision = current.SurfaceRevision;
        DispatchOrFinishMeshing(world, renderServices, meshRegistry, observed, current,
                                std::move(completed.TargetObserved), completed.Payload, states);
        return;
    }

    if (completed.Payload->UseGroundSnapshot)
    {
        m_Ground.RecordBuild(completed.Payload->Built.Misses);
        // The pages that landed while the region was made do not build it again.
        if (m_Ground.StandsSince(completed.TargetObserved.SurfaceRevision))
            completed.TargetObserved.SurfaceRevision = current.SurfaceRevision;
    }
    const bool worldDirty = CommitBuiltPaving(world, renderServices, meshRegistry, observed, current,
                                              completed.TargetObserved, completed.Payload->Built, states);
    Rebind(world, renderServices, observed);
    if (worldDirty)
        world.ProcessCommands();
}

bool SplinePavingController::HoldForStrips(ECS::World& world, const PavingRoadTrims& next)
{
    if (!m_Offer.Trims || !std::ranges::equal(*m_Offer.Trims, next))
    {
        std::vector<ECS::EntityHandle> roads;
        HoldRoads(m_RoadTrims, next, roads);
        const auto hasStrip = [&world](ECS::EntityHandle road)
        { return world.IsValid(road) && world.HasComponent<Components::SplineExtrude>(road); };
        if (std::ranges::none_of(roads, hasStrip))
            return false;
        m_Offer = {next, m_Offer.Version + 1u, false};
        m_HeldRoads.clear();
        m_PendingRoads = std::move(roads);
    }
    return !m_Offer.StripsReady;
}

bool SplinePavingController::RebuildSynchronous(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                                Rendering::MeshGPURegistry& meshRegistry,
                                                const PavingWorld& observed, const ObservedState& current,
                                                PavingWorld paved, RecipeBuildStates& states, RecipeSignals& signals)
{
    PavingJobPayload payload;
    payload.Built.SeamMaterials = SnapshotSeamMaterials(paved.Candidates);
    payload.Built.Paved = std::move(paved);
    RunPavingPlanning(payload);
    if (LandsOnSceneMeshes(payload.Built) && signals.HoldForMeshes(m_Hold))
    {
        HoldCandidateRoads(m_RoadTrims, payload.Built.Paved, m_HeldRoads);
        ReportHeldStates(observed, states);
        return false;
    }
    // The meshes come in this update, so it waits for the strip of every road that the pavings sample.
    std::vector<ECS::EntityHandle> roads;
    HoldCandidateRoads(m_RoadTrims, payload.Built.Paved, roads);
    const bool regionsLanded = PavingHeightsLanded(world, payload.Built);
    const bool stripsLanded = StripHeightsLanded(world, roads);
    if (!regionsLanded || !stripsLanded)
    {
        m_Hold.Held = true;
        m_HeldRoads.clear();
        m_PendingRoads = std::move(roads);
        ReportPendingStates(observed, states);
        return false;
    }
    if (!PlansNoRegion(payload.Built))
    {
        if (SnapshotPavingGround(world, payload))
        {
            payload.UseGroundSnapshot = true;
            RunPavingMeshing(payload);
            if (payload.SnapshotIncomplete)
            {
                payload.ResetMeshOutputs();
                payload.UseGroundSnapshot = false;
                payload.SnapshotIncomplete = false;
            }
        }
        if (!payload.UseGroundSnapshot)
        {
            if (!PreparePavingLiveGround(world, payload, m_Hold, m_RoadTrims, m_HeldRoads))
            {
                ReportHeldStates(observed, states);
                return false;
            }
            m_HeldRoads.clear();
            RunPavingMeshing(payload);
        }
    }
    m_Ground.RecordBuild(payload.Built.Misses);
    return CommitBuiltPaving(world, renderServices, meshRegistry, observed, current, current, payload.Built, states);
}

bool SplinePavingController::CommitBuiltPaving(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                               Rendering::MeshGPURegistry& meshRegistry,
                                               const PavingWorld& observed, const ObservedState& current,
                                               const ObservedState& builtFor, BuiltPaving& built,
                                               RecipeBuildStates& states)
{
    const PavingWorld& paved = built.Paved;

    m_Hold = {};
    m_HeldRoads.clear();
    m_PendingRoads.clear();
    SetRoadTrims(std::move(built.RoadTrims));
    m_Approaches = std::move(built.Approaches);
    ++m_ApproachesVersion;
    if (!paved.Candidates.empty())
        ReportConformMisses(built.Misses, paved.Candidates.front().Entity, m_LoggedConformMisses);

    bool worldDirty = false;
    for (auto& [ownerEntity, owner] : m_Owners)
        owner.Built = false;
    m_Statuses.Clear();
    const auto removed = [&paved](ECS::EntityHandle entity, const auto&) { return !HoldsCandidate(paved, entity); };
    m_LastStates.EraseIf(removed);
    m_LoggedNotices.EraseIf(removed);
    const bool matchesCurrent = (current == builtFor);
    // Each group's candidates, then the next group's: a candidate's plan is its group's.
    uint32 groupIndex = 0;
    for (uint32 candidateIndex = 0; candidateIndex < paved.Candidates.size(); ++candidateIndex)
    {
        while (candidateIndex >= paved.Groups[groupIndex].First + paved.Groups[groupIndex].Count)
            ++groupIndex;
        const PavingGroup& group = paved.Groups[groupIndex];
        const PavingPlan& plan = built.Groups[groupIndex].Plan;
        // The paving's index in its group, the index its plan reads.
        const uint32 local = candidateIndex - group.First;
        const PavingCandidate& candidate = paved.Candidates[candidateIndex];
        const bool stillLive =
            world.IsValid(candidate.Entity) && world.HasComponent<Components::SplinePaving>(candidate.Entity);
        if (!stillLive)
            continue;
        const auto* nameComponent = world.GetComponent<Components::Name>(candidate.Entity);
        const std::string_view name = nameComponent ? nameComponent->View() : std::string_view();
        std::vector<std::string> notices = candidate.Notices;
        if (plan.Roles[local] == PavingRole::NothingToPave && paved.Sources[candidateIndex].Outline.empty())
            notices.push_back(NothingToPaveNotice(name.empty() ? std::string_view("This road") : name));
        ReportRecipeValidation(notices, name, candidate.Entity, m_LoggedNotices.GetOrInsert(candidate.Entity));
        PavingStatus& status = m_Statuses.GetOrInsert(candidate.Entity);
        status.Entity = candidate.Entity;
        status.Role = plan.Roles[local];
        status.PavedBy = plan.Roles[local] == PavingRole::PavedBy
                             ? paved.Candidates[group.First + plan.PavedBy[local]].Entity
                             : ECS::EntityHandle{};
        status.Junctions =
            ResolvePavingJunctions(CandidatesOf(paved, group), SourcesOf(paved, group), plan, local, built.HardCuts);
        status.Notices = std::move(notices);
        if (const PavingSeamSymmetryRead* read = built.SeamSymmetries.Find(candidate.Entity))
        {
            status.SeamPatternMixed = read->Mixed;
            if (!read->Mixed)
                status.SeamPatternSymmetry = read->Symmetry;
            if (!read->MixedOwners)
                status.SeamMaterialPaving = read->Owner;
        }

        std::pair<BuildState, std::string_view>& last = m_LastStates.GetOrInsert(candidate.Entity);
        last = {plan.Roles[local] == PavingRole::NothingToPave ? BuildState::Failed : BuildState::Built,
                ReasonFor(plan.Roles[local])};
        if (matchesCurrent)
            states.Set(RecipeKind::Paving, candidate.Entity, last.first, last.second);
        if (auto* meshes = built.MeshesByOwner.Find(candidate.Entity))
        {
            GE_CPU_PROFILE_SCOPE("SplinePaving.Rebuild.Upload");
            OwnerState& owner = m_Owners.GetOrInsert(candidate.Entity);
            owner.Built = true;
            worldDirty |= CommitOwner(world, renderServices, meshRegistry, candidate, owner, *meshes);
        }
    }

    if (!matchesCurrent)
        ReportPendingStates(observed, states);

    // An owner that owns no region now gives its chunks up.
    m_Owners.EraseIf([&world, &meshRegistry, &worldDirty](ECS::EntityHandle, OwnerState& owner)
    {
        if (owner.Built)
            return false;
        worldDirty |= RetireOwner(world, owner, &meshRegistry);
        return true;
    });

    m_Gate.MarkBuilt(builtFor);
    return worldDirty;
}

bool SplinePavingController::CommitOwner(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                         Rendering::MeshGPURegistry& registry,
                                         const PavingCandidate& owner, OwnerState& state, PavingOwnerMeshes& meshes)
{
    const Components::SplinePaving& recipe = owner.Recipe;
    state.Look = LookOf(renderServices, recipe);
    for (const auto& [material, courseMeshes] : meshes.Courses)
        state.Look.MaterialRevisions += m_Materials.Revision(renderServices, material);
    const Components::MaterialRef borderMaterial = recipe.BorderMaterial.IsNull() ? recipe.Material : recipe.BorderMaterial;
    bool worldDirty = state.Lid.CommitSlots(world, registry, owner.Entity, LidKeySpace(owner.Entity), meshes.Lids,
                                            RendererFor(renderServices, recipe.Material, state.Look),
                                            recipe.CastShadows);
    worldDirty |= state.Border.CommitSlots(world, registry, owner.Entity, BorderKeySpace(owner.Entity), meshes.Borders,
                                           RendererFor(renderServices, borderMaterial, state.Look), recipe.CastShadows);
    // The crossfade material is registered only for an owner that draws a band.
    const bool drawsBand = std::any_of(meshes.Bands.begin(), meshes.Bands.end(),
                                       [](const Mesh& band) { return !band.Vertices.empty(); });
    worldDirty |= state.Band.CommitSlots(world, registry, owner.Entity, BandKeySpace(owner.Entity), meshes.Bands,
                                         drawsBand ? BandRendererFor(renderServices, recipe.Material, state.Look)
                                                   : Components::MeshRenderer{},
                                         recipe.CastShadows);
    // A course material no seam draws any more gives its chunks up.
    for (auto chunks = state.Courses.begin(); chunks != state.Courses.end();)
    {
        const Components::MaterialRef& chunkMaterial = chunks->Material;
        const bool stillDrawn = std::any_of(meshes.Courses.begin(), meshes.Courses.end(),
                                            [&chunkMaterial](const auto& entry) { return entry.first == chunkMaterial; });
        if (stillDrawn)
        {
            ++chunks;
            continue;
        }
        worldDirty |= chunks->Chunks.Retire(world, &registry);
        chunks = state.Courses.erase(chunks);
    }
    for (auto& [material, courseMeshes] : meshes.Courses)
    {
        courseMeshes.resize(meshes.Lids.size());
        auto chunks = std::find_if(state.Courses.begin(), state.Courses.end(),
                                   [&material](const CourseChunks& course) { return course.Material == material; });
        if (chunks == state.Courses.end())
            chunks = state.Courses.insert(state.Courses.end(), CourseChunks{material, {}});
        worldDirty |= chunks->Chunks.CommitSlots(world, registry, owner.Entity, CourseKeySpace(owner.Entity, material),
                                                 courseMeshes, RendererFor(renderServices, material, state.Look),
                                                 recipe.CastShadows);
    }
    return worldDirty;
}

void SplinePavingController::Rebind(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                    const PavingWorld& paved)
{
    for (const PavingCandidate& candidate : paved.Candidates)
    {
        OwnerState* owner = m_Owners.Find(candidate.Entity);
        if (!owner)
            continue;
        const Components::SplinePaving& recipe = candidate.Recipe;
        OwnerLook look = LookOf(renderServices, recipe);
        for (const CourseChunks& courses : owner->Courses)
            look.MaterialRevisions += m_Materials.Revision(renderServices, courses.Material);
        if (owner->Look == look)
            continue;
        owner->Look = look;
        const Components::MaterialRef borderMaterial = recipe.BorderMaterial.IsNull() ? recipe.Material : recipe.BorderMaterial;
        owner->Lid.Rebind(world, RendererFor(renderServices, recipe.Material, look), recipe.CastShadows);
        owner->Border.Rebind(world, RendererFor(renderServices, borderMaterial, look), recipe.CastShadows);
        if (owner->Band.HasChunks())
            owner->Band.Rebind(world, BandRendererFor(renderServices, recipe.Material, look), recipe.CastShadows);
        for (CourseChunks& courses : owner->Courses)
            courses.Chunks.Rebind(world, RendererFor(renderServices, courses.Material, look), recipe.CastShadows);
    }
}

SplinePavingController::OwnerLook SplinePavingController::LookOf(Engine::Renderer::RenderServices* renderServices,
                                                                const Components::SplinePaving& recipe)
{
    OwnerLook look{recipe.Material, recipe.BorderMaterial, recipe.CastShadows, recipe.ReceiveShadows};
    look.MaterialRevisions = m_Materials.Revision(renderServices, recipe.Material) +
                            m_Materials.Revision(renderServices, recipe.BorderMaterial);
    return look;
}

Components::MeshRenderer SplinePavingController::RendererFor(Engine::Renderer::RenderServices* renderServices,
                                                             const Components::MaterialRef& material,
                                                             const OwnerLook& look)
{
    if (renderServices)
    {
        if (!m_DefaultMaterialRegistered && !renderServices->Materials().Registry().Find(DefaultPavingMaterialGuid()))
            renderServices->RegisterAndPrewarmMaterial(DefaultPavingMaterialGuid(), DefaultPavingDocument());
        m_DefaultMaterialRegistered = true;
    }
    Components::MaterialRef bound = m_Materials.Bindable(renderServices, material, DefaultPavingMaterialGuid());
    if (bound.IsNull())
        bound.Set(DefaultPavingMaterialGuid());

    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid = bound;
    renderer.shadowCasting = look.CastShadows ? Components::ShadowCasting::On : Components::ShadowCasting::Off;
    renderer.receiveShadows = look.ReceiveShadows;
    // Vertices replaced under a stable handle have no previous-frame match.
    renderer.motionVectors = false;
    return renderer;
}

Components::MeshRenderer SplinePavingController::BandRendererFor(Engine::Renderer::RenderServices* renderServices,
                                                                 const Components::MaterialRef& material,
                                                                 const OwnerLook& look)
{
    Components::MeshRenderer renderer = RendererFor(renderServices, material, look);
    if (!renderServices)
        return renderer;
    const GUID bound = renderer.materialAssetGuid.ToGuid();
    std::optional<MaterialDocument> document =
        bound == DefaultPavingMaterialGuid() ? std::optional(DefaultPavingDocument()) : PavingMaterialDocumentOf(material);
    // A material with no document to copy, one that still loads included, draws the band with uv0 only.
    if (!document)
        return renderer;
    document->properties["enableUV1Crossfade"] = true;
    const GUID crossfade = GUID::Derive(bound, "spline-paving/seam-crossfade");
    renderServices->RegisterAndPrewarmMaterial(crossfade, *document);
    renderer.materialAssetGuid.Set(crossfade);
    return renderer;
}

const PavingStatus* SplinePavingController::StatusOf(ECS::EntityHandle entity) const
{
    return m_Statuses.Find(entity);
}

void SplinePavingController::PrefillVergeMaterial(const ECS::World& world, ECS::EntityHandle road,
                                                  Components::SplineExtrude& recipe) const
{
    if (!recipe.VergeMaterial.IsNull())
        return;
    const Components::SplinePaving* first = nullptr;
    float32 firstMeters = 0.0f;
    for (const auto& [id, status] : m_Statuses)
    {
        const auto* paving = world.GetComponent<Components::SplinePaving>(status.Entity);
        if (!paving)
            continue;
        for (const PavingJunctionStatus& junction : status.Junctions)
        {
            if (junction.Road != road || junction.State != PavingJunctionState::Paved)
                continue;
            if (!first || junction.RoadMeters < firstMeters)
            {
                first = paving;
                firstMeters = junction.RoadMeters;
            }
        }
    }
    if (first)
        recipe.VergeMaterial = first->BorderMaterial.IsNull() ? first->Material : first->BorderMaterial;
}

bool SplinePavingController::RetireOwner(ECS::World& world, OwnerState& owner, Rendering::MeshGPURegistry* registry)
{
    bool worldDirty = owner.Lid.Retire(world, registry);
    worldDirty |= owner.Border.Retire(world, registry);
    worldDirty |= owner.Band.Retire(world, registry);
    for (CourseChunks& courses : owner.Courses)
        worldDirty |= courses.Chunks.Retire(world, registry);
    owner.Courses.clear();
    return worldDirty;
}

bool SplinePavingController::RetireAll(ECS::World& world, Rendering::MeshGPURegistry* registry)
{
    bool worldDirty = false;
    for (auto& [ownerEntity, owner] : m_Owners)
        worldDirty |= RetireOwner(world, owner, registry);
    m_Owners.Clear();
    return worldDirty;
}

void SplinePavingController::Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry)
{
    CancelPendingBuild();
    JoinRetiredBuilds();
    m_Hold = {};
    m_HeldRoads.clear();
    m_PendingRoads.clear();
    if (RetireAll(world, meshRegistry))
        world.ProcessCommands();
    m_LoggedNotices.Clear();
    m_LastStates.Clear();
    SetRoadTrims({});
    m_Approaches.clear();
    ++m_ApproachesVersion;
    m_Statuses.Clear();
    m_Gate.MarkUnbuilt({});
    WakeAll();
    m_DefaultMaterialRegistered = false;
    m_Materials.Clear();
}

} // namespace GameEngine::SplineRecipes
