#include "SplineRecipes/SplineWall/SplineWallController.h"

#include "Assets/ModelAsset.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "../SplineSurfaceConformInternal.h"
#include "SplineLayout/CenterlineSampling.h"
#include "SplineRecipes/GeneratedSplineMesh.h"
#include "SplineLayout/PieceEntity.h"
#include "SplineRecipes/RecipeValidation.h"
#include "SplineRecipes/SplineChunkSlots.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/SplineSweepStations.h"
#include "SplineRecipes/SplineWall/SplineWallBuild.h"
#include "SplineRecipes/SplineWall/SplineWallSanitize.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineLayout/TileLayout.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "SplineGeometry/SplineStripBuilder.h"

#include <string>
#include <utility>

namespace GameEngine::SplineRecipes
{
namespace
{

using Mathematics::Vector3;
namespace SG = GameEngine::SplineGeometry;

// Chunk length in world metres, and the ceiling on chunks per wall: the
// extrude's, so a wall and a road of one length cull alike. Chunks share their
// boundary station, so neighbouring meshes meet on identical rings.
constexpr float32 kChunkLengthMetres = 50.0f;
constexpr uint32 kMaxChunks = 200;

// The built-in material's linear base colour: a flat mid grey, so a wall with no
// material assigned renders as a wall rather than a white block.
constexpr float32 kDefaultWallGrey = 0.45f;

GUID DefaultWallMaterialGuid()
{
    return GUID::Derive(GUID::Null(), "engine/material/spline-wall-default");
}

// The key space a wall's chunk meshes re-register under, one key per chunk slot,
// so the handle, the GPUScene row and the chunk entity survive a rebuild.
GUID ChunkKeySpace(ECS::EntityHandle entity)
{
    return GUID::Derive(GUID::Null(), "engine/mesh/spline-wall/" + entity.ToString());
}

bool ReadsGround(const Components::SplineWall& recipe)
{
    return recipe.ConformMode != Components::SplinePlacementConform::None;
}

} // namespace

SplineWallController::Candidate SplineWallController::MakeCandidate(ECS::EntityHandle entity,
                                                                    const Components::SplineComponent& spline, const Components::SplineWall& recipe,
                                                                    const Components::WorldTransform& transform)
{
    Candidate candidate;
    candidate.Entity = entity;
    candidate.Authored = recipe;
    candidate.Recipe = SanitizeWallRecipe(recipe);
    candidate.SplineDataIndex = spline.SplineDataIndex;
    candidate.SplineDataGeneration = spline.SplineDataGeneration;
    // The frame of the anchor: 0 within 16,384 m of the origin keeps the 32-bit world values.
    candidate.Anchor = transform.GetPosition().FrameAnchor();
    candidate.FrameMatrix = transform.ToMatrix4x4(transform.GetPosition() - candidate.Anchor);
    return candidate;
}

void SplineWallController::Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                  Rendering::MeshGPURegistry& meshRegistry,
                                  float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    if (!splineService)
        return;

    // A world reset removes every generated chunk and sends no Removed event: no snapshot or scene file
    // holds a GeneratedEntity, so each cached handle names an entity that does not exist. Drop the
    // state here, before the query, and build again.
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    if (resetGeneration != m_LastWorldResetGeneration)
    {
        m_LastWorldResetGeneration = resetGeneration;
        DropStateAfterWorldReset(&meshRegistry);
    }

    if (m_Materials.Update(renderServices))
        WakeAll();
    bool worldDirty = false;
    const auto retire = [&world, &meshRegistry, &states, &worldDirty](ECS::EntityHandle recipe, WallState& state)
    {
        worldDirty |= state.Chunks.Retire(world, &meshRegistry);
        states.Erase(RecipeKind::Wall, recipe);
    };
    const std::span<const ECS::EntityHandle> due = m_Wakes.CollectDue(
        world, *splineService, m_States, signals, retire,
        [&world](const WallState& state) { return state.Chunks.ChunksAlive(world); }, /*kindSignal*/ false,
        [](ECS::EntityHandle, const WallState&) { return false; });
    for (const ECS::EntityHandle entity : due)
    {
        Candidate candidate = MakeCandidate(entity, *world.GetComponent<Components::SplineComponent>(entity),
                                            *world.GetComponent<Components::SplineWall>(entity),
                                            *world.GetComponent<Components::WorldTransform>(entity));
        // A missing material reads as none: the wall takes the built-in one.
        candidate.Recipe.Material = m_Materials.Bindable(renderServices, candidate.Recipe.Material);
        if (!UpdateRecipe(world, renderServices, meshRegistry, *splineService, candidate, deltaSeconds, states, signals,
                          *m_States.Find(entity), worldDirty))
            m_Wakes.KeepAwake(entity);
    }

