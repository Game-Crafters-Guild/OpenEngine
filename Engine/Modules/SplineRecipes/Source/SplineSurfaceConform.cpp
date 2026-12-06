#include "SplineRecipes/SplineSurfaceConform.h"

#include "Assets/AssetManager.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Logger/Logger.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/WorldRay.h"
#include "Scene/SceneRaycast.h"
#include "Scene/SceneTlas.h"
#include "SplineECS/SplineService.h"
#include "SplineSurfaceConformInternal.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>

namespace GameEngine::SplineRecipes
{
namespace
{

// One mesh's term of the scene conform digest: 0 when it is runtime-only, else a hash of its entity,
// model, transform version and local bounds. The version and the local bounds change when its world
// box changes.
uint64 SceneConformLeafHash(ECS::World& world, const Scene::TlasInstance& leaf)
{
    if (world.HasComponent<Components::RuntimeOnlyEntity>(leaf.Entity))
        return 0u;
    const auto* renderer = world.GetComponent<Components::MeshRenderer>(leaf.Entity);
    const auto* transform = world.GetComponent<Components::WorldTransform>(leaf.Entity);
    const auto* localBounds = world.GetComponent<Components::LocalBounds>(leaf.Entity);
    uint8 model[GUID::kSize] = {};
    if (renderer)
        renderer->modelAssetGuid.ToGuid().WriteBytes(model);
    const uint32 version = transform ? transform->Version : 0u;
    const Mathematics::BoundingBox box = localBounds ? localBounds->Box : Mathematics::BoundingBox{};
    uint64 hash = Hashing::Fnv1a64(&leaf.Entity, sizeof(leaf.Entity));
    hash = Hashing::Fnv1a64(model, sizeof(model), hash);
    hash = Hashing::Fnv1a64(&version, sizeof(version), hash);
    return Hashing::Fnv1a64(&box, sizeof(box), hash);
}

// A float's bits, so the fold detects a change: NaN equals itself here and +0 and -0 differ.
// TerrainModifierSystem's terrain-state hash reads the same fields.
uint64 FloatBits(float32 value)
{
    uint32 bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return static_cast<uint64>(bits);
}

// A double's bits, as FloatBits: a move under a 32-bit step still changes them.
uint64 DoubleBits(float64 value)
{
    uint64 bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Whether a terrain's footprint, widened by `marginMetres`, meets `run` in XZ. The footprint comes
// from the transform and the size, so a terrain that is not loaded has one. A planet is centered on
// its entity's exact position and reaches HeightScale above PlanetRadius.
bool TerrainNearRun(const Components::Terrain& terrain, const Components::WorldTransform& worldXf,
                    const Mathematics::AABB& run, float32 marginMetres)
{
    if (terrain.Domain == Components::TerrainDomain::Spherical)
    {
        // The run's nearest point to the planet's center, from the center, in double.
        const Mathematics::WorldPosition center = worldXf.GetPosition();
        const float64 nearestX = std::clamp(center.X, float64{run.min.x}, float64{run.max.x}) - center.X;
        const float64 nearestY = std::clamp(center.Y, float64{run.min.y}, float64{run.max.y}) - center.Y;
        const float64 nearestZ = std::clamp(center.Z, float64{run.min.z}, float64{run.max.z}) - center.Z;
        const float64 reach = terrain.PlanetRadius + std::abs(terrain.HeightScale) + marginMetres;
        return nearestX * nearestX + nearestY * nearestY + nearestZ * nearestZ <= reach * reach;
    }
    const float32 halfX = terrain.SizeX * 0.5f + marginMetres;
    const float32 halfZ = terrain.SizeZ * 0.5f + marginMetres;
    // The run is a 32-bit world box (WorldReachOf), so the center is a 32-bit world value too.
    const Mathematics::Vector3 center = worldXf.GetPosition() - Mathematics::WorldPosition{};
    const float32 centerX = center.x;
    const float32 centerZ = center.z;
    return centerX - halfX <= run.max.x && centerX + halfX >= run.min.x && centerZ - halfZ <= run.max.z &&
           centerZ + halfZ >= run.min.z;
}

// Which terms of a tiled terrain's height pages a revision folds.
enum class PageTerms : uint8
{
    SourceOnly,         // the page source's identity
    SourceOverlayStamp, // also the overlay's version and the page stamp
};

// Folds every input TerrainPicking turns into a world-space hit, besides the samples: the
// exact translation, the size, the height scale and the domain, as bit patterns. A terrain without
// modifiers never bakes, so its heightfield version stays the same when it moves.
void FoldTerrainRevision(uint64& revision, TerrainECS::TerrainService& terrainService, uint64 appliedGroundRevision,
                         PageTerms pageTerms, ECS::EntityHandle entity, const Components::Terrain& terrain,
                         const Components::WorldTransform& worldXf)
{
    const Mathematics::WorldPosition& position = worldXf.Position;
    revision = Hashing::HashCombine(revision, DoubleBits(position.X));
    revision = Hashing::HashCombine(revision, DoubleBits(position.Y));
    revision = Hashing::HashCombine(revision, DoubleBits(position.Z));
    revision = Hashing::HashCombine(revision, FloatBits(terrain.SizeX));
    revision = Hashing::HashCombine(revision, FloatBits(terrain.SizeZ));
    revision = Hashing::HashCombine(revision, FloatBits(terrain.HeightScale));
    revision = Hashing::HashCombine(revision, static_cast<uint64>(terrain.Domain));

    // The identity too: a terrain made again starts its version at 0.
    revision = Hashing::HashCombine(revision, entity.Bits());
    revision = Hashing::HashCombine(revision, (static_cast<uint64>(terrain.TerrainDataGeneration) << 32) | terrain.TerrainDataHandle);
    revision = Hashing::HashCombine(revision, (static_cast<uint64>(terrain.TiledTerrainGeneration) << 32) | terrain.TiledTerrainHandle);

    if (const auto* data = terrainService.GetTerrainData(
            TerrainECS::TerrainHandle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration}))
        revision = Hashing::HashCombine(revision, data->HeightfieldVersion);

    const auto* tiled = terrainService.GetTiledTerrainData(
        TerrainECS::TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (!tiled)
        return;
    // A conform ray reads the height pages and the overlay, never the tiles. The applied ground
    // revision covers an edit that changes the composed ground.
    revision = Hashing::HashCombine(revision, appliedGroundRevision);
    const TerrainECS::SurfaceHeightQuery pages = terrainService.SurfaceQuery(terrain, worldXf);
    revision = Hashing::HashCombine(revision, pages.Edits().Source);
    if (pageTerms == PageTerms::SourceOnly)
        return;
    revision = Hashing::HashCombine(revision, pages.Edits().OverlayVersion);
    const TerrainECS::SurfaceHeightPageStamp stamp = pages.PageStamp();
    revision = Hashing::HashCombine(revision, stamp.Epoch);
    revision = Hashing::HashCombine(revision, stamp.Change);
}

uint64 FoldGroundRevision(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem,
                          const Mathematics::AABB& reach, PageTerms pageTerms)
{
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
        return 0u;

    const uint64 appliedGroundRevision = modifierSystem ? modifierSystem->GetAppliedGroundRevisionIn(reach) : 0u;

    uint64 revision = 0u;
    revision = Hashing::HashCombine(revision, terrainService->PlanetLayerVersion());

    // The same query TerrainPicking marches, so the digest covers the terrains a conform ray in
    // the reach can hit: a terrain the pick ignores, or one away from the reach, must not be able
    // to schedule a rebuild.
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain, const Components::WorldTransform& worldXf)
        {
            if (TerrainNearRun(terrain, worldXf, reach, /*marginMetres*/ 0.0f))
                FoldTerrainRevision(revision, *terrainService, appliedGroundRevision, pageTerms, entity, terrain,
                                    worldXf);
        });
    return revision;
}

// A planar terrain has its data handle, and a tiled terrain the other one and a page source: a conform
// ray reads a tiled terrain's height pages. A terrain with neither handle is declared but not loaded yet.
bool TerrainProvisioned(TerrainECS::TerrainService& terrainService, const Components::Terrain& terrain,
                        const Components::WorldTransform& worldXf)
{
    if (terrainService.GetTerrainData(
            TerrainECS::TerrainHandle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration}) != nullptr)
        return true;
    return terrainService.GetTiledTerrainData(
               TerrainECS::TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration}) != nullptr &&
           terrainService.SurfaceQuery(terrain, worldXf).HasPageSource();
}

