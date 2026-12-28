#include "SplineRecipes/SplineExtrudeController.h"

#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Extrude/ExtrudeBuild.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Rect.h"
#include "Paving/PavingRoadUV.h"
#include "SplineLayout/CenterlineSampling.h"
#include "SplineRecipes/Paving/PavedRoads.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/SplineFillRebuild.h"
#include "SplineRecipes/SplineChunkCommit.h"
#include "SplineRecipes/RecipeValidation.h"
#include "SplineRecipes/SplineExtrudeSanitize.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineSurfaceConformInternal.h"
#include "SplineLayout/TileLayout.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "SplineGeometry/SplineProfile.h"
#include "SplineGeometry/SplineStripBuilder.h"
#include "TerrainECS/SurfaceHeightQuery.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;
namespace SG = GameEngine::SplineGeometry;

GUID DefaultExtrudeMaterialGuid()
{
    static const GUID kGuid = GUID::Derive(GUID::Null(), "engine/material/spline-extrude-default");
    return kGuid;
}

// The key space a recipe's chunk meshes re-register under, one key per chunk
// slot. Registration is an in-place UPDATE when the key already exists, so a
// stable key is what keeps the handle, the GPUScene row and the spawned
// entity's meshGpuHandleId valid across rebuilds.
GUID ChunkKeySpace(ECS::EntityHandle entity)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-extrude/" + entity.ToString());
}

// The key space of a recipe's verge meshes, one key per chunk slot, as ChunkKeySpace.
GUID VergeKeySpace(ECS::EntityHandle entity)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-extrude-verge/" + entity.ToString());
}

// The reason a build that made no chunk gives. A fill names why it found no water.
std::string_view EmptyBuildReason(const Components::SplineExtrude& recipe, WaterFillOutcome fillOutcome)
{
    if (recipe.WidthMode != Components::SplineExtrudeWidthMode::FitToBanks)
        return kBuiltNothingReason;
    switch (fillOutcome)
    {
    case WaterFillOutcome::NoTerrain:
        return kNoTerrainToFillReason;
    case WaterFillOutcome::SampleWindowTooLarge:
        return kFillWindowTooLargeReason;
    case WaterFillOutcome::OverBudget:
        return kFillOverBudgetReason;
    case WaterFillOutcome::NoRegion:
    case WaterFillOutcome::Built:
        break;
    }
    return kNoWaterToFillReason;
}

// The recipe with its look fields at their defaults: what the geometry is built from.
Components::SplineExtrude WithoutLook(Components::SplineExtrude recipe)
{
    const Components::SplineExtrude defaults{};
    recipe.Material = defaults.Material;
    recipe.VergeMaterial = defaults.VergeMaterial;
    recipe.CastShadows = defaults.CastShadows;
    recipe.ReceiveShadows = defaults.ReceiveShadows;
    return recipe;
}

// The recipe as its verge's chunks draw it: the verge's material, else the strip's.
Components::SplineExtrude VergeLook(Components::SplineExtrude recipe)
{
    if (!recipe.VergeMaterial.IsNull())
        recipe.Material = recipe.VergeMaterial;
    return recipe;
}

// The arc length that paved regions take over on `road`. Empty when none does.
std::span<const PavingRoadTrim> TrimsOf(const PavingRoadTrims& roadTrims, ECS::EntityHandle road)
{
    const std::vector<PavingRoadTrim>* trims = roadTrims.Find(road);
    return trims ? std::span<const PavingRoadTrim>(*trims) : std::span<const PavingRoadTrim>();
}

// A conformed road's strip sits the ground lift above the ground, level with the paving it meets.
bool LiftsOffTheGround(const ECS::World& world, ECS::EntityHandle entity, const Components::SplineExtrude& recipe)
{
    const auto* member = world.GetComponent<Components::SplineNetworkMember>(entity);
    return recipe.ConformMode != Components::SplinePlacementConform::None && member &&
           member->Kind == Components::SplineNetworkMemberKind::Road;
}

// The surface term of the observation of `recipe`: the ground revision, with the digest of the meshes under the run for
// a recipe that lands on them.
uint64 SurfaceTerm(const Components::SplineExtrude& recipe, uint64 sceneDigest, uint64 groundRevision)
{
    if (LandsOnSceneMeshes(recipe))
        groundRevision = WithSceneDigest(sceneDigest, groundRevision);
    return ObservedSurfaceRevision(Components::ReadsSurface(recipe), groundRevision);
}

} // namespace

// The paved regions as the strip of one road follows them.
struct RoadRegions
{
    std::span<const PavingRoadTrim> Trims; // the arc length that the sweep leaves out
    // False while the region is planned or built: the trims that come are not known.
    bool TrimsKnown = true;
    // False until the region lands: the strip lands in the same update.
    bool MayLand = true;
    bool WaitsForPickingData = false;
};

