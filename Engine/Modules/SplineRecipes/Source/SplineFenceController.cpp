#include "SplineRecipes/SplineFenceController.h"

#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplinePoolSelection.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Scene/SceneTlas.h"
#include "SplineLayout/CenterlineSampling.h"
#include "SplineRecipes/FenceEmission.h"
#include "SplineLayout/FenceLayout.h"
#include "SplineRecipes/FencePieceReuse.h"
#include "SplineRecipes/FenceRecipeLayout.h"
#include "SplineLayout/PieceEntity.h"
#include "SplineRecipes/RecipeValidation.h"
#include "SplineRecipes/SplinePieceMaterial.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineLayout/TileLayout.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"
#include "SplineLayout/SpanMiter.h"
#include "SplineSurfaceConformInternal.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;

// Posts, spans, crests and caps together. A fence is one piece per station, one
// per span and, with a crest row, about one per crest cell, so the budget holds
// roughly three times a tile strip's pieces at the same pitch.
// One budget for every role, and the layout emits the crest row last, so a long
// wall cuts its decoration before its structure.
constexpr uint32 kMaxFencePieces = 4096;

// What one pool offers the variant cutter, slot for slot.
std::vector<FenceMiterSource> MiterSources(const Rendering::MeshGPURegistry& registry,
                                           const Components::ModelRef* pool,
                                           const std::vector<FencePoolPiece>& pieces,
                                           const std::vector<SplineLayout::FencePieceBounds>& bounds)
{
    std::vector<FenceMiterSource> sources(pieces.size());
    const Rendering::MeshGPURegistry::TableScope scope(registry);
    for (size_t i = 0; i < pieces.size(); ++i)
    {
        sources[i].Model = pool[i].ToGuid();
        sources[i].SourceMesh = pieces[i].SourceMesh;
        const Rendering::MeshGPUEntry* entry = registry.Find(
            Rendering::MeshGPUHandle(pieces[i].Renderer.meshGpuHandleId));
        sources[i].Content = entry ? entry->contentHash : 0ull;
        sources[i].Name = pieces[i].SourceMesh ? pieces[i].SourceMesh->Name : "";
        sources[i].Bounds = bounds[i];
    }
    return sources;
}

// Whether any override makes a span a gate. The gate pool is resolved only
// then: a gate model that fails to load idles the whole fence, which a pool no
// span draws from must not do.
bool AnyGateOverride(const Components::SplineFence& recipe)
{
    return std::any_of(std::begin(recipe.Overrides), std::end(recipe.Overrides),
                       [](const Components::SplineSpanOverride& entry)
                       { return entry.Kind == Components::SplineSpanOverrideKind::Gate; });
}

void AppendPoolModels(std::vector<GUID>& models, const Components::SplineFence& recipe,
                      Components::SplineFencePartKind kind)
{
    const FencePool pool = FencePoolOf(recipe, kind);
    for (uint32 i = 0; i < pool.Count; ++i)
        models.push_back(pool.Meshes[i].ToGuid());
}

// FencePoolContentDigest of the pools a recipe cuts variants from. The gate
// pool counts only while some span is a gate, as it is resolved only then.
uint64 PoolContentOf(const Rendering::MeshGPURegistry& registry,
                     const Components::SplineFence& recipe)
{
    std::vector<GUID> models;
    AppendPoolModels(models, recipe, Components::SplineFencePartKind::Span);
    AppendPoolModels(models, recipe, Components::SplineFencePartKind::Crest);
    if (AnyGateOverride(recipe))
        AppendPoolModels(models, recipe, Components::SplineFencePartKind::Gate);
    return FencePoolContentDigest(registry, models);
}

// Which variant each piece draws, with the ones that could not be cut (no
// mesh to cut) handed back to their pool piece.
std::vector<uint32> DrawnVariants(const std::vector<uint32>& planned,
                                  const FenceMiterVariants& variants)
{
    std::vector<uint32> drawn(planned);
    for (uint32& variant : drawn)
    {
        if (variant != SplineLayout::kNoMiterVariant && !variants.Meshes[variant].Handle.IsValid())
            variant = SplineLayout::kNoMiterVariant;
    }
    return drawn;
}