// Adds the entity when its model is not loaded. A runtime-only entity, a primitive and a null
// model never count.
void AddPendingConformTarget(ECS::World& world, const AssetManager& assets, ECS::EntityHandle entity,
                             const Components::MeshRenderer& renderer, const Components::WorldTransform& transform,
                             std::vector<PendingConformTarget>& targets)
{
    const GUID model = renderer.modelAssetGuid.ToGuid();
    if (model.IsNull() || Engine::Renderer::PrimitiveGenerator::IsPrimitive(model) || assets.IsAssetLoaded(model) ||
        world.HasComponent<Components::RuntimeOnlyEntity>(entity))
        return;
    targets.push_back({transform.GetPosition(), model, assets.IsLoadSuppressed(model)});
}

} // namespace

std::vector<ECS::EntityHandle> CollectConformRayIgnoreList(ECS::World& world)
{
    std::vector<ECS::EntityHandle> ignore;
    // Generated geometry is cleaned up whatever its enable state.
    world.Query<ECS::Read<Components::RuntimeOnlyEntity>>()
        .IncludeDisabled()
        .Each([&](ECS::EntityHandle e, const Components::RuntimeOnlyEntity&)
        {
            ignore.push_back(e);
        });
    return ignore;
}

void ConformMissTally::Record(bool hit, bool bvhPending, const Mathematics::Vector3& sample)
{
    ++Probes;
    if (bvhPending)
    {
        ++PendingBvh;
        return;
    }
    if (hit)
        return;
    if (Misses == 0u)
        FirstMiss = sample;
    ++Misses;
}