// One build of a recipe between its start and its landing.
struct SplineExtrudeController::BuildUnderWay
{
    // The step that comes next, or that Job runs.
    enum class Step : uint8
    {
        Centerline,
        Ground,
        Meshes,
        Landing,
    };

    std::shared_ptr<ExtrudeBuild> Work;
    JobSystem::TaskHandle Job; // valid while a worker has Work, and after its step threw
    Step Next = Step::Centerline;
    // The inputs that the build was started from, and the ground that it read.
    ObservedState Observed;
    uint64 GroundRevision = 0;
    uint64 SceneDigest = 0;
    // The models near the run that had not loaded when the rays were cast.
    std::vector<PendingConformTarget> LoadingModels;
    // The areas under the run whose heights the build reads (RunGroundAreas).
    std::vector<Mathematics::Rect> GroundAreas;
    // The world version at which the build came due: its rays need a tree of the scene's meshes that is not older.
    uint64 DueVersion = 0;

    // Runs `step` and moves on to the step after it: on a worker of `pool`, behind the frame's own jobs, else on
    // this thread. Returns whether a worker has it.
    bool Run(void (*step)(ExtrudeBuild&), JobSystem::WorkStealingThreadPool* pool)
    {
        if (pool && !pool->IsInlineMode())
        {
            Job = pool->Submit([work = Work, step] { step(*work); }, JobSystem::JobPriority::Background);
            if (Job.IsValid() && !Job.IsCancelled())
                return true;
            Job = {}; // the pool shuts down
        }
        step(*Work);
        MoveOn();
        return false;
    }

    // Whether a worker still has the build. Takes it back from a worker that finished; a step that did not run, because
    // the pool shut down, comes again. A job that failed stays (FailBuild).
    bool IsRunning()
    {
        if (!Job.IsValid() || Job.HasFailed())
            return false;
        if (!Job.IsDone())
            return true;
        if (Job.IsCompleted())
            MoveOn();
        Job = {};
        return false;
    }

    // The build is not wanted any more: a worker that has it stops at the next chunk.
    void Abandon()
    {
        Work->Abandoned.store(true, std::memory_order_relaxed);
        if (Job.IsValid())
            Job.Cancel();
    }

    // Tells `ground` what the build read. Pages that landed while the workers made the meshes do not build them again.
    void RecordGround(ConformGroundWatch& ground, uint64 groundRevision)
    {
        if (Next <= Step::Ground)
            return;
        ground.RecordBuild(Work->Misses);
        if (ground.StandsSince(GroundRevision))
            Observed.SurfaceRevision = SurfaceTerm(Work->Recipe, SceneDigest, groundRevision);
    }

private:
    void MoveOn() { Next = static_cast<Step>(static_cast<uint8>(Next) + 1u); }
};

struct SplineExtrudeController::UpdateContext
{
    ECS::World& World;
    Engine::Renderer::RenderServices* RenderServices;
    Rendering::MeshGPURegistry& MeshRegistry;
    SplineECS::SplineService& Splines;
    const PavedRoads& Roads;
    RecipeBuildStates& States;
    RecipeSignals& Signals;
    float32 DeltaSeconds = 0.0f;
    bool WorldDirty = false; // a chunk was spawned or destroyed

    void SetState(ECS::EntityHandle recipe, BuildState state, std::string_view reason = {})
    {
        States.Set(RecipeKind::Extrude, recipe, state, reason);
    }
};

namespace
{

RoadRegions RegionsOf(const PavedRoads& roads, ECS::EntityHandle road)
{
    RoadRegions regions;
    regions.WaitsForPickingData = std::ranges::binary_search(roads.Held, road);
    const bool pending = std::ranges::binary_search(roads.Pending, road);
    regions.MayLand = !regions.WaitsForPickingData && !pending;
    const bool offered = pending && roads.Offered;
    regions.TrimsKnown = regions.MayLand || (offered && !regions.WaitsForPickingData);
    regions.Trims = TrimsOf(offered ? *roads.Offered : roads.Trims, road);
    return regions;
}

} // namespace

SplineExtrudeController::SplineExtrudeController() = default;
SplineExtrudeController::~SplineExtrudeController() = default;