    if (worldDirty)
        world.ProcessCommands();
}

bool SplineWallController::UpdateRecipe(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                        Rendering::MeshGPURegistry& meshRegistry,
                                        const SplineECS::SplineService& splineService, const Candidate& candidate,
                                        float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals,
                                        WallState& state, bool& worldDirty)
{
    ObservedState current;
    current.Spline = ObserveSpline(splineService, candidate.SplineDataIndex,
                                   candidate.SplineDataGeneration, candidate.Anchor,
                                   candidate.FrameMatrix);
    current.Recipe = candidate.Recipe;
    const bool readsGround = ReadsGround(candidate.Recipe);

    if (!current.Spline.Valid)
    {
        m_Wakes.Audit(candidate.Entity, !(current == state.Gate.LastSeen()), "Spline Wall", signals);
        m_Wakes.SetReads(state, /*ground*/ false, /*sceneMeshes*/ false);
        worldDirty |= state.Chunks.Retire(world, &meshRegistry);
        state.Gate.MarkUnbuilt(current);
        states.Set(RecipeKind::Wall, candidate.Entity, BuildState::Failed, kSplineTooShortReason);
        return true;
    }

    // Only the terrains near this run can hold its first build or move its ground.
    const Mathematics::AABB runBounds =
        readsGround ? RunFrameBounds(splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                     candidate.FrameMatrix)
                    : Mathematics::AABB::Empty();
    const Mathematics::AABB groundReach =
        WorldReachOf(candidate.Anchor, GroundReach(runBounds, kGroundReadSlackMetres));
    current.SurfaceRevision = ObservedSurfaceRevision(
        readsGround,
        readsGround ? signals.Ground().Revision(world, state.Ground, groundReach, ConformGroundTerms::HeightsAndBakes)
                    : 0u);
    const ConformSurfaceReadiness surfaceReadiness =
        readsGround ? ConformSurfaceState(world, WorldReachOf(candidate.Anchor, runBounds))
                    : ConformSurfaceReadiness::NoSurface;
    const bool chunksAlive = state.Chunks.ChunksAlive(world);
    m_Wakes.SetReads(state, readsGround, /*sceneMeshes*/ false);
    m_Wakes.Audit(candidate.Entity, !chunksAlive || !(current == state.Gate.LastSeen()), "Spline Wall", signals);
    // The heights load on workers, also while the gate waits: a ray never reads a file.
    const auto heightsLanded = [&]
    {
        return !readsGround ||
               RunHeightsLanded(world, splineService, candidate.SplineDataIndex, candidate.SplineDataGeneration,
                                candidate.Anchor, candidate.FrameMatrix, kGroundReadSlackMetres);
    };
    if (!state.Gate.ShouldRebuild(current, chunksAlive, surfaceReadiness, readsGround, deltaSeconds, candidate.Entity))
    {
        const BuildState waiting = StateWhileGateWaits(state.Gate, current);
        if (waiting != BuildState::Built)
            (void)heightsLanded();
        states.Set(RecipeKind::Wall, candidate.Entity, waiting,
                   waiting == BuildState::Held    ? kHeldForTerrainReason
                   : waiting == BuildState::Built ? state.EmptyReason
                                                  : std::string_view());
        state.Hold = {};
        return waiting == BuildState::Built;
    }

    if (!heightsLanded())
    {
        states.Set(RecipeKind::Wall, candidate.Entity, BuildState::Held, kHeldForGroundHeightsReason);
        return false;
    }
    const bool sceneConform = readsGround && candidate.Recipe.ConformTarget == Components::SplineConformTarget::Scene;
    if (sceneConform && signals.HoldForMeshes(state.Hold))
    {
        ReportMeshWait(states, RecipeKind::Wall, candidate.Entity, state.Hold);
        return false;
    }
    state.Hold.Held = false;

    if (Rebuild(world, renderServices, meshRegistry, candidate, state))
        worldDirty = true;

    if (!state.Hold.Held)
    {
        state.Gate.MarkBuilt(current);
        state.EmptyReason = state.Chunks.HasChunks() ? std::string_view()
                                                     : kBuiltNothingReason;
    }
    states.Set(RecipeKind::Wall, candidate.Entity, state.Hold.Held ? BuildState::Held : BuildState::Built,
               state.Hold.Held ? kHeldForPickingDataReason : state.EmptyReason);
    // One more observation tells whether the build itself changed an input.
    return false;
}