bool ConformRayDown(ECS::World& world, const Mathematics::WorldPosition& anchor, const Mathematics::Vector3& sample,
                    std::span<const ECS::EntityHandle> ignore,
                    Mathematics::Vector3& outHit,
                    Mathematics::Vector3* outNormal,
                    ConformMissTally* tally,
                    Components::SplineConformTarget target)
{
    // The sample adds to the anchor in double, and so does the lift: with the anchor 0 the ray starts at the
    // widened sample, as it does for a 32-bit world point.
    const Mathematics::WorldRay rayDown{anchor + sample + Mathematics::Vector3(0.0f, kConformRayLift, 0.0f),
                                        Mathematics::Vector3(0.0f, -1.0f, 0.0f)};

    Scene::PickOptions options;
    options.MaxDistance = kConformRayMaxDistance;
    options.IgnoreEntities = ignore;
    // The bounds fallback stays off (the default): a renderer's box is not ground. A mesh still
    // preparing its picking data gives no hit and marks the result pending, which holds the
    // rebuild (HoldForPendingBvh).
    if (target == Components::SplineConformTarget::TerrainOnly)
    {
        options.IncludeMeshes = false;
        options.IncludePrimitives = false;
    }
    const Scene::PickResult result = Scene::RaycastScene(rayDown, world, options);
    if (tally)
    {
        tally->Record(result.Hit, result.MeshBvhPending, sample);
        if (result.Hit && result.Best.CoarseHeight)
            ++tally->CoarseHeights;
    }
    if (!result.Hit)
        return false;
    // The conformed point is in the build frame: the subtraction rounds the hit once.
    outHit = result.Best.Point - anchor;
    if (outNormal)
        *outNormal = result.Best.WorldNormal;
    return true;
}

void ReportConformMisses(const ConformMissTally& tally, ECS::EntityHandle entity,
                         uint32& lastReportedMisses)
{
    if (tally.Misses == lastReportedMisses)
        return;
    lastReportedMisses = tally.Misses;
    if (tally.Misses == 0u)
        return;

    Logger::Log::Warning(
        "SplineConform: entity {} found no ground under {} of {} samples — those keep their "
        "authored altitude, so pieces there float clear of the surface. First at "
        "({:.2f}, {:.2f}, {:.2f}). Each ray starts {:.0f} m above its sample and probes {:.0f} m "
        "down: check the spline lies inside the terrain footprint and that the ground under it "
        "is within that reach.",
        entity.ToString(), tally.Misses, tally.Probes,
        tally.FirstMiss.x, tally.FirstMiss.y, tally.FirstMiss.z,
        kConformRayLift, kConformRayMaxDistance);
}

