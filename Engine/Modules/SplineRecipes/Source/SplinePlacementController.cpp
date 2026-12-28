#include "SplineRecipes/SplinePlacementController.h"

#include "Components/GeneratedEntity.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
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
#include "SplineLayout/PieceEntity.h"
#include "SplineLayout/SeamShear.h"
#include "SplineRecipes/SplinePieceMaterial.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineLayout/TileLayout.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"
#include "SplineSurfaceConformInternal.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <span>
#include <string>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;

constexpr uint32 kMaxTiles = 2048;
constexpr float32 kMinSpacing = 0.05f;

} // namespace

SplinePlacementController::Candidate SplinePlacementController::MakeCandidate(ECS::EntityHandle entity,
                                                                              const Components::SplineComponent& spline, const Components::SplinePlacement& placement,
                                                                              const Components::WorldTransform& transform)
{
    Candidate candidate;
    candidate.Entity = entity;
    candidate.Recipe = placement;
    candidate.SplineDataIndex = spline.SplineDataIndex;
    candidate.SplineDataGeneration = spline.SplineDataGeneration;
    // The frame of the anchor: 0 within 16,384 m of the origin keeps the 32-bit world values.
    candidate.Anchor = transform.GetPosition().FrameAnchor();
    candidate.FrameMatrix = transform.ToMatrix4x4(transform.GetPosition() - candidate.Anchor);
    return candidate;
}

void SplinePlacementController::Update(ECS::World& world,
                                       Engine::Renderer::RenderServices* renderServices,
                                       Rendering::MeshGPURegistry& meshRegistry,
                                       float32 deltaSeconds,
                                       RecipeBuildStates& states,
                                       RecipeSignals& signals)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    // A world reset removes every generated tile and sends no Removed event: no snapshot or scene file
    // holds a GeneratedEntity, so each cached handle names an entity that does not exist. Drop the
    // state here and build again; the model cache owner releases headless model entries once per reset.
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (resetGeneration != m_LastWorldResetGeneration)
    {
        m_LastWorldResetGeneration = resetGeneration;
        m_States.Clear();
        m_Wakes.Reset();
    }

    const bool missedModelChanged = RetryMissedModels(*m_ModelCache, m_SeenMissedModelChanges, m_States);
    if (m_Materials.Update(renderServices))
        WakeAll();
    bool worldDirty = false;
    const auto retire = [&world, &states, &worldDirty](ECS::EntityHandle recipe, PlacementState& state)
    {
        worldDirty |= RetireTiles(world, state);
        states.Erase(RecipeKind::Placement, recipe);
    };
    const std::span<const ECS::EntityHandle> due = m_Wakes.CollectDue(
        world, *splineService, m_States, signals, retire,
        [&world](const PlacementState& state) { return TilesAlive(world, state); }, missedModelChanged,
        [](ECS::EntityHandle, const PlacementState& state) { return state.MissesModel; });
    for (const ECS::EntityHandle entity : due)
    {
        Candidate candidate = MakeCandidate(entity, *world.GetComponent<Components::SplineComponent>(entity),
                                            *world.GetComponent<Components::SplinePlacement>(entity),
                                            *world.GetComponent<Components::WorldTransform>(entity));
        // A missing override reads as none: the pieces follow their models' materials.
        candidate.Recipe.OverrideMaterial = m_Materials.Bindable(renderServices, candidate.Recipe.OverrideMaterial);
        if (!UpdateRecipe(world, renderServices, meshRegistry, *splineService, candidate, deltaSeconds, states, signals,
                          *m_States.Find(entity), worldDirty))
            m_Wakes.KeepAwake(entity);
    }

    if (worldDirty)
        world.ProcessCommands();
}