// The pool piece a cut variant was made from: the one its role and slot name.
const FencePoolPiece& PoolPieceOfVariant(const SplineLayout::MiterVariantKey& key,
                                         const std::vector<FencePoolPiece>& spans,
                                         const std::vector<FencePoolPiece>& crests,
                                         const std::vector<FencePoolPiece>& gates)
{
    switch (key.Role)
    {
    case SplineLayout::MiterPieceRole::Crest:
        return crests[key.PoolSlot];
    case SplineLayout::MiterPieceRole::Gate:
        return gates[key.PoolSlot];
    case SplineLayout::MiterPieceRole::Span:
    default:
        return spans[key.PoolSlot];
    }
}

// Resolves one pool's active entries to render resources and bounds. All active
// entries must load: a partial pool would have to substitute picks — and
// reshuffle the fence the moment the missing mesh appeared — so the recipe
// idles until it is whole.
bool ResolvePool(Engine::Renderer::RenderServices* renderServices,
                 Rendering::MeshGPURegistry& meshRegistry,
                 SplinePieceModelCache& cache,
                 const Components::ModelRef* pool, uint32 activeCount, const char* roleName,
                 ECS::EntityHandle entity, const Components::MaterialRef& overrideMaterial,
                 bool& missesModel, std::vector<FencePoolPiece>& outPieces)
{
    constexpr uint32 kSubmeshIndex = 0u; // v1: first submesh; kit pieces are single-mesh
    outPieces.assign(activeCount, FencePoolPiece{});
    for (uint32 p = 0; p < activeCount; ++p)
    {
        const GUID modelGuid = pool[p].ToGuid();
        const Engine::Renderer::ModelRenderResources* resources =
            cache.Resolve(renderServices, meshRegistry, modelGuid);
        if (!resources || !resources->modelAsset)
        {
            if (!missesModel)
            {
                Logger::Log::Warning(
                    "SplineFence: {}-pool model {} failed to load. The fence on entity {} has no pieces until the "
                    "file of the model is back or the mesh reference is fixed",
                    roleName, modelGuid.ToString(), entity.ToString());
                missesModel = true;
            }
            return false;
        }

        FencePoolPiece& piece = outPieces[p];
        const auto& meshes = resources->modelAsset->GetMeshes();
        piece.SourceMesh = kSubmeshIndex < meshes.size() ? &meshes[kSubmeshIndex] : nullptr;
        const auto* gpuEntry =
            (kSubmeshIndex < resources->meshHandles.size())
                ? meshRegistry.Find(resources->meshHandles[kSubmeshIndex])
                : nullptr;
        if (gpuEntry)
            piece.Bounds.Box = gpuEntry->bounds;
        else
            piece.Bounds = Engine::Renderer::ComputeModelBounds(*resources->modelAsset);
        BindPieceMaterial(piece.Renderer, *resources, kSubmeshIndex, overrideMaterial);
        piece.Renderer.shadowCasting = Components::ShadowCasting::On;
        piece.Renderer.receiveShadows = true;
        piece.Renderer.motionVectors = false; // pieces only move on re-place
    }
    return true;
}

// The bounds one resolved pool presents to the layout, in slot order. Every
// role whose members may differ in length is measured per slot: the span fill,
// the crest pitch floor and the cap fit each answer to the piece they picked,
// not to the family.
std::vector<SplineLayout::FencePieceBounds> PoolBounds(const std::vector<FencePoolPiece>& pieces)
{
    std::vector<SplineLayout::FencePieceBounds> bounds(pieces.size());
    for (size_t i = 0; i < pieces.size(); ++i)
    {
        bounds[i].Center = pieces[i].Bounds.Box.center;
        bounds[i].HalfExtents = pieces[i].Bounds.Box.halfExtents;
    }
    return bounds;
}

// Adds the bounds of each mesh of one pool that `out` does not list yet.
void AppendMeshBounds(std::vector<FenceMeshBounds>& out, const FencePool& pool,
                      std::span<const SplineLayout::FencePieceBounds> bounds)
{
    for (size_t slot = 0; slot < bounds.size(); ++slot)
    {
        const Components::ModelRef& mesh = pool.Meshes[slot];
        const bool listed = std::any_of(out.begin(), out.end(),
                                        [&mesh](const FenceMeshBounds& entry) { return entry.Mesh == mesh; });
        if (!listed)
            out.push_back({mesh, bounds[slot]});
    }
}

} // namespace