SplineExtrudeController::Candidate SplineExtrudeController::MakeCandidate(ECS::World& world, ECS::EntityHandle entity,
                                                                          const Components::SplineComponent& spline, const Components::SplineExtrude& recipe,
                                                                          const Components::WorldTransform& transform)
{
    Candidate candidate;
    candidate.Entity = entity;
    // Sanitize once, here: everything downstream, the settle comparison included,
    // sees only finite floats, so a poisoned field cannot make a recipe unequal to itself.
    candidate.Recipe = SanitizeExtrudeRecipe(recipe);
    candidate.RetiredProfile = CarriesRetiredWallProfile(world, entity);
    candidate.SplineDataIndex = spline.SplineDataIndex;
    candidate.SplineDataGeneration = spline.SplineDataGeneration;
    // The frame of the anchor: 0 within 16,384 m of the origin keeps the 32-bit world values.
    candidate.Anchor = transform.GetPosition().FrameAnchor();
    candidate.FrameMatrix = transform.ToMatrix4x4(transform.GetPosition() - candidate.Anchor);
    return candidate;
}

void SplineExtrudeController::Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                     Rendering::MeshGPURegistry& meshRegistry, float32 deltaSeconds,
                                     RecipeBuildStates& states, RecipeSignals& signals, const PavedRoads& roads)
{
    m_OfferedStripsReady = false;
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    // A world reset removes every generated chunk and sends no Removed event: no snapshot or scene file
    // holds a GeneratedEntity. A same-run restore keeps every issued version, so each cached handle names
    // an entity that does not exist. Drop the state here, before the query, and build again.
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (resetGeneration != m_LastWorldResetGeneration)
    {
        m_LastWorldResetGeneration = resetGeneration;
        DropStateAfterWorldReset(&meshRegistry);
    }

    m_PendingTargetsCollected = false;

    if (m_Materials.Update(renderServices))
        WakeAll();
    UpdateContext context{world, renderServices, meshRegistry, *splineService, roads, states, signals, deltaSeconds};
    const auto retire = [&context](ECS::EntityHandle recipe, ExtrudeState& state)
    {
        context.WorldDirty |= RetireChunks(context.World, &context.MeshRegistry, state);
        context.States.Erase(RecipeKind::Extrude, recipe);
    };
    const bool membersWritten = MembersWritten(world);
    const bool trimsMoved = std::exchange(m_RoadTrimsVersion, roads.TrimsVersion) != roads.TrimsVersion;
    const bool offerMoved = std::exchange(m_OfferVersion, roads.OfferVersion) != roads.OfferVersion;
    const std::span<const ECS::EntityHandle> due = m_Wakes.CollectDue(
        world, *splineService, m_States, signals, retire,
        [&world](const ExtrudeState& state)
        { return state.Chunks.ChunksAlive(world) && state.VergeChunks.ChunksAlive(world); },
        membersWritten || trimsMoved || offerMoved,
        [&world, &roads](ECS::EntityHandle recipe, const ExtrudeState& state)
        {
            const Components::SplineExtrude& seen = state.Gate.LastSeen().Recipe;
            return !std::ranges::equal(RegionsOf(roads, recipe).Trims, state.AppliedTrims) ||
                   LiftsOffTheGround(world, recipe, seen) != state.Gate.LastSeen().LiftsOffTheGround;
        });
    m_OfferedStripsReady = true;
    for (const ECS::EntityHandle entity : due)
    {
        Candidate candidate = MakeCandidate(world, entity, *world.GetComponent<Components::SplineComponent>(entity),
                                            *world.GetComponent<Components::SplineExtrude>(entity),
                                            *world.GetComponent<Components::WorldTransform>(entity));
        // A missing material turns into the built-in one here, so the look changes and the chunks rebind.
        candidate.Recipe.Material =
            m_Materials.Bindable(renderServices, candidate.Recipe.Material, DefaultExtrudeMaterialGuid());
        candidate.Recipe.VergeMaterial =
            m_Materials.Bindable(renderServices, candidate.Recipe.VergeMaterial, DefaultExtrudeMaterialGuid());
        ExtrudeState& state = *m_States.Find(entity);
        if (!UpdateRecipe(context, candidate, state))
            m_Wakes.KeepAwake(entity);
        // A build that has all its steps has the offered trims (AdvanceBuild).
        if (state.Build && state.Build->Next != BuildUnderWay::Step::Landing &&
            std::ranges::binary_search(roads.Pending, entity))
            m_OfferedStripsReady = false;
    }

    if (context.WorldDirty)
        world.ProcessCommands();
}

bool SplineExtrudeController::MembersWritten(ECS::World& world)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const bool written = world.Query<ECS::Read<Components::SplineExtrude>, ECS::Read<Components::SplineNetworkMember>>()
                             .ColumnChangedSince<Components::SplineNetworkMember>(m_MemberGate);
    m_MemberGate.LastRunVersion = entryVersion;
    return written;
}