bool SplinePlacementController::UpdateRecipe(ECS::World& world,
                                             Engine::Renderer::RenderServices* renderServices,
                                             Rendering::MeshGPURegistry& meshRegistry,
                                             const SplineECS::SplineService& splineService,
                                             const Candidate& candidate, float32 deltaSeconds,
                                             RecipeBuildStates& states, RecipeSignals& signals,
                                             PlacementState& state, bool& worldDirty)
{
    ObservedState current;
    current.Spline = ObserveSpline(splineService, candidate.SplineDataIndex,
                                   candidate.SplineDataGeneration, candidate.Anchor,
                                   candidate.FrameMatrix);
    current.Recipe = candidate.Recipe;
    // Conforming is this recipe's only ground read — it has no width fit.
    const bool conforms =
        candidate.Recipe.ConformMode != Components::SplinePlacementConform::None;

    if (!current.Spline.Valid || Components::ActivePoolCount(current.Recipe.StraightPool) == 0u)
    {
        m_Wakes.Audit(candidate.Entity, !(current == state.Gate.LastSeen()), "Spline Placement", signals);
        m_Wakes.SetReads(state, /*ground*/ false, /*sceneMeshes*/ false);
        worldDirty |= RetireTiles(world, state);
        state.Gate.MarkUnbuilt(current);
        states.Set(RecipeKind::Placement, candidate.Entity, BuildState::Failed,
                   current.Spline.Valid ? kNoTileReason : kSplineTooShortReason);
        return true;
    }

    const bool tilesAlive = TilesAlive(world, state);
    if (conforms && state.RunSpline != current.Spline)
    {
        state.RunBounds = RunFrameBounds(splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                         candidate.FrameMatrix);
        state.RunSpline = current.Spline;
    }
    // Only the terrains near this run can hold its first build or move its ground. A Scene
    // conform also reads the meshes under the run, so they join its surface term.
    const Mathematics::AABB groundReach =
        WorldReachOf(candidate.Anchor, GroundReach(state.RunBounds, PlacementGroundReach(candidate.Recipe)));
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
    m_Wakes.Audit(candidate.Entity, !tilesAlive || !(current == state.Gate.LastSeen()), "Spline Placement", signals);
    // The heights load on workers, also while the gate waits: a ray never reads a file.
    const auto heightsLanded = [&]
    {
        return !conforms ||
               RunHeightsLanded(world, splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                candidate.Anchor, candidate.FrameMatrix, PlacementGroundReach(candidate.Recipe));
    };
    if (!state.Gate.ShouldRebuild(current, tilesAlive, surfaceReadiness, conforms, deltaSeconds,
                                  candidate.Entity))
    {
        const BuildState waiting = StateWhileGateWaits(state.Gate, current);
        if (waiting != BuildState::Built)
            (void)heightsLanded();
        states.Set(RecipeKind::Placement, candidate.Entity, waiting,
                   waiting == BuildState::Held ? kHeldForTerrainReason : std::string_view());
        state.Hold = {};
        return waiting == BuildState::Built && meshesRead;
    }

    if (!heightsLanded())
    {
        states.Set(RecipeKind::Placement, candidate.Entity, BuildState::Held, kHeldForGroundHeightsReason);
        return false;
    }
    if (sceneConform && signals.HoldForMeshes(state.Hold))
    {
        ReportMeshWait(states, RecipeKind::Placement, candidate.Entity, state.Hold);
        return false;
    }
    state.Hold.Held = false;

    if (Rebuild(world, renderServices, meshRegistry, candidate, state))
        worldDirty = true;

    if (!state.Hold.Held)
    {
        state.Gate.MarkBuilt(current);
    }
    states.Set(RecipeKind::Placement, candidate.Entity, state.Hold.Held ? BuildState::Held : BuildState::Built,
               state.Hold.Held ? kHeldForPickingDataReason : std::string_view());
    // One more observation tells whether the build itself changed an input.
    return false;
}

bool SplinePlacementController::TilesAlive(const ECS::World& world, const PlacementState& state)
{
    return std::all_of(state.Tiles.begin(), state.Tiles.end(),
                       [&world](ECS::EntityHandle tile) { return world.IsValid(tile); });
}

void SplinePlacementController::Shutdown(ECS::World& world)
{
    bool worldDirty = false;
    for (auto& [entity, state] : m_States)
        worldDirty |= RetireTiles(world, state);
    m_States.Clear();
    m_Wakes.Reset();
    m_Materials.Clear();
    if (worldDirty)
        world.ProcessCommands();
}

