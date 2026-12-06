#include "SplineRecipes/Paving/SplinePavingController.h"

#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/CpuProfiler.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderServices.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "../PlanarGroundSnapshot.h"
#include "../SplineSurfaceConformInternal.h"
#include "PavingAsyncBuild.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SplineRecipes/Paving/SplinePavingSanitize.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeValidation.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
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
        states.Set(candidate.Entity, BuildState::Pending);
}

void ReportHeldStates(const PavingWorld& observed, RecipeBuildStates& states)
{
    for (const PavingCandidate& candidate : observed.Candidates)
        states.Set(candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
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

SplinePavingController::SplinePavingController() : m_Async(std::make_unique<AsyncBuildState>()) {}

SplinePavingController::~SplinePavingController()
{
    CancelPendingBuild();
    JoinRetiredBuilds();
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

void SplinePavingController::Update(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                    float32 deltaSeconds, RecipeBuildStates& states)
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
            owner.Lid.DropAfterWorldReset(&renderServices.GetMeshGPURegistry());
            owner.Border.DropAfterWorldReset(&renderServices.GetMeshGPURegistry());
            owner.Band.DropAfterWorldReset(&renderServices.GetMeshGPURegistry());
            for (CourseChunks& courses : owner.Courses)
                courses.Chunks.DropAfterWorldReset(&renderServices.GetMeshGPURegistry());
        }
        m_Owners.Clear();
        m_RoadTrims.Clear();
        m_Approaches.clear();
        ++m_ApproachesVersion;
        m_Statuses.Clear();
        m_LastStates.Clear();
        m_LoggedNotices.Clear();
        m_Gate.MarkUnbuilt();
    }
    PruneRetiredTasks();

    // Each frame reads what the gate compares; a rebuild reads the curves.
    const PavingWorld observed = GatherPavings(world, PavingGatherDepth::Observe);
    if (observed.Candidates.empty())
    {
        CancelPendingBuild();
        m_Hold = {};
        m_HeldRoads.clear();
        m_PendingRoads.clear();
        if (RetireAll(world, &renderServices.GetMeshGPURegistry()))
            world.ProcessCommands();
        m_RoadTrims.Clear();
        m_Approaches.clear();
        ++m_ApproachesVersion;
        m_Statuses.Clear();
        m_LastStates.Clear();
        m_LoggedNotices.Clear();
        m_Gate.MarkUnbuilt();
        return;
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
    const TerrainECS::TerrainModifierSystem* modifierSystem = ResolveTerrainModifierSystem();
    const Mathematics::AABB groundReach = WorldReachOfGroups(observed, PavingGroundReach(observed));
    current.SurfaceRevision = ObservedSurfaceRevision(
        true, m_Ground.Revision(world, modifierSystem, groundReach,
                                ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));

    if (m_Async->Pending)
    {
        AdvanceAsyncBuild(world, renderServices, observed, current, modifierSystem, groundReach, states);
        return;
    }

    bool outputsAlive = true;
    for (const auto& [ownerEntity, owner] : m_Owners)
    {
        outputsAlive &= owner.Lid.ChunksAlive(world) && owner.Border.ChunksAlive(world) && owner.Band.ChunksAlive(world);
        for (const CourseChunks& courses : owner.Courses)
            outputsAlive &= courses.Chunks.ChunksAlive(world);
    }
    const ConformSurfaceReadiness readiness = ConformSurfaceState(world, WorldReachOfGroups(observed, 0.0f));
    const ECS::EntityHandle firstEntity = observed.Candidates.front().Entity;
    if (!m_Gate.ShouldRebuild(current, outputsAlive, readiness, true, deltaSeconds, firstEntity))
    {
        if (m_Hold.Held)
        {
            ReportHeldStates(observed, states);
            Rebind(world, renderServices, observed);
            return;
        }
        const BuildState waiting = StateWhileGateWaits(m_Gate, current);
        for (const PavingCandidate& candidate : observed.Candidates)
        {
            const auto* last = m_LastStates.Find(candidate.Entity);
            if (waiting == BuildState::Built && last)
                states.Set(candidate.Entity, last->first, last->second);
            else
                states.Set(candidate.Entity, waiting, waiting == BuildState::Held ? kHeldForTerrainReason : std::string_view());
        }
        Rebind(world, renderServices, observed);
        return;
    }

    PavingWorld fullPaved = GatherPavings(world, PavingGatherDepth::Full);
    JobSystem::WorkStealingThreadPool* jobSystem = world.GetJobSystem();
    if (jobSystem && !jobSystem->IsInlineMode())
    {
        auto payload = std::make_shared<PavingJobPayload>();
        payload->Built.SeamMaterials = SnapshotSeamMaterials(fullPaved.Candidates);
        payload->Built.Paved = std::move(fullPaved);
        JobSystem::TaskHandle task = jobSystem->Submit(
            [payload]() { RunPavingPlanning(*payload); }, JobSystem::JobPriority::Background);
        if (task.IsValid() && !task.IsCancelled())
        {
            if (!m_Hold.Held)
                HoldCandidateRoads(m_RoadTrims, payload->Built.Paved.Splines, m_PendingRoads);
            m_Async->Pending =
                AsyncBuildState::PendingBuild{std::move(payload), std::move(task), current, PavingBuildStage::Planning};
            ReportInFlightStates(observed, m_Hold.Held, states);
            Rebind(world, renderServices, observed);
            return;
        }
        // Pool is shutting down: finish synchronously from the gathered payload.
        fullPaved = std::move(payload->Built.Paved);
    }

    m_PendingRoads.clear();
    const bool worldDirty = RebuildSynchronous(world, renderServices, observed, current, std::move(fullPaved), states);
    if (!m_Hold.Held)
    {
        // The build fetched pages and recorded what it read: the built revision is the ground after the build.
        current.SurfaceRevision = ObservedSurfaceRevision(
            true, m_Ground.Revision(world, modifierSystem, groundReach,
                                    ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));
        m_Gate.MarkBuilt(current);
    }
    if (worldDirty)
        world.ProcessCommands();
}

void SplinePavingController::DispatchOrFinishMeshing(ECS::World& world,
                                                     Engine::Renderer::RenderServices& renderServices,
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
    const bool worldDirty = CommitBuiltPaving(world, renderServices, observed, current, builtFor, payload->Built, states);
    Rebind(world, renderServices, observed);
    if (worldDirty)
        world.ProcessCommands();
}

void SplinePavingController::AdvanceAsyncBuild(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                               const PavingWorld& observed, const ObservedState& current,
                                               const TerrainECS::TerrainModifierSystem* modifierSystem,
                                               const Mathematics::AABB& groundReach, RecipeBuildStates& states)
{
    AsyncBuildState::PendingBuild& pending = *m_Async->Pending;
    if (!pending.Task.IsDone())
    {
        ReportInFlightStates(observed, m_Hold.Held, states);
        Rebind(world, renderServices, observed);
        return;
    }

    const bool cancelled = !pending.Task.IsCompleted() || pending.Payload->Cancelled.load(std::memory_order_acquire);
    if (cancelled)
    {
        m_Async->Pending.reset();
        if (!m_Hold.Held)
            m_PendingRoads.clear();
        ReportInFlightStates(observed, m_Hold.Held, states);
        Rebind(world, renderServices, observed);
        return;
    }

    if (pending.Stage == PavingBuildStage::Planning)
    {
        const std::shared_ptr<PavingJobPayload> payload = pending.Payload;
        ObservedState builtFor = std::move(pending.TargetObserved);
        m_Async->Pending.reset();
        if (PlansNoRegion(payload->Built))
        {
            const bool worldDirty =
                CommitBuiltPaving(world, renderServices, observed, current, builtFor, payload->Built, states);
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
            HoldCandidateRoads(m_RoadTrims, payload->Built.Paved.Splines, m_PendingRoads);
            builtFor.SurfaceRevision = ObservedSurfaceRevision(
                true, m_Ground.Revision(world, modifierSystem, groundReach,
                                        ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));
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
            builtFor.SurfaceRevision = ObservedSurfaceRevision(
                true, m_Ground.Revision(world, modifierSystem, groundReach,
                                        ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));
        }

        DispatchOrFinishMeshing(world, renderServices, observed, current, std::move(builtFor), payload, states);
        return;
    }

    AsyncBuildState::PendingBuild completed = std::move(*m_Async->Pending);
    m_Async->Pending.reset();
    if (completed.Payload->UseGroundSnapshot && completed.Payload->SnapshotIncomplete)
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
        completed.TargetObserved.SurfaceRevision = ObservedSurfaceRevision(
            true, m_Ground.Revision(world, modifierSystem, groundReach,
                                    ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));
        DispatchOrFinishMeshing(world, renderServices, observed, current, std::move(completed.TargetObserved),
                                completed.Payload, states);
        return;
    }

    if (completed.Payload->UseGroundSnapshot)
    {
        m_Ground.RecordBuild(completed.Payload->Built.Misses);
        if (current.SurfaceRevision == completed.TargetObserved.SurfaceRevision)
        {
            completed.TargetObserved.SurfaceRevision = ObservedSurfaceRevision(
                true, m_Ground.Revision(world, modifierSystem, groundReach,
                                        ConformSurfaceRevision(world, modifierSystem, UnboundedConformRun())));
        }
    }
    const bool worldDirty = CommitBuiltPaving(world, renderServices, observed, current, completed.TargetObserved,
                                              completed.Payload->Built, states);
    Rebind(world, renderServices, observed);
    if (worldDirty)
        world.ProcessCommands();
}