bool SplineExtrudeController::UpdateRecipe(UpdateContext& context, const Candidate& candidate, ExtrudeState& state)
{
    ECS::World& world = context.World;
    RecipeSignals& signals = context.Signals;
    if (candidate.RetiredProfile)
    {
        context.WorldDirty |= RetireChunks(world, &context.MeshRegistry, state);
        state.Gate.MarkUnbuilt();
        const auto* entityName = world.GetComponent<Components::Name>(candidate.Entity);
        ReportRecipeValidation({RetiredWallProfileValidation()},
                               entityName ? entityName->View() : std::string_view(),
                               candidate.Entity, state.LoggedValidation);
        m_Wakes.Audit(candidate.Entity, /*changed*/ false, "Spline Extrude", signals);
        m_Wakes.SetReads(state, /*ground*/ false, /*sceneMeshes*/ false);
        context.SetState(candidate.Entity, BuildState::Failed, RetiredWallProfileValidation());
        return true;
    }

    ObservedState current;
    current.Spline = ObserveSpline(context.Splines, candidate.SplineDataIndex,
                                   candidate.SplineDataGeneration, candidate.Anchor,
                                   candidate.FrameMatrix);
    current.Recipe = WithoutLook(candidate.Recipe);
    current.LiftsOffTheGround = LiftsOffTheGround(world, candidate.Entity, candidate.Recipe);

    if (!current.Spline.Valid)
    {
        m_Wakes.Audit(candidate.Entity, !(current == state.Gate.LastSeen()), "Spline Extrude", signals);
        m_Wakes.SetReads(state, /*ground*/ false, /*sceneMeshes*/ false);
        context.WorldDirty |= RetireChunks(world, &context.MeshRegistry, state);
        state.Gate.MarkUnbuilt(current);
        context.SetState(candidate.Entity, BuildState::Failed, kSplineTooShortReason);
        return true;
    }

    // Fitting rings to the banks reads the ground whatever ConformMode says,
    // so this recipe's ground-reader predicate is ReadsSurface, not "conforms".
    const bool readsSurface = Components::ReadsSurface(candidate.Recipe);
    // Only the terrains near this run can hold its first build or move its ground. A Scene
    // conform also reads the meshes under the run, so they join its surface term.
    const Mathematics::AABB runBounds =
        readsSurface ? RunFrameBounds(context.Splines, candidate.SplineDataIndex,
                                      candidate.SplineDataGeneration, candidate.FrameMatrix)
                     : Mathematics::AABB::Empty();
    const Mathematics::AABB groundReach =
        WorldReachOf(candidate.Anchor, GroundReach(runBounds, ExtrudeGroundReach(candidate.Recipe)));
    const uint64 groundRevision =
        readsSurface ? signals.Ground().Revision(world, state.Ground, groundReach, ConformGroundTerms::HeightsAndBakes)
                     : 0u;
    const ConformSurfaceReadiness surfaceReadiness =
        readsSurface ? ConformSurfaceState(world, WorldReachOf(candidate.Anchor, runBounds))
                     : ConformSurfaceReadiness::NoSurface;
    const bool sceneConform = LandsOnSceneMeshes(candidate.Recipe);
    // With no tree in this update the digest stands, and the recipe comes back for it.
    const bool meshesRead =
        !sceneConform || signals.ReadMeshesUnder(candidate.Anchor, runBounds, state.SceneDigest);
    current.SurfaceRevision = SurfaceTerm(candidate.Recipe, state.SceneDigest.Value, groundRevision);
    bool releaseWaitingChunks = false;
    if (!state.Models.Bounds.empty())
    {
        state.Models.HeldSeconds += context.DeltaSeconds;
        releaseWaitingChunks = ChunkModelHoldReleases(state.Models, PendingTargets(world));
    }
    const RoadRegions regions = RegionsOf(context.Roads, candidate.Entity);
    // A region that changed the trims takes its strip along: the strip follows now, not after a settle.
    const bool trimsMoved = state.Gate.AppliedOnce() && !std::ranges::equal(regions.Trims, state.AppliedTrims);
    const bool chunksAlive = state.Chunks.ChunksAlive(world) && state.VergeChunks.ChunksAlive(world);
    m_Wakes.SetReads(state, readsSurface, sceneConform);
    // While a build runs, the gate does not follow the inputs.
    m_Wakes.Audit(candidate.Entity,
                  !state.Build && (!chunksAlive || trimsMoved || !(current == state.Gate.LastSeen()) ||
                                   !(LookOf(candidate.Recipe) == state.AppliedLook)),
                  "Spline Extrude", signals);
    if (state.Gate.AppliedOnce() && !(LookOf(candidate.Recipe) == state.AppliedLook))
        Rebind(context, candidate.Recipe, state);

    if (!state.Build)
    {
        if (!releaseWaitingChunks && !trimsMoved &&
            !state.Gate.ShouldRebuild(current, chunksAlive, surfaceReadiness, readsSurface, context.DeltaSeconds,
                                      candidate.Entity))
        {
            const BuildState waiting = StateWhileGateWaits(state.Gate, current);
            // The heights load on workers, also while the gate waits.
            if (waiting != BuildState::Built && readsSurface)
                (void)RunHeightsLanded(world, context.Splines, candidate.SplineDataIndex,
                                       candidate.SplineDataGeneration, candidate.Anchor, candidate.FrameMatrix,
                                       ExtrudeGroundReach(candidate.Recipe));
            if (waiting == BuildState::Built)
                SetBuiltState(context, candidate.Entity, state);
            else
                context.SetState(candidate.Entity, waiting,
                                 waiting == BuildState::Held ? kHeldForTerrainReason : std::string_view());
            state.Hold = {};
            return waiting == BuildState::Built && state.Models.Bounds.empty() && meshesRead;
        }
        if (regions.WaitsForPickingData)
        {
            context.SetState(candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
            return false;
        }
        StartBuild(context, candidate, current, state);
    }
    AdvanceBuild(context, candidate, regions, current, groundRevision, state);
    // One more observation tells whether the build itself changed an input.
    return false;
}

std::span<const PendingConformTarget> SplineExtrudeController::PendingTargets(ECS::World& world)
{
    if (!m_PendingTargetsCollected)
    {
        m_PendingTargets = CollectPendingConformTargets(world);
        m_PendingTargetsCollected = true;
    }
    return m_PendingTargets;
}

void SplineExtrudeController::DropStateAfterWorldReset(Rendering::MeshGPURegistry* meshRegistry)
{
    for (auto& [entity, state] : m_States)
    {
        state.Chunks.DropAfterWorldReset(meshRegistry);
        state.VergeChunks.DropAfterWorldReset(meshRegistry);
        if (state.Build)
            state.Build->Abandon();
    }
    m_States.Clear();
    m_Wakes.Reset();
    m_MemberGate = {};
}

void SplineExtrudeController::Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry)
{
    bool worldDirty = false;
    for (auto& [entity, state] : m_States)
        worldDirty |= RetireChunks(world, meshRegistry, state);
    m_States.Clear();
    m_Wakes.Reset();
    m_MemberGate = {};
    m_DefaultMaterialRegistered = false;
    m_Materials.Clear();
    if (worldDirty)
        world.ProcessCommands();
}