bool HoldForPendingBvh(const ConformMissTally& tally, ECS::EntityHandle entity, ConformHold& hold)
{
    hold.Held = tally.PendingBvh > 0u;
    if (!hold.Held)
    {
        hold.Reported = false;
        return false;
    }
    if (!hold.Reported)
    {
        hold.Reported = true;
        Logger::Log::Info(
            "SplineConform: entity {} held: waiting for the picking data of a mesh under {} of {} "
            "samples. The rebuild keeps the previous pieces and lands when the data is ready.",
            entity.ToString(), tally.PendingBvh, tally.Probes);
    }
    return true;
}

const TerrainECS::TerrainModifierSystem* ResolveTerrainModifierSystem()
{
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    auto* systems = loop ? loop->GetSystemManager() : nullptr;
    return systems ? systems->GetSystem<TerrainECS::TerrainModifierSystem>() : nullptr;
}

uint64 ConformTerrainSetRevision(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem,
                                 const Mathematics::AABB& reach)
{
    return FoldGroundRevision(world, modifierSystem, reach, PageTerms::SourceOnly);
}

uint64 ConformSurfaceRevision(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem,
                              const Mathematics::AABB& reach)
{
    return FoldGroundRevision(world, modifierSystem, reach, PageTerms::SourceOverlayStamp);
}

float32 ExtrudeGroundReach(const Components::SplineExtrude& recipe)
{
    const float32 halfStrip = recipe.Width * 0.5f + recipe.ShoulderWidth + recipe.VergeWidth + std::abs(recipe.LateralOffset);
    return std::max(halfStrip, recipe.MaxHalfWidth) + kGroundReadSlackMetres;
}

Mathematics::AABB GroundReach(const Mathematics::AABB& runBounds, float32 reachMetres)
{
    Mathematics::AABB reach = runBounds;
    reach.Inflate(Mathematics::Vector3(reachMetres, 0.0f, reachMetres));
    return reach;
}

Mathematics::AABB UnboundedConformRun()
{
    constexpr float32 kLowest = std::numeric_limits<float32>::lowest();
    constexpr float32 kMax = std::numeric_limits<float32>::max();
    return {{kLowest, kLowest, kLowest}, {kMax, kMax, kMax}};
}

uint64 ObservedSurfaceRevision(bool readsSurface, uint64 worldDigest)
{
    return readsSurface ? worldDigest : 0u;
}

ConformSurfaceReadiness ConformSurfaceState(ECS::World& world, const Mathematics::AABB& runBounds)
{
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService || runBounds.IsEmpty())
        return ConformSurfaceReadiness::NoSurface;

    bool anyTerrain = false;
    bool anyUnprovisioned = false;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](const Components::Terrain& terrain, const Components::WorldTransform& worldXf)
        {
            if (!TerrainNearRun(terrain, worldXf, runBounds, kConformHoldMarginMetres))
                return;
            anyTerrain = true;
            anyUnprovisioned = anyUnprovisioned || !TerrainProvisioned(*terrainService, terrain, worldXf);
        });

    if (!anyTerrain)
        return ConformSurfaceReadiness::NoSurface;
    return anyUnprovisioned ? ConformSurfaceReadiness::Provisioning
                            : ConformSurfaceReadiness::Ready;
}

Mathematics::AABB RunFrameBounds(const SplineECS::SplineService& splineService, uint32 dataIndex,
                                 uint32 dataGeneration, const Mathematics::Matrix4x4& frameMatrix)
{
    Mathematics::AABB bounds = Mathematics::AABB::Empty();
    const Spline::SplineData* data =
        splineService.GetSplineData(SplineECS::SplineHandle(dataIndex, dataGeneration));
    if (!data)
        return bounds;
    for (const Mathematics::AABB& segment : data->SegmentBounds)
        bounds.Expand(Mathematics::BoundingBox::FromMinMax(segment.min, segment.max).TransformToAABB(frameMatrix.Data()));
    return bounds;
}

Mathematics::AABB WorldReachOf(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& frameBox)
{
    if (frameBox.IsEmpty())
        return frameBox;
    return {(anchor + frameBox.min) - Mathematics::WorldPosition{}, (anchor + frameBox.max) - Mathematics::WorldPosition{}};
}