std::span<const FenceMeshBounds> SplineFenceController::PartBounds(ECS::EntityHandle entity) const
{
    const FenceState* state = m_States.Find(entity);
    return state ? std::span<const FenceMeshBounds>(state->PartBounds) : std::span<const FenceMeshBounds>();
}

std::span<const uint32> SplineFenceController::RunSpanCounts(ECS::EntityHandle entity) const
{
    const FenceState* state = m_States.Find(entity);
    return state ? std::span<const uint32>(state->RunSpanCounts) : std::span<const uint32>();
}

SplineFenceController::Candidate SplineFenceController::MakeCandidate(ECS::EntityHandle entity,
                                                                      const Components::SplineComponent& spline, const Components::SplineFence& fence,
                                                                      const Components::WorldTransform& transform)
{
    Candidate candidate;
    candidate.Entity = entity;
    // Sanitize once, here: everything downstream, the settle comparison included,
    // sees only finite floats, so a poisoned field cannot make a recipe unequal to itself.
    candidate.Recipe = SplineLayout::SanitizeFenceRecipe(fence);
    candidate.SplineDataIndex = spline.SplineDataIndex;
    candidate.SplineDataGeneration = spline.SplineDataGeneration;
    // The frame of the anchor: 0 within 16,384 m of the origin keeps the 32-bit world values.
    candidate.Anchor = transform.GetPosition().FrameAnchor();
    candidate.FrameMatrix = transform.ToMatrix4x4(transform.GetPosition() - candidate.Anchor);
    return candidate;
}

void SplineFenceController::Update(ECS::World& world,
                                   Engine::Renderer::RenderServices* renderServices,
                                   Rendering::MeshGPURegistry& meshRegistry,
                                   float32 deltaSeconds,
                                   RecipeBuildStates& states,
                                   RecipeSignals& signals)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    // A world reset removes every generated piece and sends no Removed event: no snapshot or scene file
    // holds a GeneratedEntity, so each cached handle names an entity that does not exist. Drop the
    // state here and build again; release the cut span variants, which this controller registered.
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (resetGeneration != m_LastWorldResetGeneration)
    {
        m_LastWorldResetGeneration = resetGeneration;
        for (auto& [entity, state] : m_States)
            state.MiterVariants.DropAfterWorldReset(&meshRegistry);
        m_States.Clear();
        m_Wakes.Reset();
    }

    if (m_SubscribedRegistry != &meshRegistry)
    {
        m_MeshReloadSubscription = meshRegistry.SubscribeReload(
            [this](const GUID&) { m_MeshReloads.fetch_add(1u, std::memory_order_relaxed); });
        m_SubscribedRegistry = &meshRegistry;
        m_MeshReloads.fetch_add(1u, std::memory_order_relaxed);
    }
    const uint64 meshReloads = m_MeshReloads.load(std::memory_order_relaxed);
    const bool meshesReloaded = meshReloads != m_LastObservedMeshReloads;
    if (meshesReloaded)
    {
        m_ModelCache->Clear();
        m_LastObservedMeshReloads = meshReloads;
    }

    const bool missedModelChanged = RetryMissedModels(*m_ModelCache, m_SeenMissedModelChanges, m_States);
    if (m_Materials.Update(renderServices))
        WakeAll();
    bool worldDirty = false;
    const auto retire = [&world, &meshRegistry, &states, &worldDirty](ECS::EntityHandle recipe, FenceState& state)
    {
        worldDirty |= RetireAll(world, &meshRegistry, state);
        states.Erase(RecipeKind::Fence, recipe);
    };
    const std::span<const ECS::EntityHandle> due = m_Wakes.CollectDue(
        world, *splineService, m_States, signals, retire,
        [&world](const FenceState& state) { return PiecesAlive(world, state); }, meshesReloaded || missedModelChanged,
        [meshesReloaded](ECS::EntityHandle, const FenceState& state) { return meshesReloaded || state.MissesModel; });
    for (const ECS::EntityHandle entity : due)
    {
        Candidate candidate = MakeCandidate(entity, *world.GetComponent<Components::SplineComponent>(entity),
                                            *world.GetComponent<Components::SplineFence>(entity),
                                            *world.GetComponent<Components::WorldTransform>(entity));
        // A missing override reads as none: the pieces follow their models' materials.
        candidate.Recipe.OverrideMaterial = m_Materials.Bindable(renderServices, candidate.Recipe.OverrideMaterial);
        if (!UpdateRecipe(world, renderServices, meshRegistry, *splineService, candidate, meshReloads, deltaSeconds,
                          states, signals, *m_States.Find(entity), worldDirty))
            m_Wakes.KeepAwake(entity);
    }

    if (worldDirty)
        world.ProcessCommands();
}