void SplineExtrudeController::StartBuild(UpdateContext& context, const Candidate& candidate,
                                         const ObservedState& observed, ExtrudeState& state)
{
    state.Build = std::make_unique<BuildUnderWay>();
    BuildUnderWay& build = *state.Build;
    build.Observed = observed;
    build.DueVersion = context.World.GetGlobalSystemVersion();
    build.Work = std::make_shared<ExtrudeBuild>();
    ExtrudeBuild& work = *build.Work;
    work.Entity = candidate.Entity;
    work.Recipe = candidate.Recipe;
    work.Anchor = candidate.Anchor;
    work.FrameMatrix = candidate.FrameMatrix;
    work.LiftsOffTheGround = observed.LiftsOffTheGround;

    // Self-heal a stale arc-length LUT (a points writer that forgot RebuildCache).
    const SplineECS::SplineHandle handle(candidate.SplineDataIndex, candidate.SplineDataGeneration);
    if (const auto* stale = context.Splines.GetSplineData(handle); stale && stale->Dirty)
        context.Splines.RebuildCache(handle);
    if (const auto* data = context.Splines.GetSplineData(handle))
        work.Spline = *data;
    if (Components::ReadsSurface(work.Recipe))
        build.GroundAreas = RunGroundAreas(work.Spline, work.FrameMatrix, ExtrudeGroundReach(work.Recipe));

    const float32 worldArcLength = SplineLayout::WorldCenterlineLength(work.Spline.TotalArcLength, work.FrameMatrix);
    const bool overCenterlineBudget = worldArcLength > SplineLayout::kMaxCenterlineLengthMetres;
    if (overCenterlineBudget && !state.CenterlineBudgetLogged)
    {
        Logger::Log::Warning(
            "SplineExtrude: entity {} has a {:.0f} m centerline, past the {:.0f} m drape "
            "budget — the {:.2f} m sampling step coarsens beyond it, so the generated "
            "surface follows the ground only approximately there",
            candidate.Entity.ToString(), worldArcLength, SplineLayout::kMaxCenterlineLengthMetres,
            SplineLayout::kCenterlineStepMetres);
    }
    state.CenterlineBudgetLogged = overCenterlineBudget;
}