bool SplinePlacementController::RetireTiles(ECS::World& world, PlacementState& state)
{
    bool destroyedAny = false;
    for (ECS::EntityHandle tile : state.Tiles)
    {
        if (world.IsValid(tile))
        {
            world.DestroyEntity(tile);
            destroyedAny = true;
        }
    }
    state.Tiles.clear();
    state.TileStationIndices.clear();
    return destroyedAny;
}

bool SplinePlacementController::Rebuild(ECS::World& world,
                                        Engine::Renderer::RenderServices* renderServices,
                                        Rendering::MeshGPURegistry& meshRegistry,
                                        const Candidate& candidate, PlacementState& state)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    const SplineECS::SplineHandle handle(candidate.SplineDataIndex,
                                         candidate.SplineDataGeneration);

    // Self-heal a stale arc-length LUT (a points writer that forgot RebuildCache).
    if (const auto* data = splineService->GetSplineData(handle); data && data->Dirty)
        splineService->RebuildCache(handle);

    const Spline::SplineData* data = splineService->GetSplineData(handle);
    if (!data || !data->IsValid() || data->TotalArcLength <= 0.0f)
        return RetireTiles(world, state);

    const Components::SplinePlacement& recipe = candidate.Recipe;
    const float32 spacing = std::max(recipe.Spacing, kMinSpacing);
    const float32 arcLength = data->TotalArcLength;

    // Resolve every active straight-pool entry, each once per GUID (the cache
    // is shared across every placement). All active entries must load: a
    // partial pool would have to substitute picks — and reshuffle the path the
    // moment the missing mesh appeared — so placement idles until the recipe
    // is whole.
    const uint32 activeStraights = Components::ActivePoolCount(recipe.StraightPool);
    if (activeStraights == 0u)
        return RetireTiles(world, state); // Update() gates on this; keep Rebuild safe alone
    const uint32 submeshIndex = 0u; // v1: first submesh; kit tiles are single-mesh
    struct PoolPiece
    {
        Components::LocalBounds Bounds{};
        Components::MeshRenderer Renderer{};
    };
    std::vector<PoolPiece> pieces(activeStraights);
    std::string failedGuids; // every failing entry, so no failure hides behind the first
    for (uint32 p = 0; p < activeStraights; ++p)
    {
        const GUID modelGuid = recipe.StraightPool[p].ToGuid();
        const Engine::Renderer::ModelRenderResources* resources =
            m_ModelCache->Resolve(renderServices, meshRegistry, modelGuid);
        if (!resources || !resources->modelAsset)
        {
            if (!failedGuids.empty())
                failedGuids += ", ";
            failedGuids += modelGuid.ToString();
            continue;
        }

        PoolPiece& piece = pieces[p];
        const auto* gpuEntry =
            (submeshIndex < resources->meshHandles.size())
                ? meshRegistry.Find(resources->meshHandles[submeshIndex])
                : nullptr;
        if (gpuEntry)
            piece.Bounds.Box = gpuEntry->bounds;
        else
            piece.Bounds = Engine::Renderer::ComputeModelBounds(*resources->modelAsset);
        BindPieceMaterial(piece.Renderer, *resources, submeshIndex, recipe.OverrideMaterial);
        piece.Renderer.shadowCasting = Components::ShadowCasting::On;
        piece.Renderer.receiveShadows = true;
        piece.Renderer.motionVectors = false; // tiles only move on re-place
    }
    if (!failedGuids.empty())
    {
        if (!state.MissesModel)
        {
            Logger::Log::Warning(
                "SplinePlacement: straight-pool model(s) {} failed to load. The placement on entity {} has no "
                "tiles until the files of the models are back or the mesh references are fixed",
                failedGuids, candidate.Entity.ToString());
            state.MissesModel = true;
        }
        return RetireTiles(world, state);
    }
    state.MissesModel = false;

    // The spline entity's world transform: SampleUniform frames are entity-local.
    const Mathematics::Matrix4x4& placerFrame = candidate.FrameMatrix;
    const Vector3 frameOrigin = placerFrame.TransformPoint(Vector3(0.0f, 0.0f, 0.0f));

    // Tiles are children of this entity, so their Transform is parent-local
    // while everything below lays out in the build frame (SplineLayout/PieceEntity.h).
    const Mathematics::Matrix4x4 invPlacerFrame = SplineLayout::InvertPlacerWorld(candidate.FrameMatrix);

    // Conform misses are otherwise indistinguishable from authored altitude; tally them
    // across the whole rebuild and report once at the end.
    ConformMissTally conformMisses;

    // Layout walks one footprint for the whole family: a pool is a set of
    // interchangeable cross-sections (validated at edit time), so the first
    // entry's bounds stand in for every member.
    const Components::LocalBounds& layoutBounds = pieces[0].Bounds;

    // ---- Draped centerline ----
    // Tiles are spaced along the CONFORMED centerline, not the authored arc:
    // on sloped ground the authored curve's arc length under-counts the
    // distance the tiles actually cover (measured: 3D steps up to ~2x the
    // requested spacing on a steep crest), which opened gaps downhill. Dense
    // samples of the authored curve are transformed, laterally offset, and
    // draped by the shared conform ray; tile stations then walk this polyline
    // by true 3D length (Placement/TileLayout.h).
    //
    // The 3D walk has a known cost on near-vertical ground: arc length there is
    // almost all altitude, so a face climbing 9 m inside 0.2 m of horizontal
    // distance takes five stations at 2 m spacing and stacks five tiles on the
    // same footprint. The tilt ceiling keeps each of them upright rather than
    // edge-on, and the clamp report tells the author the ground is that steep,
    // but the pile-up itself is inherent to spacing by draped length and is not
    // fixed here — the bent-strip work is where it goes away.
    const float32 worldArcLength = SplineLayout::WorldCenterlineLength(arcLength, placerFrame);
    const bool overCenterlineBudget = worldArcLength > SplineLayout::kMaxCenterlineLengthMetres;
    if (overCenterlineBudget && !state.CenterlineBudgetLogged)
    {
        Logger::Log::Warning(
            "SplinePlacement: entity {} has a {:.0f} m centerline, past the {:.0f} m drape "
            "budget — the {:.2f} m sampling step coarsens beyond it, so the drape measures "
            "short and tile spacing there is approximate",
            candidate.Entity.ToString(), worldArcLength, SplineLayout::kMaxCenterlineLengthMetres,
            SplineLayout::kCenterlineStepMetres);
    }
    state.CenterlineBudgetLogged = overCenterlineBudget;
    const uint32 denseCount = SplineLayout::CenterlineSampleCount(worldArcLength);
    std::vector<Spline::SplineFrame> localFrames;
    Spline::SampleUniform(*data, denseCount, localFrames);
    if (localFrames.size() < 2u)
        return RetireTiles(world, state);

    const Vector3 worldUp(0.0f, 1.0f, 0.0f);
    const bool conform = recipe.ConformMode != Components::SplinePlacementConform::None;
    std::vector<SplineLayout::CenterSample> center;
    center.reserve(localFrames.size());
    for (const Spline::SplineFrame& frame : localFrames)
    {
        Vector3 pos = placerFrame.TransformPoint(frame.Position);
        const Vector3 worldTangent =
            SplineLayout::NormalizedOrFallback(placerFrame.TransformPoint(frame.Forward) - frameOrigin,
                                 Vector3(0.0f, 0.0f, 1.0f));
        // Ground-plane travel direction; vertical tangents fall back to +Z.
        const Vector3 forward = SplineLayout::NormalizedOrFallback(Vector3(worldTangent.x, 0.0f, worldTangent.z),
                                                     Vector3(0.0f, 0.0f, 1.0f));
        if (recipe.LateralOffset != 0.0f)
        {
            // Cross(worldUp, forward) is the RIGHT of travel in this LH +Y-up
            // engine (+X when travelling +Z).
            const Vector3 right = SplineLayout::NormalizedOrFallback(Vector3::Cross(worldUp, forward), Vector3(1.0f, 0.0f, 0.0f));
            pos = pos + right * recipe.LateralOffset;
        }

        SplineLayout::CenterSample sample;
        sample.Pos = pos;
        sample.Normal = worldUp;
        if (conform)
        {
            // One ray carries position and full surface orientation: the pick
            // returns the hit triangle's normal (mesh ground) or the
            // heightfield-gradient normal (planar terrain), so tiles get pitch
            // AND lateral roll.
            Vector3 hit;
            Vector3 hitNormal;
            if (ConformRayDown(world, candidate.Anchor, pos, hit, &hitNormal, &conformMisses, recipe.ConformTarget))
            {
                sample.Pos.y = hit.y;
                if (recipe.ConformMode == Components::SplinePlacementConform::HeightAndSlope)
                    sample.Normal = SplineLayout::NormalizedOrFallback(hitNormal, worldUp);
            }
            else
            {
                // No ground here, so the authored altitude survives only as a
                // fallback. Declaring the sample unmeasured keeps it out of
                // the length the stations are derived from.
                sample.SurfaceValid = false;
            }
        }
        center.push_back(sample);
    }

    SplineLayout::TileLayoutParams layout;
    layout.Spacing = spacing;
    layout.Fit = recipe.Fit;
    layout.AlignToSurfaceNormal =
        recipe.ConformMode == Components::SplinePlacementConform::HeightAndSlope;
    layout.SlopeBlend = recipe.SlopeBlend;
    layout.MaxTiltDegrees = recipe.MaxTiltDegrees;
    layout.MeshBoundsCenter = layoutBounds.Box.center;
    layout.MeshBoundsHalfExtents = layoutBounds.Box.halfExtents;
    layout.PlantMode = recipe.PlantMode;
    layout.MaxTiles = kMaxTiles;
    layout.Seed = recipe.Seed;
    layout.SpacingJitterMetres = recipe.SpacingJitterMetres;
    layout.YawJitterDegrees = recipe.YawJitterDegrees;
    layout.LateralJitterMetres = recipe.LateralJitterMetres;
    layout.DropoutChance = recipe.DropoutChance;
    layout.EndTaperMetres = recipe.EndTaperMetres;
    SplineLayout::TiltClampReport tiltClamp;
    layout.OutTiltClamp = &tiltClamp;
    if (conform)
    {
        // One more ray per tile, at the station the tile actually lands on:
        // the dense polyline is a chord approximation, and interpolating it
        // cuts every kerb, berm and crest that falls between two samples.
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
    std::vector<SplineLayout::TilePose> poses = SplineLayout::BuildTilePoses(center, layout);
    // Every conform ray for this rebuild has now been cast (the centerline drape plus
    // BuildTilePoses' per-station probes), so the tally is complete. Reported before the
    // empty-layout return so a spline that missed the ground entirely still says so.
    if (HoldForPendingBvh(conformMisses, candidate.Entity, state.Hold))
        return false;
    ReportConformMisses(conformMisses, candidate.Entity, state.LoggedConformMisses);
    state.Ground.RecordBuild(conformMisses);
    ReportTiltClamp(tiltClamp, candidate.Entity, recipe.MaxTiltDegrees,
                    state.LoggedTiltClamps);
    if (poses.empty())
        return RetireTiles(world, state);

    // Per-station family pick — a pure function of (Seed, station index), so a
    // rebuild reproduces identical picks and an upstream knot edit leaves
    // earlier stations' meshes untouched (SplinePoolSelection.h). The key is the
    // pose's STATION ORDINAL, not its index in this vector: dropout removes
    // stations, and numbering the survivors 0..N-1 would give every tile past
    // the first gap a different mesh each time a gap opened or closed.
    std::vector<uint32> picks(poses.size());
    for (size_t i = 0; i < poses.size(); ++i)
        picks[i] = Components::SplinePoolSelect(recipe.Seed, Components::SplinePoolRole::Straight,
                                                poses[i].StationIndex, activeStraights);

    // Which local axis of the family's footprint runs along the path — the same
    // rule the fence recipe reads, so a piece is laid along the axis its extent
    // was measured on. BuildTilePoses derived it from these same bounds; the
    // shear and the emitted transform below must not answer it differently.
    const SplineLayout::PieceAxis pieceAxis = SplineLayout::ChoosePieceAxis(layoutBounds.Box.halfExtents);

    // Seam-shear clamp (geometry in Placement/SeamShear.h): skew each tile so
    // its across-travel edge lands on its joints' bisectors. The bisector is a
    // WORLD direction, so the shear is not signed by which way the tile is laid
    // — the axis reaches Position, through the centering term ApplySeamShear
    // carries. It gets the SAME layoutBounds center the poses were built with,
    // not the picked mesh's own. The renderer's CPU inverse-transpose normal
    // matrix absorbs the shear, so lighting stays correct.
    if (recipe.SeamShearMaxDegrees > 0.0f && poses.size() >= 2)
    {
        std::vector<Vector3> forwards;
        forwards.reserve(poses.size());
        for (const SplineLayout::TilePose& pose : poses)
            forwards.push_back(pose.Forward);
        SplineLayout::ApplySeamShear(poses, SplineLayout::ComputeSeamShearFactors(forwards, recipe.SeamShearMaxDegrees),
                       layoutBounds.Box.center, pieceAxis);
    }

    // The station ordinals this rebuild produced, parallel to `poses`. They are
    // what the picks key on, so they are also what decides whether the live
    // tiles can be kept.
    std::vector<uint32> stationIndices;
    stationIndices.reserve(poses.size());
    for (const SplineLayout::TilePose& pose : poses)
        stationIndices.push_back(pose.StationIndex);

    // Count-stable update with unchanged picks and material: rewrite local Transforms only —
    // the hierarchy system propagates to WorldTransform and bumps its Version.
    // Picks are pure in (Seed, station ordinal), so an unchanged pool, Seed and
    // ORDINAL SEQUENCE means every tile keeps the mesh it already renders. The
    // sequence is the load-bearing term: with dropout on, a rebuild can return
    // the same number of stations drawn from a different set, and comparing
    // counts alone would leave those tiles showing the previous set's meshes.
    const bool sameRenderers =
        state.Gate.AppliedOnce() &&
        state.Gate.Applied().Recipe.OverrideMaterial == recipe.OverrideMaterial &&
        std::equal(std::begin(state.Gate.Applied().Recipe.StraightPool),
                   std::end(state.Gate.Applied().Recipe.StraightPool),
                   std::begin(recipe.StraightPool)) &&
        state.Gate.Applied().Recipe.Seed == recipe.Seed &&
        state.TileStationIndices == stationIndices;
    const bool allTilesAlive = std::all_of(state.Tiles.begin(), state.Tiles.end(),
                                           [&](ECS::EntityHandle t) { return world.IsValid(t); });
    if (sameRenderers && allTilesAlive && state.Tiles.size() == poses.size())
    {
        for (size_t i = 0; i < poses.size(); ++i)
        {
            if (auto* t = world.GetComponentForWrite<Components::Transform>(state.Tiles[i]))
                SplineLayout::WriteParentLocalPose(*t, invPlacerFrame, poses[i], pieceAxis, 1.0f);
        }
        return false;
    }

    RetireTiles(world, state);

    state.Tiles.reserve(poses.size());
    for (size_t i = 0; i < poses.size(); ++i)
    {
        const PoolPiece& piece = pieces[picks[i]];
        ECS::Entity tile = world.Create();
        Components::Transform transform{};
        SplineLayout::WriteParentLocalPose(transform, invPlacerFrame, poses[i], pieceAxis, 1.0f);
        tile.Set(transform);
        tile.Set(piece.Renderer);
        tile.Set(piece.Bounds);
        tile.Set(Components::GeneratedEntity{});
        // Parenting is what keeps the hierarchy readable: the tiles collapse
        // under the placer instead of flooding the scene root.
        tile.Set(Components::Parent{candidate.Entity});
        tile.Set(SplineLayout::MakePieceLabel("Tile", static_cast<uint32>(i)));
        state.Tiles.push_back(tile.GetHandle());
    }
    state.TileStationIndices = std::move(stationIndices);
    return true;
}

} // namespace GameEngine::SplineRecipes