void SplineWallController::DropStateAfterWorldReset(Rendering::MeshGPURegistry* meshRegistry)
{
    for (auto& [entity, state] : m_States)
        state.Chunks.DropAfterWorldReset(meshRegistry);
    m_States.Clear();
    m_Wakes.Reset();
}

void SplineWallController::Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry)
{
    bool worldDirty = false;
    for (auto& [entity, state] : m_States)
        worldDirty |= state.Chunks.Retire(world, meshRegistry);
    m_States.Clear();
    m_Wakes.Reset();
    m_DefaultMaterialRegistered = false;
    m_Materials.Clear();
    if (worldDirty)
        world.ProcessCommands();
}

bool SplineWallController::Rebuild(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                   Rendering::MeshGPURegistry& meshRegistry,
                                   const Candidate& candidate, WallState& state)
{
    auto* splineService = SplineECS::SplineService::TryGet();
    const SplineECS::SplineHandle handle(candidate.SplineDataIndex, candidate.SplineDataGeneration);
    // Self-heal a stale arc-length table (a points writer that forgot RebuildCache).
    if (const auto* dirtyData = splineService->GetSplineData(handle); dirtyData && dirtyData->Dirty)
        splineService->RebuildCache(handle);

    const Spline::SplineData* data = splineService->GetSplineData(handle);
    if (!data || !data->IsValid() || data->TotalArcLength <= 0.0f)
        return state.Chunks.Retire(world, &meshRegistry);

    const Components::SplineWall& recipe = candidate.Recipe;
    const SG::SplineProfile profile = BuildWallProfile(recipe);
    if (!profile.IsValid())
        return state.Chunks.Retire(world, &meshRegistry);

    // Geometry is built in the placer's LOCAL space, so each chunk entity is a
    // child with an identity transform and lands where it was conformed.
    const Mathematics::Matrix4x4& placerFrame = candidate.FrameMatrix;
    const Mathematics::Matrix4x4 invPlacerFrame = SplineLayout::InvertPlacerWorld(candidate.FrameMatrix);
    const float32 axisScale = SplineLayout::LargestAxisScale(placerFrame);

    const float32 worldArcLength = SplineLayout::WorldCenterlineLength(data->TotalArcLength, placerFrame);
    const bool overCenterlineBudget = worldArcLength > SplineLayout::kMaxCenterlineLengthMetres;
    if (overCenterlineBudget && !state.CenterlineBudgetLogged)
    {
        Logger::Log::Warning(
            "SplineWall: entity {} has a {:.0f} m centerline, past the {:.0f} m drape budget — the "
            "{:.2f} m sampling step coarsens beyond it, so the wall follows the ground only "
            "approximately there",
            candidate.Entity.ToString(), worldArcLength, SplineLayout::kMaxCenterlineLengthMetres, SplineLayout::kCenterlineStepMetres);
    }
    state.CenterlineBudgetLogged = overCenterlineBudget;

    const SweepShape shape = SweepShapeForWall(recipe);
    const SweepSamples samples =
        SampleSweepCenterline(*data, SplineLayout::CenterlineSampleCount(worldArcLength), placerFrame, shape);
    if (samples.Frames.size() < 2u)
        return state.Chunks.Retire(world, &meshRegistry);

    // ---- Draped centreline, in the build frame (world axes, so "down" is unambiguous) ----
    ConformMissTally conformMisses;
    const bool conform = ReadsGround(recipe);
    const Vector3 worldUp(0.0f, 1.0f, 0.0f);
    std::vector<SplineLayout::CenterSample> center;
    center.reserve(samples.Frames.size());
    for (size_t i = 0; i < samples.Frames.size(); ++i)
    {
        SplineLayout::CenterSample sample;
        sample.Pos = placerFrame.TransformPoint(samples.Frames[i].Position);
        sample.Normal = worldUp;
        // An inserted sample casts no ray: DrapeInsertedSamples gives it the
        // drape of the probed samples either side.
        if (conform && samples.Probed[i])
        {
            Vector3 hit;
            Vector3 hitNormal = worldUp;
            if (ConformRayDown(world, candidate.Anchor, sample.Pos, hit, &hitNormal, &conformMisses, recipe.ConformTarget))
            {
                sample.Pos.y = hit.y;
                sample.Normal = hitNormal;
            }
            else
            {
                sample.SurfaceValid = false; // keep an unmeasured sample out of the length
            }
        }
        center.push_back(sample);
    }
    if (conform)
        DrapeInsertedSamples(samples, placerFrame, center);
    SplineLayout::HoldSurfaceAcrossGaps(center);
    if (HoldForPendingBvh(conformMisses, candidate.Entity, state.Hold))
        return false;
    ReportConformMisses(conformMisses, candidate.Entity, state.LoggedConformMisses);
    state.Ground.RecordBuild(conformMisses);

    // ---- Stations: corners, weld, grounded base, face U, then the steps ----
    SweepStationStream stream =
        BuildSweepStations(*data, samples, center, invPlacerFrame, profile.NominalHalfWidth,
                           SG::SplineProfileScale::None, false, shape);
    const bool closedLoop = data->IsEffectivelyClosed();
    StepWallTop(stream, recipe, invPlacerFrame, closedLoop);

    std::vector<std::string> validation = WallRecipeValidation(candidate.Authored);
    for (std::string& line : CornerValidation("SplineWall", stream.CornerIssues))
        validation.push_back(std::move(line));
    const auto* entityName = world.GetComponent<Components::Name>(candidate.Entity);
    ReportRecipeValidation(validation,
                           entityName ? entityName->View() : std::string_view(),
                           candidate.Entity, state.LoggedValidation);

    // ---- Chunks: one mesh per ~50 m of wall, all on one U axis and V datum ----
    const SG::SplineStripParams stripParams = WallStripParams(stream, closedLoop, axisScale);
    const std::vector<std::pair<uint32, uint32>> chunkRanges =
        CarveChunkRanges(stream.WorldDistance, kChunkLengthMetres, kMaxChunks);
    if (chunkRanges.empty())
        return state.Chunks.Retire(world, &meshRegistry);

    // An empty chunk stays an empty mesh: its slot is a hole, not a shift.
    std::vector<Mesh> meshes(chunkRanges.size());
    for (uint32 c = 0; c < chunkRanges.size(); ++c)
    {
        const auto [firstStation, lastStation] = chunkRanges[c];
        const std::span<const SG::SplineStripStation> span(stream.Local.data() + firstStation,
                                                           lastStation - firstStation + 1u);
        const SG::SplineStripMesh strip = SG::BuildSplineStrip(profile, span, stripParams);
        if (strip.IsValid())
        {
            meshes[c] = ToEngineMesh(strip, "SplineWall_" + candidate.Entity.ToString() +
                                                "_" + std::to_string(c));
        }
    }
    return Commit(world, renderServices, meshRegistry, candidate, state, meshes);
}