bool SplineFenceController::UpdateRecipe(ECS::World& world,
                                         Engine::Renderer::RenderServices* renderServices,
                                         Rendering::MeshGPURegistry& meshRegistry,
                                         const SplineECS::SplineService& splineService,
                                         const Candidate& candidate, uint64 meshReloads, float32 deltaSeconds,
                                         RecipeBuildStates& states, RecipeSignals& signals, FenceState& state,
                                         bool& worldDirty)
{
    ObservedState current;
    current.Spline = ObserveSpline(splineService, candidate.SplineDataIndex,
                                   candidate.SplineDataGeneration, candidate.Anchor,
                                   candidate.FrameMatrix);
    current.Recipe = candidate.Recipe;
    // Conforming is this recipe's only ground read — it has no width fit.
    const bool conforms =
        candidate.Recipe.ConformMode != Components::SplinePlacementConform::None;
    if (state.PoolContentReloads != meshReloads)
    {
        state.PoolContent = PoolContentOf(meshRegistry, current.Recipe);
        state.PoolContentReloads = meshReloads;
    }
    current.PoolContent = state.PoolContent;

    // A fence with no post mesh is first-class (the measured kits build the
    // post into each panel's ends), so the idle gate is "no pieces at all".
    const uint32 activePosts = FencePoolOf(current.Recipe, Components::SplineFencePartKind::Post).Count;
    const uint32 activeSpans = FencePoolOf(current.Recipe, Components::SplineFencePartKind::Span).Count;
    if (!current.Spline.Valid || (activePosts == 0u && activeSpans == 0u))
    {
        m_Wakes.Audit(candidate.Entity, !(current == state.Gate.LastSeen()), "Spline Fence", signals);
        m_Wakes.SetReads(state, /*ground*/ false, /*sceneMeshes*/ false);
        worldDirty |= RetireAll(world, &meshRegistry, state);
        state.Gate.MarkUnbuilt(current);
        states.Set(RecipeKind::Fence, candidate.Entity, BuildState::Failed,
                   current.Spline.Valid ? FenceNothingToPlaceReason(current.Recipe) : kSplineTooShortReason);
        return true;
    }

    const bool piecesAlive = PiecesAlive(world, state);
    if (conforms && state.RunSpline != current.Spline)
    {
        state.RunBounds = RunFrameBounds(splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                         candidate.FrameMatrix);
        state.RunSpline = current.Spline;
    }
    // Only the terrains near this run can hold its first build or move its ground. A Scene
    // conform also reads the meshes under the run, so they join its surface term.
    const Mathematics::AABB groundReach =
        WorldReachOf(candidate.Anchor, GroundReach(state.RunBounds, kGroundReadSlackMetres));
    current.SurfaceRevision = ObservedSurfaceRevision(
        conforms, conforms ? signals.Ground().Revision(world, state.Ground, groundReach, ConformGroundTerms::Heights) : 0u);
    const ConformSurfaceReadiness surfaceReadiness =
        conforms ? ConformSurfaceState(world, WorldReachOf(candidate.Anchor, state.RunBounds))
                 : ConformSurfaceReadiness::NoSurface;
    const bool sceneConform = conforms && candidate.Recipe.ConformTarget == Components::SplineConformTarget::Scene;
    // With no tree in this update the digest stands, and the recipe comes back for it.
    const bool meshesRead =
        !sceneConform || signals.ReadMeshesUnder(candidate.Anchor, state.RunBounds, state.SceneDigest);
    if (sceneConform)
    {
        current.SurfaceRevision = WithSceneDigest(state.SceneDigest.Value, current.SurfaceRevision);
    }
    m_Wakes.SetReads(state, conforms, sceneConform);
    m_Wakes.Audit(candidate.Entity, !piecesAlive || !(current == state.Gate.LastSeen()), "Spline Fence", signals);
    // The heights load on workers, also while the gate waits: a ray never reads a file.
    const auto heightsLanded = [&]
    {
        return !conforms ||
               RunHeightsLanded(world, splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                candidate.Anchor, candidate.FrameMatrix, kGroundReadSlackMetres);
    };
    if (!state.Gate.ShouldRebuild(current, piecesAlive, surfaceReadiness, conforms, deltaSeconds,
                                  candidate.Entity))
    {
        const BuildState waiting = StateWhileGateWaits(state.Gate, current);
        if (waiting != BuildState::Built)
            (void)heightsLanded();
        states.Set(RecipeKind::Fence, candidate.Entity, waiting,
                   waiting == BuildState::Held ? kHeldForTerrainReason : std::string_view());
        state.Hold = {};
        return waiting == BuildState::Built && meshesRead;
    }

    if (!heightsLanded())
    {
        states.Set(RecipeKind::Fence, candidate.Entity, BuildState::Held, kHeldForGroundHeightsReason);
        return false;
    }
    if (sceneConform && signals.HoldForMeshes(state.Hold))
    {
        ReportMeshWait(states, RecipeKind::Fence, candidate.Entity, state.Hold);
        return false;
    }
    state.Hold.Held = false;
    if (Rebuild(world, renderServices, meshRegistry, candidate, state))
        worldDirty = true;
    if (state.Hold.Held)
    {
        states.Set(RecipeKind::Fence, candidate.Entity, BuildState::Held, kHeldForPickingDataReason);
        return false;
    }
    // The rebuild registered its pools and released variants, which moves
    // the digest without any content changing: take it as built.
    state.PoolContent = PoolContentOf(meshRegistry, current.Recipe);
    state.PoolContentReloads = m_MeshReloads.load(std::memory_order_relaxed);
    current.PoolContent = state.PoolContent;
    state.Gate.MarkBuilt(current);
    states.Set(RecipeKind::Fence, candidate.Entity, BuildState::Built);
    // One more observation tells whether the build itself changed an input.
    return false;
}