bool SplinePavingController::RebuildSynchronous(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                                const PavingWorld& observed, const ObservedState& current,
                                                PavingWorld paved, RecipeBuildStates& states)
{
    PavingJobPayload payload;
    payload.Built.SeamMaterials = SnapshotSeamMaterials(paved.Candidates);
    payload.Built.Paved = std::move(paved);
    RunPavingPlanning(payload);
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
    return CommitBuiltPaving(world, renderServices, observed, current, current, payload.Built, states);
}

bool SplinePavingController::CommitBuiltPaving(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                               const PavingWorld& observed, const ObservedState& current,
                                               const ObservedState& builtFor, BuiltPaving& built,
                                               RecipeBuildStates& states)
{
    const PavingWorld& paved = built.Paved;

    m_Hold = {};
    m_HeldRoads.clear();
    m_PendingRoads.clear();
    m_RoadTrims = std::move(built.RoadTrims);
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
            states.Set(candidate.Entity, last.first, last.second);
        if (auto* meshes = built.MeshesByOwner.Find(candidate.Entity))
        {
            GE_CPU_PROFILE_SCOPE("SplinePaving.Rebuild.Upload");
            OwnerState& owner = m_Owners.GetOrInsert(candidate.Entity);
            owner.Built = true;
            worldDirty |= CommitOwner(world, renderServices, candidate, owner, *meshes);
        }
    }

    if (!matchesCurrent)
        ReportPendingStates(observed, states);

    // An owner that owns no region now gives its chunks up.
    m_Owners.EraseIf([&world, &renderServices, &worldDirty](ECS::EntityHandle, OwnerState& owner)
    {
        if (owner.Built)
            return false;
        worldDirty |= RetireOwner(world, owner, &renderServices.GetMeshGPURegistry());
        return true;
    });

    m_Gate.MarkBuilt(builtFor);
    return worldDirty;
}