void SplineExtrudeController::AdvanceBuild(UpdateContext& context, const Candidate& candidate,
                                           const RoadRegions& regions, const ObservedState& observed,
                                           uint64 groundRevision, ExtrudeState& state)
{
    using Step = BuildUnderWay::Step;
    BuildUnderWay& build = *state.Build;
    JobSystem::WorkStealingThreadPool* workers = context.World.GetJobSystem();
    const bool running = build.IsRunning();
    if (build.Job.HasFailed())
    {
        FailBuild(context, candidate, regions, observed, groundRevision, state);
        return;
    }
    // The heights and the tree of the scene's meshes load while a worker samples the centerline.
    const bool isGroundReady = build.Next > Step::Ground || IsGroundReady(context, candidate.Entity, state);
    if (running)
        return;

    if (build.Next == Step::Centerline && build.Run(&SampleExtrudeCenterline, workers))
        return;
    ExtrudeBuild& work = *build.Work;
    if (build.Next == Step::Ground)
    {
        if (!isGroundReady)
            return;
        ReadExtrudeGround(context.World, work);
        if (HoldForPendingBvh(work.Misses, candidate.Entity, state.Hold))
        {
            context.SetState(candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
            return;
        }
        state.Ground.BeginBuild();
        build.Observed.SurfaceRevision = observed.SurfaceRevision;
        build.GroundRevision = groundRevision;
        build.SceneDigest = state.SceneDigest.Value;
        if (LandsOnSceneMeshes(work.Recipe))
        {
            const std::span<const PendingConformTarget> loading = PendingTargets(context.World);
            build.LoadingModels.assign(loading.begin(), loading.end());
        }
        build.Next = Step::Meshes;
    }

    if (regions.WaitsForPickingData)
        context.SetState(candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
    else
        context.SetState(candidate.Entity, BuildState::Pending);
    if (!regions.TrimsKnown)
        return;
    // The regions can offer other trims than those that the meshes were swept with.
    if (build.Next == Step::Landing && !std::ranges::equal(work.Trims, regions.Trims))
        build.Next = Step::Meshes;
    if (build.Next == Step::Meshes)
    {
        work.Trims.assign(regions.Trims.begin(), regions.Trims.end());
        if (work.Recipe.WidthMode == Components::SplineExtrudeWidthMode::FitToBanks)
        {
            FillExtrudeBanks(context.World, ResolveTerrainModifierSystem(), work);
            build.Next = Step::Landing;
        }
        else if (build.Run(&SweepExtrudeMeshes, workers))
            return;
    }
    if (regions.MayLand)
        LandBuild(context, candidate, observed, groundRevision, state);
}

bool SplineExtrudeController::IsGroundReady(UpdateContext& context, ECS::EntityHandle entity, ExtrudeState& state)
{
    BuildUnderWay& build = *state.Build;
    const bool heightsLanded = build.GroundAreas.empty() ||
                               TerrainECS::RequestFinestSurfaceHeights(context.World, build.Work->Anchor, build.GroundAreas) !=
                                   TerrainECS::FinestHeightsState::Loading;
    bool waitsForMeshes = false;
    if (LandsOnSceneMeshes(build.Work->Recipe))
    {
        state.Hold.MeshesSince = build.DueVersion;
        waitsForMeshes = context.Signals.HoldForMeshes(state.Hold);
    }
    if (!heightsLanded)
        context.SetState(entity, BuildState::Held, kHeldForGroundHeightsReason);
    else if (waitsForMeshes)
        ReportMeshWait(context.States, RecipeKind::Extrude, entity, state.Hold);
    else
        context.SetState(entity, BuildState::Pending);
    return heightsLanded && !waitsForMeshes;
}

void SplineExtrudeController::FailBuild(UpdateContext& context, const Candidate& candidate, const RoadRegions& regions,
                                        const ObservedState& observed, uint64 groundRevision, ExtrudeState& state)
{
    const std::unique_ptr<BuildUnderWay> build = std::move(state.Build);
    Logger::Log::Error("SplineExtrude: the build of entity {} stopped with an error: {}. The pieces that it has stay. Change "
                       "its spline or a field to build it again.",
                       candidate.Entity.ToString(), build->Job.GetErrorMessage());
    build->RecordGround(state.Ground, groundRevision);
    state.Models = {}; // a chunk that waited for a model waits no longer
    // The region that offers these trims does not wait for this strip.
    state.AppliedTrims.assign(regions.Trims.begin(), regions.Trims.end());
    state.LastBuildFailed = true;
    EndBuild(context, candidate.Entity, observed, build->Observed, state);
}

void SplineExtrudeController::LandBuild(UpdateContext& context, const Candidate& candidate,
                                        const ObservedState& observed, uint64 groundRevision, ExtrudeState& state)
{
    const std::unique_ptr<BuildUnderWay> build = std::move(state.Build);
    ExtrudeBuild& work = *build->Work;
    ReportConformMisses(work.Misses, candidate.Entity, state.LoggedConformMisses);
    if (work.Fill)
        ReportWaterFillDiagnostics(*work.Fill, candidate.Entity, state.LastFillDiagnostics, state.LastFillOutcome);
    build->RecordGround(state.Ground, groundRevision);

    // A chunk that waits for a model near it lands empty.
    if (LandsOnSceneMeshes(work.Recipe) && !work.Swept.empty())
    {
        const std::vector<bool> waits = HoldChunksForPendingModels(
            work.Swept, work.ChunkRanges, build->LoadingModels, work.Anchor, candidate.Entity, state.Models);
        for (size_t chunk = 0; chunk < waits.size(); ++chunk)
        {
            if (!waits[chunk])
                continue;
            work.Strips[chunk] = {};
            if (chunk < work.Verges.size())
                work.Verges[chunk] = {};
        }
    }
    else
        state.Models = {};

    const Components::SplineExtrude& recipe = candidate.Recipe;
    context.WorldDirty |= state.Chunks.CommitSlots(context.World, context.MeshRegistry, candidate.Entity,
                                                   ChunkKeySpace(candidate.Entity), work.Strips,
                                                   ChunkRenderer(context.RenderServices, recipe), recipe.CastShadows);
    context.WorldDirty |= state.VergeChunks.CommitSlots(
        context.World, context.MeshRegistry, candidate.Entity, VergeKeySpace(candidate.Entity), work.Verges,
        ChunkRenderer(context.RenderServices, VergeLook(recipe)), recipe.CastShadows);
    state.AppliedLook = LookOf(recipe);
    state.AppliedTrims = std::move(work.Trims);
    state.LastBuildFailed = false;
    state.EmptyReason =
        state.Chunks.HasChunks() ? std::string_view() : EmptyBuildReason(work.Recipe, state.LastFillOutcome);
    EndBuild(context, candidate.Entity, observed, build->Observed, state);
}

void SplineExtrudeController::EndBuild(UpdateContext& context, ECS::EntityHandle entity, const ObservedState& observed,
                                       const ObservedState& builtFrom, ExtrudeState& state)
{
    state.Gate.MarkBuilt(builtFrom);
    if (observed == builtFrom)
        SetBuiltState(context, entity, state);
    else
        context.SetState(entity, BuildState::Pending);
}

void SplineExtrudeController::SetBuiltState(UpdateContext& context, ECS::EntityHandle entity, const ExtrudeState& state)
{
    if (state.LastBuildFailed)
        context.SetState(entity, BuildState::Failed, kBuildStepFailedReason);
    else if (!state.Models.Bounds.empty())
        context.SetState(entity, BuildState::Held, state.Models.HeldReason);
    else if (!state.Models.FailedReason.empty())
        context.SetState(entity, BuildState::Failed, state.Models.FailedReason);
    else
        context.SetState(entity, BuildState::Built, state.EmptyReason);
}

void SplineExtrudeController::Rebind(UpdateContext& context, const Components::SplineExtrude& recipe,
                                     ExtrudeState& state)
{
    state.Chunks.Rebind(context.World, ChunkRenderer(context.RenderServices, recipe), recipe.CastShadows);
    state.VergeChunks.Rebind(context.World, ChunkRenderer(context.RenderServices, VergeLook(recipe)),
                             recipe.CastShadows);
    state.AppliedLook = LookOf(recipe);
}

bool SplineExtrudeController::RetireChunks(ECS::World& world, Rendering::MeshGPURegistry* registry,
                                           ExtrudeState& state)
{
    if (state.Build)
        state.Build->Abandon();
    state.Build.reset();
    const bool strip = state.Chunks.Retire(world, registry);
    const bool verge = state.VergeChunks.Retire(world, registry);
    return strip || verge;
}

SplineExtrudeController::ExtrudeLook SplineExtrudeController::LookOf(const Components::SplineExtrude& recipe)
{
    return {recipe.Material, recipe.VergeMaterial, recipe.CastShadows, recipe.ReceiveShadows};
}

float32 SplineExtrudeController::StripTopHalfWidth(const Components::SplineExtrude& authored, float32 stationHalfWidth)
{
    const Components::SplineExtrude recipe = SanitizeExtrudeRecipe(authored);
    if (recipe.WidthMode == Components::SplineExtrudeWidthMode::FitToBanks)
        return stationHalfWidth;
    const SG::SplineProfile profile = BuildExtrudeProfile(recipe);
    // The walkable surface of every preset is at y = 0 and above; the edge drop and the shoulders are below it.
    float32 top = 0.0f;
    for (const SG::SplineProfilePoint& point : profile.Points)
    {
        if (point.Position.y >= 0.0f)
            top = std::max(top, std::abs(point.Position.x));
    }
    if (!profile.IsValid() || !(top > 0.0f))
        return stationHalfWidth;
    const float32 placed =
        recipe.WidthScale == Components::SplineExtrudeWidthScale::None ? profile.NominalHalfWidth : stationHalfWidth;
    return top / profile.NominalHalfWidth * placed;
}

std::optional<PavingCapUV> StripCapUV(const Components::SplineExtrude& authored,
                                      const Mathematics::Matrix4x4& placerFrame, float32 topHalfLeft,
                                      float32 topHalfRight, float32 roadLoopMeters)
{
    const Components::SplineExtrude recipe = SanitizeExtrudeRecipe(authored);
    if (recipe.WidthMode == Components::SplineExtrudeWidthMode::FitToBanks)
        return std::nullopt;
    const SG::SplineProfile profile = BuildExtrudeProfile(recipe);
    if (!profile.IsValid() || profile.Closed)
        return std::nullopt;
    const float32 axisScale = SplineLayout::LargestAxisScale(placerFrame);
    if (!(axisScale > 0.0f))
        return std::nullopt;

    // The top's ends in the profile: the outermost points at y = 0 and above on each side.
    float32 topLeftX = 0.0f;
    float32 topRightX = 0.0f;
    for (const SG::SplineProfilePoint& point : profile.Points)
    {
        if (point.Position.y < 0.0f)
            continue;
        topLeftX = std::max(topLeftX, -point.Position.x);
        topRightX = std::max(topRightX, point.Position.x);
    }
    if (!(topLeftX > 0.0f) || !(topRightX > 0.0f))
        return std::nullopt;

    // V is the scaled profile's perimeter from its first point; the top starts at the first point
    // at y = 0 or above. The cap is flat, so every height above zero scales to zero.
    const SG::SplineProfileScale mode = MapWidthScale(recipe.WidthScale);
    SG::SplineStripScale scale;
    if (mode != SG::SplineProfileScale::None)
    {
        scale.Left = topHalfLeft / axisScale / topLeftX;
        scale.Right = topHalfRight / axisScale / topRightX;
        scale.ScaleVertical = mode == SG::SplineProfileScale::Uniform;
    }
    scale.Rise = 0.0f;
    std::vector<Mathematics::Vector2> scaledPoints(profile.Points.size());
    std::vector<float32> pointV(profile.Points.size());
    SG::StripProfileV(profile, scale, scaledPoints, pointV);
    const auto top = std::find_if(profile.Points.begin(), profile.Points.end(),
                                  [](const SG::SplineProfilePoint& point) { return point.Position.y >= 0.0f; });
    const float32 leftV = pointV[static_cast<size_t>(top - profile.Points.begin())];

    PavingCapUV uv;
    uv.TilesPerMeterU = recipe.TilesPerMetreU;
    // A closed road rounds its length to whole tiles, as the sweep does.
    if (roadLoopMeters > 0.0f && recipe.TilesPerMetreU > 0.0f)
        uv.TilesPerMeterU = std::max(1.0f, std::round(roadLoopMeters * recipe.TilesPerMetreU)) / roadLoopMeters;
    uv.TilesPerMeterV = recipe.TilesPerMetreV;
    uv.LeftV = leftV * recipe.TilesPerMetreV * axisScale;
    return uv;
}

Components::MeshRenderer SplineExtrudeController::ChunkRenderer(Engine::Renderer::RenderServices* renderServices,
                                                                const Components::SplineExtrude& recipe)
{
    if (renderServices)
    {
        // Mint a default material once, so dropping the recipe on a spline renders
        // something on the first try rather than nothing.
        if (!m_DefaultMaterialRegistered &&
            !renderServices->Materials().Registry().Find(DefaultExtrudeMaterialGuid()))
        {
            MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Spline Extrude");
            renderServices->RegisterAndPrewarmMaterial(DefaultExtrudeMaterialGuid(), doc);
        }
        m_DefaultMaterialRegistered = true;
    }
    Components::MaterialRef material = recipe.Material;
    if (material.IsNull())
        material.Set(DefaultExtrudeMaterialGuid());

    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid = material;
    renderer.shadowCasting = recipe.CastShadows ? Components::ShadowCasting::On : Components::ShadowCasting::Off;
    renderer.receiveShadows = recipe.ReceiveShadows;
    // A chunk whose vertices are wholesale replaced under a stable handle has
    // no previous-frame correspondence, so motion vectors would ghost for one
    // frame after every rebuild.
    renderer.motionVectors = false;

    return renderer;
}

} // namespace GameEngine::SplineRecipes