bool SplineFenceController::PiecesAlive(const ECS::World& world, const FenceState& state)
{
    return std::all_of(state.Pieces.begin(), state.Pieces.end(),
                       [&world](const FencePieceEntity& piece) { return world.IsValid(piece.Entity); });
}

void SplineFenceController::Shutdown(ECS::World& world,
                                     Rendering::MeshGPURegistry* meshRegistry)
{
    bool worldDirty = false;
    for (auto& [entity, state] : m_States)
        worldDirty |= RetireAll(world, meshRegistry, state);
    m_States.Clear();
    m_Wakes.Reset();
    m_Materials.Clear();
    m_MeshReloadSubscription.Reset();
    m_SubscribedRegistry = nullptr;
    if (worldDirty)
        world.ProcessCommands();
}

bool SplineFenceController::RetirePieces(ECS::World& world, FenceState& state)
{
    bool destroyedAny = false;
    for (const FencePieceEntity& piece : state.Pieces)
    {
        if (world.IsValid(piece.Entity))
        {
            world.DestroyEntity(piece.Entity);
            destroyedAny = true;
        }
    }
    state.Pieces.clear();
    return destroyedAny;
}

bool SplineFenceController::RetireAll(ECS::World& world,
                                      Rendering::MeshGPURegistry* meshRegistry,
                                      FenceState& state)
{
    const bool destroyedAny = RetirePieces(world, state);
    state.MiterVariants.Retire(world, meshRegistry);
    state.MiterCuts.clear();
    return destroyedAny;
}