bool SplinePavingController::CommitOwner(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                         const PavingCandidate& owner, OwnerState& state, PavingOwnerMeshes& meshes)
{
    const Components::SplinePaving& recipe = owner.Recipe;
    state.Look = {recipe.Material, recipe.BorderMaterial, recipe.CastShadows, recipe.ReceiveShadows};
    const Components::MaterialRef borderMaterial = recipe.BorderMaterial.IsNull() ? recipe.Material : recipe.BorderMaterial;
    Rendering::MeshGPURegistry& registry = renderServices.GetMeshGPURegistry();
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

void SplinePavingController::Rebind(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                    const PavingWorld& paved)
{
    for (const PavingCandidate& candidate : paved.Candidates)
    {
        OwnerState* owner = m_Owners.Find(candidate.Entity);
        const Components::SplinePaving& recipe = candidate.Recipe;
        const OwnerLook look{recipe.Material, recipe.BorderMaterial, recipe.CastShadows, recipe.ReceiveShadows};
        if (!owner || owner->Look == look)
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

Components::MeshRenderer SplinePavingController::RendererFor(Engine::Renderer::RenderServices& renderServices,
                                                             const Components::MaterialRef& material,
                                                             const OwnerLook& look)
{
    if (!m_DefaultMaterialRegistered && !renderServices.Materials().Registry().Find(DefaultPavingMaterialGuid()))
        renderServices.RegisterAndPrewarmMaterial(DefaultPavingMaterialGuid(), DefaultPavingDocument());
    m_DefaultMaterialRegistered = true;

    // Null and unrenderable materials both take the built-in one (SplinePieceMaterial.h).
    Components::MaterialRef bound = material;
    if (!EnsureOverrideMaterialRegistered(renderServices, material, m_OverrideMaterials))
        bound.Set(DefaultPavingMaterialGuid());

    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid = bound;
    renderer.shadowCasting = look.CastShadows ? Components::ShadowCasting::On : Components::ShadowCasting::Off;
    renderer.receiveShadows = look.ReceiveShadows;
    // Vertices replaced under a stable handle have no previous-frame match.
    renderer.motionVectors = false;
    return renderer;
}

Components::MeshRenderer SplinePavingController::BandRendererFor(Engine::Renderer::RenderServices& renderServices,
                                                                 const Components::MaterialRef& material,
                                                                 const OwnerLook& look)
{
    Components::MeshRenderer renderer = RendererFor(renderServices, material, look);
    const GUID bound = renderer.materialAssetGuid.ToGuid();
    std::optional<MaterialDocument> document =
        bound == DefaultPavingMaterialGuid() ? std::optional(DefaultPavingDocument()) : PavingMaterialDocumentOf(material);
    // A material with no document to copy draws the band with uv0 only.
    if (!document)
        return renderer;
    document->properties["enableUV1Crossfade"] = true;
    const GUID crossfade = GUID::Derive(bound, "spline-paving/seam-crossfade");
    renderServices.RegisterAndPrewarmMaterial(crossfade, *document);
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

void SplinePavingController::Shutdown(ECS::World& world, Engine::Renderer::RenderServices* renderServices)
{
    CancelPendingBuild();
    JoinRetiredBuilds();
    m_Hold = {};
    m_HeldRoads.clear();
    m_PendingRoads.clear();
    if (RetireAll(world, renderServices ? &renderServices->GetMeshGPURegistry() : nullptr))
        world.ProcessCommands();
    m_LoggedNotices.Clear();
    m_LastStates.Clear();
    m_RoadTrims.Clear();
    m_Approaches.clear();
    ++m_ApproachesVersion;
    m_Statuses.Clear();
    m_Gate.MarkUnbuilt();
}

} // namespace GameEngine::SplineRecipes