bool SplineWallController::Commit(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                  Rendering::MeshGPURegistry& meshRegistry,
                                  const Candidate& candidate, WallState& state,
                                  const std::vector<Mesh>& meshes)
{
    const Components::SplineWall& recipe = candidate.Recipe;

    if (renderServices)
    {
        // Mint the built-in gray once, so a wall with no material renders on the
        // first try.
        if (!m_DefaultMaterialRegistered &&
            !renderServices->Materials().Registry().Find(DefaultWallMaterialGuid()))
        {
            MaterialDocument doc = MaterialDocument::CreateDefaultPBR("Spline Wall");
            doc.properties["baseColor"] =
                std::vector<float>{kDefaultWallGrey, kDefaultWallGrey, kDefaultWallGrey, 1.0f};
            renderServices->RegisterAndPrewarmMaterial(DefaultWallMaterialGuid(), doc);
        }
        m_DefaultMaterialRegistered = true;
    }
    Components::MaterialRef material = recipe.Material;
    if (material.IsNull())
        material.Set(DefaultWallMaterialGuid());

    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid = material;
    renderer.shadowCasting = recipe.CastShadows ? Components::ShadowCasting::On : Components::ShadowCasting::Off;
    renderer.receiveShadows = recipe.ReceiveShadows;
    // Vertices replaced wholesale under a stable handle have no previous-frame
    // correspondence, so motion vectors would ghost for a frame after a rebuild.
    renderer.motionVectors = false;

    return state.Chunks.CommitSlots(world, meshRegistry, candidate.Entity,
                                    ChunkKeySpace(candidate.Entity), meshes, renderer,
                                    recipe.CastShadows);
}

} // namespace GameEngine::SplineRecipes