bool SplineFenceController::Rebuild(ECS::World& world,
                                    Engine::Renderer::RenderServices* renderServices,
                                    Rendering::MeshGPURegistry& meshRegistry,
                                    const Candidate& candidate, FenceState& state)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    const SplineECS::SplineHandle handle(candidate.SplineDataIndex,
                                         candidate.SplineDataGeneration);

    // Self-heal a stale arc-length LUT (a points writer that forgot RebuildCache).
    if (const auto* stale = splineService->GetSplineData(handle); stale && stale->Dirty)
        splineService->RebuildCache(handle);

    const Spline::SplineData* data = splineService->GetSplineData(handle);
    if (!data || !data->IsValid() || data->TotalArcLength <= 0.0f)
        return RetireAll(world, &meshRegistry, state);

    const Components::SplineFence& recipe = candidate.Recipe;
    const FencePool postPool = FencePoolOf(recipe, Components::SplineFencePartKind::Post);
    const FencePool spanPool = FencePoolOf(recipe, Components::SplineFencePartKind::Span);
    const FencePool crestPool = FencePoolOf(recipe, Components::SplineFencePartKind::Crest);
    const FencePool capPool = FencePoolOf(recipe, Components::SplineFencePartKind::Cap);
    const FencePool gatePool = FencePoolOf(recipe, Components::SplineFencePartKind::Gate);
    const uint32 activePosts = postPool.Count;
    const uint32 activeSpans = spanPool.Count;
    if (activePosts == 0u && activeSpans == 0u)
        return RetireAll(world, &meshRegistry, state); // Update() gates on this; keep Rebuild safe alone
    // Resolved even when the span pool is empty: the layout owns the report
    // that a crest row has no span tops to stand on, and it only speaks when
    // it is handed the crest pieces.
    const uint32 activeCrests = crestPool.Count;
    const uint32 activeCaps = activeCrests > 0u ? capPool.Count : 0u;
    const uint32 activeGates = AnyGateOverride(recipe) ? gatePool.Count : 0u;

    std::vector<FencePoolPiece> postPieces;
    std::vector<FencePoolPiece> spanPieces;
    std::vector<FencePoolPiece> crestPieces;
    std::vector<FencePoolPiece> capPieces;
    std::vector<FencePoolPiece> gatePieces;
    SplinePieceModelCache& modelCache = *m_ModelCache;
    if (!ResolvePool(renderServices, meshRegistry, modelCache, postPool.Meshes, activePosts, "post",
                     candidate.Entity, recipe.OverrideMaterial, state.MissesModel,
                     postPieces) ||
        !ResolvePool(renderServices, meshRegistry, modelCache, spanPool.Meshes, activeSpans, "span",
                     candidate.Entity, recipe.OverrideMaterial, state.MissesModel,
                     spanPieces) ||
        !ResolvePool(renderServices, meshRegistry, modelCache, crestPool.Meshes, activeCrests, "crest",
                     candidate.Entity, recipe.OverrideMaterial, state.MissesModel,
                     crestPieces) ||
        !ResolvePool(renderServices, meshRegistry, modelCache, capPool.Meshes, activeCaps, "cap",
                     candidate.Entity, recipe.OverrideMaterial, state.MissesModel,
                     capPieces) ||
        !ResolvePool(renderServices, meshRegistry, modelCache, gatePool.Meshes, activeGates, "gate",
                     candidate.Entity, recipe.OverrideMaterial, state.MissesModel,
                     gatePieces))
    {
        return RetireAll(world, &meshRegistry, state);
    }
    state.MissesModel = false;

    // The spline entity's world transform: SampleUniform frames are entity-local.
    const Mathematics::Matrix4x4& placerFrame = candidate.FrameMatrix;

    // Pieces are children of this entity, so their Transform is parent-local
    // while everything below lays out in the build frame (SplineLayout/PieceEntity.h).
    const Mathematics::Matrix4x4 invPlacerFrame = SplineLayout::InvertPlacerWorld(candidate.FrameMatrix);

    // Conform misses are otherwise indistinguishable from authored altitude; tally them
    // across the whole rebuild and report once at the end.
    ConformMissTally conformMisses;

    // ---- Draped centerline (shared with the tile recipe) ----
    const float32 worldArcLength = SplineLayout::WorldCenterlineLength(data->TotalArcLength, placerFrame);
    const bool overCenterlineBudget = worldArcLength > SplineLayout::kMaxCenterlineLengthMetres;
    if (overCenterlineBudget && !state.CenterlineBudgetLogged)
    {
        Logger::Log::Warning(
            "SplineFence: entity {} has a {:.0f} m centerline, past the {:.0f} m drape budget — "
            "the {:.2f} m sampling step coarsens beyond it, so the drape measures short and "
            "station spacing there is approximate",
            candidate.Entity.ToString(), worldArcLength, SplineLayout::kMaxCenterlineLengthMetres, SplineLayout::kCenterlineStepMetres);
    }
    state.CenterlineBudgetLogged = overCenterlineBudget;

    const uint32 denseCount = SplineLayout::CenterlineSampleCount(worldArcLength);
    std::vector<Spline::SplineFrame> localFrames;
    Spline::SampleUniform(*data, denseCount, localFrames);
    if (localFrames.size() < 2u)
        return RetireAll(world, &meshRegistry, state);

    const Vector3 worldUp(0.0f, 1.0f, 0.0f);
    const bool conform = recipe.ConformMode != Components::SplinePlacementConform::None;
    std::vector<SplineLayout::CenterSample> center;
    center.reserve(localFrames.size());
    for (const Spline::SplineFrame& frame : localFrames)
    {
        SplineLayout::CenterSample sample;
        sample.Pos = placerFrame.TransformPoint(frame.Position);
        sample.Normal = worldUp;
        if (conform)
        {
            Vector3 hit;
            Vector3 hitNormal;
            if (ConformRayDown(world, candidate.Anchor, sample.Pos, hit, &hitNormal, &conformMisses, recipe.ConformTarget))
            {
                sample.Pos.y = hit.y;
                if (recipe.ConformMode == Components::SplinePlacementConform::HeightAndSlope)
                    sample.Normal = SplineLayout::NormalizedOrFallback(hitNormal, worldUp);
            }
            else
            {
                // No ground here, so the authored altitude survives only as a
                // fallback. Declaring the sample unmeasured keeps it out of the
                // length the stations are derived from.
                sample.SurfaceValid = false;
            }
        }
        center.push_back(sample);
    }

    // ---- Run boundaries: every authored point is a mandatory station ----
    // SampleUniform spaces its frames evenly in LOCAL arc length, so an
    // authored point's arc length maps straight onto a fractional sample index.
    // A closed spline's parameterisation already covers the last->first
    // segment, so the wrap run needs no special case beyond the extra boundary.
    const uint32 segmentCount = data->GetSegmentCount();
    if (segmentCount == 0u)
        return RetireAll(world, &meshRegistry, state);
    const float32 lastIndex = static_cast<float32>(localFrames.size() - 1u);
    const float32 indexScale = lastIndex / data->TotalArcLength;
    std::vector<float32> runBoundaries;
    runBoundaries.reserve(segmentCount + 1u);
    for (uint32 i = 0; i <= segmentCount; ++i)
    {
        const float32 t = static_cast<float32>(i) / static_cast<float32>(segmentCount);
        const float32 distance = Spline::ParametricToDistance(*data, t);
        runBoundaries.push_back(std::clamp(distance * indexScale, 0.0f, lastIndex));
    }

    const std::vector<SplineLayout::FencePieceBounds> postBounds = PoolBounds(postPieces);
    const std::vector<SplineLayout::FencePieceBounds> spanBounds = PoolBounds(spanPieces);
    const std::vector<SplineLayout::FencePieceBounds> crestBounds = PoolBounds(crestPieces);
    const std::vector<SplineLayout::FencePieceBounds> capBounds = PoolBounds(capPieces);
    const std::vector<SplineLayout::FencePieceBounds> gateBounds = PoolBounds(gatePieces);
    state.PartBounds.clear();
    AppendMeshBounds(state.PartBounds, postPool, postBounds);
    AppendMeshBounds(state.PartBounds, spanPool, spanBounds);
    AppendMeshBounds(state.PartBounds, crestPool, crestBounds);
    AppendMeshBounds(state.PartBounds, capPool, capBounds);
    AppendMeshBounds(state.PartBounds, gatePool, gateBounds);
    FenceRecipePieces recipePieces;
    recipePieces.PostFootprint = postBounds.empty() ? nullptr : &postBounds.front();
    recipePieces.Spans = spanBounds;
    recipePieces.Gates = gateBounds;
    recipePieces.Crests = crestBounds;
    recipePieces.Caps = capBounds;
    SplineLayout::FenceLayoutParams layout = FenceLayoutParamsOf(recipe, recipePieces);
    layout.RunBoundaries = std::span<const float32>(runBoundaries);
    layout.Closed = data->IsEffectivelyClosed();
    layout.MaxPieces = kMaxFencePieces;

    if (conform)
    {
        // The station probe must land on the same kind of surface the drape
        // measured, or the run's length and its stations answer to different
        // grounds.
        const Components::SplineConformTarget conformTarget = recipe.ConformTarget;
        const Mathematics::WorldPosition anchor = candidate.Anchor;
        layout.Probe = [&world, &conformMisses, conformTarget, anchor](
                           const Vector3& at, float32& outAltitude, Vector3& outNormal)
        {
            Vector3 hit;
            Vector3 hitNormal;
            if (!ConformRayDown(world, anchor, at, hit, &hitNormal, &conformMisses, conformTarget))
                return false;
            outAltitude = hit.y;
            outNormal = hitNormal;
            return true;
        };
    }

    SplineLayout::TiltClampReport tiltClamp;
    layout.OutTiltClamp = &tiltClamp;

    const SplineLayout::FenceLayoutResult built = SplineLayout::BuildFenceLayout(center, layout);
    // Every conform ray for this rebuild has now been cast (the centerline drape plus
    // BuildFenceLayout's per-station probes), so the tally is complete.
    if (HoldForPendingBvh(conformMisses, candidate.Entity, state.Hold))
        return false;
    state.RunSpanCounts = built.RunSpanCounts;
    ReportConformMisses(conformMisses, candidate.Entity, state.LoggedConformMisses);
    state.Ground.RecordBuild(conformMisses);
    ReportTiltClamp(tiltClamp, candidate.Entity, layout.MaxTiltDegrees, state.LoggedTiltClamps);
    ReportSpanRollBorrowed(built.RollBorrowedSpans, candidate.Entity,
                           state.LoggedRollBorrowedSpans);
    // One report per rebuild, so the latch compares like with like: the layout's
    // lines, and on a fence that builds, the miter variants' lines after them.
    const auto* entityName = world.GetComponent<Components::Name>(candidate.Entity);
    const std::string_view name =
        entityName ? entityName->View() : std::string_view();
    if (built.Stations.empty() && built.Spans.empty())
    {
        ReportRecipeValidation(built.Validation, name, candidate.Entity, state.LoggedValidation);
        return RetireAll(world, &meshRegistry, state);
    }

    // ---- Cut variants at the bare joins (fence design section 4c) ----
    const SplineLayout::MiterVariantPlan plan = SplineLayout::PlanMiterVariants(built);
    const std::vector<FenceMiterSource> spanSources =
        MiterSources(meshRegistry, spanPool.Meshes, spanPieces, spanBounds);
    const std::vector<FenceMiterSource> crestSources =
        MiterSources(meshRegistry, crestPool.Meshes, crestPieces, crestBounds);
    const std::vector<FenceMiterSource> gateSources =
        MiterSources(meshRegistry, gatePool.Meshes, gatePieces, gateBounds);
    const FenceMiterVariants variants = CommitFenceMiterVariants(
        meshRegistry, state.MiterVariants, state.MiterCuts,
        candidate.Entity, plan, {spanSources, crestSources, gateSources});
    std::vector<FencePoolPiece> variantPieces(variants.Meshes.size());
    for (size_t v = 0; v < variants.Meshes.size(); ++v)
        variantPieces[v] = MiterVariantPiece(
            PoolPieceOfVariant(plan.Variants[v], spanPieces, crestPieces, gatePieces),
            variants.Meshes[v]);
    const std::vector<uint32> spanVariants = DrawnVariants(plan.SpanVariants, variants);
    const std::vector<uint32> crestVariants = DrawnVariants(plan.CrestVariants, variants);

    std::vector<std::string> report = built.Validation;
    report.insert(report.end(), variants.Report.begin(), variants.Report.end());
    ReportRecipeValidation(report, name, candidate.Entity, state.LoggedValidation);

    FenceEmissionPools pools;
    pools.Posts = postPieces;
    pools.Spans = spanPieces;
    pools.Crests = crestPieces;
    pools.Caps = capPieces;
    pools.Gates = gatePieces;
    pools.SpanBounds = spanBounds;
    pools.GateBounds = gateBounds;
    pools.CrestBounds = crestBounds;
    pools.CapBounds = capBounds;
    // Stations were laid out on the pool's first footprint (the family stands
    // in for its members), so the pose and the transform agree only if the
    // transform reads that same footprint's axis.
    pools.PostAxis = layout.PostPiece.Axis();
    pools.Seed = recipe.Seed;
    pools.Variants = variantPieces;
    pools.SpanVariants = spanVariants;
    pools.CrestVariants = crestVariants;
    // In the order the layout spent the piece budget in.
    const std::vector<FenceEmission> emissions = BuildFenceEmissions(built, pools);
    if (emissions.empty())
        return RetireAll(world, &meshRegistry, state);

    // Pieces keep their entities for as long as what they are survives
    // (SplineRecipes/FencePieceReuse.h), so a rebuild keeps the selection: the span
    // an author just made a gate is still the one selected.
    return ReconcileFencePieces(world, candidate.Entity, invPlacerFrame, emissions, state.Pieces);
}

} // namespace GameEngine::SplineRecipes