bool RefreshSceneConformDigest(ECS::World& world, Scene::SceneTlas& tlas, const Mathematics::WorldPosition& anchor,
                               const Mathematics::AABB& runBounds, SceneConformDigest& digest)
{
    if (tlas.CheckRequest(world) != Scene::SceneTlas::Readiness::Ready)
        return false;
    const uint64 tlasVersion = tlas.Version();
    if (tlasVersion == digest.TlasVersion && anchor == digest.Anchor && runBounds == digest.RunBounds)
        return false;
    digest.TlasVersion = tlasVersion;
    digest.Anchor = anchor;
    digest.RunBounds = runBounds;
    digest.Value = 0u;
    if (runBounds.IsEmpty())
        return true;
    // The column the conform rays sweep: the run's XZ bounds, from kConformRayLift above the run
    // to the end of the rays below it. Inward normals.
    const float32 top = runBounds.max.y + kConformRayLift;
    const float32 bottom = runBounds.min.y + kConformRayLift - kConformRayMaxDistance;
    const Mathematics::Plane column[] = {
        {{1.0f, 0.0f, 0.0f}, -runBounds.min.x}, {{-1.0f, 0.0f, 0.0f}, runBounds.max.x},
        {{0.0f, 0.0f, 1.0f}, -runBounds.min.z}, {{0.0f, 0.0f, -1.0f}, runBounds.max.z},
        {{0.0f, 1.0f, 0.0f}, -bottom},          {{0.0f, -1.0f, 0.0f}, top},
    };
    // A sum of per-mesh hashes, so the traversal order does not change it. The run's box, and so the
    // column, is in the build frame: its planes are relative to the anchor.
    uint64& value = digest.Value;
    tlas.TraverseFrustum(anchor, column, {}, [&world, &value](const Scene::TlasInstance& leaf) {
        value += SceneConformLeafHash(world, leaf);
    });
    return true;
}

std::vector<PendingConformTarget> CollectPendingConformTargets(ECS::World& world)
{
    std::vector<PendingConformTarget> targets;
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return targets;
    world.Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle e, const Components::MeshRenderer& renderer, const Components::WorldTransform& xf)
        { AddPendingConformTarget(world, *assets, e, renderer, xf, targets); });
    return targets;
}

namespace
{

// Whether `point` lies in `bounds` in XZ, with `bounds` in the build frame of `anchor`.
bool InsideXZ(const Mathematics::WorldPosition& point, const Mathematics::WorldPosition& anchor,
              const Mathematics::AABB& bounds)
{
    const Mathematics::Vector3 offset = point - anchor;
    return offset.x >= bounds.min.x && offset.x <= bounds.max.x && offset.z >= bounds.min.z &&
           offset.z <= bounds.max.z;
}

} // namespace

std::vector<bool> HoldChunksForPendingModels(std::span<const SplineLayout::CenterSample> center,
                                             std::span<const std::pair<uint32, uint32>> chunkRanges,
                                             std::span<const PendingConformTarget> targets,
                                             const Mathematics::WorldPosition& anchor, ECS::EntityHandle entity,
                                             ChunkModelHold& hold)
{
    std::vector<bool> waits(chunkRanges.size(), false);
    hold.Landed.resize(chunkRanges.size(), false);
    hold.Anchor = anchor;
    hold.Bounds.clear();
    hold.WaitingModels = 0;
    const bool budgetSpent = hold.HeldSeconds >= kConformHoldBudgetSeconds;
    GUID missedModel;
    bool missedOnFailure = false;
    for (size_t c = 0; c < chunkRanges.size(); ++c)
    {
        if (hold.Landed[c])
            continue;
        const auto [first, last] = chunkRanges[c];
        Mathematics::AABB bounds = Mathematics::AABB::Empty();
        for (uint32 i = first; i <= last; ++i)
            bounds.Expand(center[i].Pos);
        bounds.Inflate(Mathematics::Vector3(kConformHoldMarginMetres, 0.0f, kConformHoldMarginMetres));
        for (const PendingConformTarget& target : targets)
        {
            if (!InsideXZ(target.Position, anchor, bounds))
                continue;
            if (target.LoadFailed || budgetSpent)
            {
                if (missedModel.IsNull())
                {
                    missedModel = target.Model;
                    missedOnFailure = target.LoadFailed;
                }
                continue;
            }
            waits[c] = true;
            ++hold.WaitingModels;
        }
        if (waits[c])
            hold.Bounds.push_back(bounds);
        else
        {
            hold.Landed[c] = true;
        }
    }

    hold.HeldReason.clear();
    if (hold.WaitingModels > 0u)
        hold.HeldReason = hold.WaitingModels == 1u
                              ? std::string("1 model near it is still loading. It builds when the model loads.")
                              : std::format("{} models near it are still loading. It builds when they load.",
                                            hold.WaitingModels);
    else
        hold.HeldSeconds = 0.0f;

    hold.FailedReason.clear();
    if (!missedModel.IsNull())
    {
        hold.FailedReason = std::format("A model near it did not {} ({}). It built without the model.",
                                        missedOnFailure ? "load" : "load in time", missedModel.ToString());
        Logger::Log::Warning("Spline recipe: entity {}: {}", entity.ToString(), hold.FailedReason);
    }
    return waits;
}

bool ChunkModelHoldReleases(const ChunkModelHold& hold, std::span<const PendingConformTarget> targets)
{
    if (hold.HeldSeconds >= kConformHoldBudgetSeconds)
        return true;
    for (const Mathematics::AABB& bounds : hold.Bounds)
    {
        bool waits = false;
        for (const PendingConformTarget& target : targets)
        {
            if (!InsideXZ(target.Position, hold.Anchor, bounds))
                continue;
            if (target.LoadFailed)
                return true;
            waits = true;
        }
        if (!waits)
            return true;
    }
    return false;
}

bool DeferFirstBuild(ConformSurfaceReadiness readiness, bool readsSurface, bool appliedOnce,
                     bool surfaceSettled, float32 deltaSeconds, ECS::EntityHandle entity,
                     float32& deferredSeconds, bool& warned)
{
    // Nothing to wait for: already built once, reads no ground, or the scene
    // carries no terrain at all and none is coming.
    if (appliedOnce || !readsSurface || readiness == ConformSurfaceReadiness::NoSurface)
    {
        deferredSeconds = 0.0f;
        return false;
    }

    // The ground is here AND has stopped moving — the only state a first
    // measurement can be trusted against.
    if (readiness == ConformSurfaceReadiness::Ready && surfaceSettled)
    {
        deferredSeconds = 0.0f;
        return false;
    }

    deferredSeconds += deltaSeconds;
    if (deferredSeconds < kFirstBuildDeferBudgetSeconds)
        return true;

    if (!warned)
    {
        warned = true;
        Logger::Log::Warning(
            "SplineConform: entity {} waited {:.0f} s for ground that never became final — the "
            "terrain never provisioned its surface data, or it has not stopped changing — so it "
            "is placing against whatever lies under it now. Pieces there may stand on props, or "
            "hold their authored altitude where nothing does. Check that the terrain entity's "
            "asset reference resolves and that its tiles have finished streaming.",
            entity.ToString(), deferredSeconds);
    }
    return false;
}

void ReportTiltClamp(const SplineLayout::TiltClampReport& report, ECS::EntityHandle entity, float32 maxTiltDegrees,
                     uint32& lastReportedClamps)
{
    if (report.ClampedStations == lastReportedClamps)
        return;
    lastReportedClamps = report.ClampedStations;
    if (report.ClampedStations == 0u)
        return;

    Logger::Log::Warning(
        "SplinePlacement: entity {} has {} station(s) on ground steeper than the {:.0f} degree "
        "placement tilt ceiling — steepest {:.0f} degrees at ({:.2f}, {:.2f}, {:.2f}). Those "
        "pieces still conform in height but hold the ceiling, so they cut into the face instead "
        "of lying on it. Raise Max Tilt to follow the ground further, or route the spline around "
        "the steep section.",
        entity.ToString(), report.ClampedStations, maxTiltDegrees, report.SteepestDegrees,
        report.SteepestAt.x, report.SteepestAt.y, report.SteepestAt.z);
}

void ReportSpanRollBorrowed(uint32 borrowedSpans, ECS::EntityHandle entity, uint32& lastReportedBorrows)
{
    if (borrowedSpans == lastReportedBorrows)
        return;
    lastReportedBorrows = borrowedSpans;
    if (borrowedSpans == 0u)
        return;

    Logger::Log::Warning(
        "SplineFence: entity {} has {} span(s) whose two posts stand almost vertically above one "
        "another — ground that steep leaves a span no roll of its own, so those spans hold their "
        "opening post's frame and stop reaching both posts. Add an authored point at the top and "
        "the bottom of the face, or route the run across it rather than straight up it.",
        entity.ToString(), borrowedSpans);
}

} // namespace GameEngine::SplineRecipes
